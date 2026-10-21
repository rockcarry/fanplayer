#include <stdlib.h>
#include <pthread.h>

#ifdef WIN32
#include <windows.h>
#endif

#include "pktqueue.h"
#include "recorder.h"
#include "ffrender.h"
#include "avudpsrc.h"
#include "fanplayer.h"

#include "libavutil/avutil.h"
#include "libavutil/time.h"
#include "libavutil/hwcontext.h"
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"

#define ALIGN(a, b) (((a) + (b) - 1) & ~((b) - 1))

typedef struct {
    // format
    AVFormatContext *avformat_context;

    // audio
    AVCodecContext  *acodec_context;
    int              astream_index;
    AVRational       astream_timebase;

    // video
    AVCodecContext  *vcodec_context;
    int              vstream_index;
    AVRational       vstream_timebase;

    void            *pktqueue; // pktqueue
    void            *recorder; // recorder
    void            *ffrender; // ffrender

    PFN_PLAYER_CB    callback;
    void            *cbctx;

    // thread
    #define PS_A_PAUSE    (1 << 0)  // audio decoding pause
    #define PS_V_PAUSE    (1 << 1)  // video decoding pause
    #define PS_R_PAUSE    (1 << 2)  // rendering pause
    #define PS_F_SEEK     (1 << 3)  // seek flag
    #define PS_A_SEEK     (1 << 4)  // seek audio
    #define PS_V_SEEK     (1 << 5)  // seek video
    #define PS_RECONNECT  (1 << 6)  // reconnect
    #define PS_CLOSE      (1 << 7)  // close flag
    #define PS_COMPLETED  (1 << 8)  // play completed
    #define PS_RECORD     (1 << 9)  // enable recorder
    int              status;
    int64_t          seek_pos ;
    int64_t          seek_dest;
    int              seek_diff;

    pthread_mutex_t  lock;
    pthread_t        avdemux_thread;
    pthread_t        adecode_thread;
    pthread_t        vdecode_thread;

    // player init timeout, and init params
    int64_t          read_timelast;
    int64_t          read_timeout;
    int64_t          start_time;

    int  a_completed_cnt;
    int  v_completed_cnt;

    int  video_vwidth;             // wr video actual width
    int  video_vheight;            // wr video actual height
    int  video_owidth;             // r  video output width  (after rotate)
    int  video_oheight;            // r  video output height (after rotate)
    int  video_frame_rate;         // wr 视频帧率
    int  video_stream_total;       // r  视频流总数
    int  video_stream_cur;         // wr 当前视频流
    int  video_codecid;            // wr 视频解码器的 codecid

    int  audio_channels;           // r  音频通道数
    int  audio_sample_rate;        // r  音频采样率
    int  audio_stream_total;       // r  音频流总数
    int  audio_stream_cur;         // wr 当前音频流

    int  init_timeout;             // w  播放器初始化超时，单位 ms，打开网络流媒体时设置用来防止卡死
    int  open_autoplay;            // w  播放器打开后自动播放
    int  auto_reconnect;           // w  播放流媒体时自动重连的超时时间，毫秒为单位
    int  rtsp_transport;           // w  rtsp 传输模式，0 - 自动，1 - udp，2 - tcp

    int      use_avio;             // w  use avio
    uint8_t *avio_buf;             // avio buffer
    void    *avudpsrc;             // avudp 拉流源（avudp:// 时非 NULL）
    int      io_abort;             // w  关闭中：让阻塞在 io_read 里的拉流源立刻返回 EOF（由 lock 保护）

    char         hwdec_str[32];
    int          hwdec_type;
    int          hwdec_fmt;
    AVBufferRef *hwdec_devctx;
    void        *hwdec_get_format_sw;

    char  rec[PATH_MAX]; // record file
    char  url[PATH_MAX]; // open url
} PLAYER;

static const AVRational TIMEBASE_MS = { 1, 1000 };

static char* parse_params(char *str, char *key, char *val, int len)
{
    if (!str) return NULL;
    char *p = strstr(str, key);
    int   i;

    if (!p) return NULL;
    p += strlen(key);
    if (*p == '\0') return NULL;

    while (1) {
        if (*p != ' ' && *p != '=' && *p != ':') break;
        p++;
    }

    for (i = 0; i < len; i++) {
        if (*p == ',' || *p == ';' || *p == '\r' || *p == '\n' || *p == '\0') break;
        if (*p == '\\') p++;
        val[i] = *p++;
    }
    val[i < len ? i : len - 1] = '\0';
    return val;
}

static void avlog_callback(void *ptr, int level, const char *fmt, va_list vl) {
    if (level <= av_log_get_level()) vprintf(fmt, vl);
}

static int interrupt_callback(void *param)
{
    PLAYER *player = (PLAYER*)param;
    if (player->read_timeout == -1) return 0;
    return av_gettime_relative() - player->read_timelast > player->read_timeout ? AVERROR_EOF : 0;
}

static int avio_read_callback(void *opaque, uint8_t *buf, int size)
{
    PLAYER *player = (PLAYER*)opaque;
    return player->callback(player->cbctx, PLAYER_AVIO_READ, buf, size);
}

static int64_t avio_seek_callback(void *opaque, int64_t offset, int whence)
{
    PLAYER *player = (PLAYER*)opaque;
    player->callback(player->cbctx, PLAYER_AVIO_SEEK, &offset, whence);
    return offset;
}

static long player_callback(void *cbctx, int msg, void *buf, int len)
{
    switch (msg) {
    case PLAYER_ADEV_SAMPRATE: return 48000;
    case PLAYER_ADEV_CHANNELS: return 2;
    case PLAYER_VDEV_LOCK: {
            SURFACE *surface = buf;
            surface->w       = 320;
            surface->h       = 240;
            surface->stride  = 320 * 4;
            surface->format  = SURFACE_FMT_RGB32;
        }
        break;
    }
    return 0;
}

static void player_update_status(PLAYER *player, int clear, int set)
{
    pthread_mutex_lock(&player->lock);
    player->status = (player->status & ~clear) | set;
    pthread_mutex_unlock(&player->lock);
}

static enum AVPixelFormat find_fmt_by_hw_type(const enum AVHWDeviceType type)
{
    switch (type) {
    case AV_HWDEVICE_TYPE_VAAPI       : return AV_PIX_FMT_VAAPI;
    case AV_HWDEVICE_TYPE_DXVA2       : return AV_PIX_FMT_DXVA2_VLD;
    case AV_HWDEVICE_TYPE_D3D11VA     : return AV_PIX_FMT_D3D11;
    case AV_HWDEVICE_TYPE_VDPAU       : return AV_PIX_FMT_VDPAU;
    case AV_HWDEVICE_TYPE_VIDEOTOOLBOX: return AV_PIX_FMT_VIDEOTOOLBOX;
    default:                            return AV_PIX_FMT_NONE;
    }
}

static enum AVPixelFormat get_format_hw(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
    PLAYER *player = ctx->opaque;
    const enum AVPixelFormat *p;
    for (p = pix_fmts; *p != -1; p++) {
        if (*p == player->hwdec_fmt) return *p;
    }
    return AV_PIX_FMT_NONE;
}

static int init_stream(PLAYER *player, enum AVMediaType type, int sel) {
    int idx = -1, cur = -1, ret, i;
    for (i = 0; i < player->avformat_context->nb_streams; i++) {
        if (player->avformat_context->streams[i]->codecpar->codec_type == type) {
            idx = i; if (++cur == sel) break;
        }
    }
    if (idx == -1) return -1;
    const AVCodec *decoder = avcodec_find_decoder(player->avformat_context->streams[i]->codecpar->codec_id);

    switch (type) {
    case AVMEDIA_TYPE_AUDIO:
        player->acodec_context   = avcodec_alloc_context3(decoder);
        player->astream_timebase = player->avformat_context->streams[idx]->time_base;
        avcodec_parameters_to_context(player->acodec_context, player->avformat_context->streams[idx]->codecpar);
        if (decoder && avcodec_open2(player->acodec_context, decoder, NULL) == 0) {
            player->astream_index = idx;
        } else {
            av_log(NULL, AV_LOG_WARNING, "failed to find or open decoder for audio !\n");
        }
        break;
    case AVMEDIA_TYPE_VIDEO:
        player->vcodec_context   = avcodec_alloc_context3(decoder);
        player->vstream_timebase = player->avformat_context->streams[idx]->time_base;
        avcodec_parameters_to_context(player->vcodec_context, player->avformat_context->streams[idx]->codecpar);

        if (player->hwdec_fmt != -1) { // for hwdec
            player->hwdec_get_format_sw        = player->vcodec_context->get_format;
            player->vcodec_context->opaque     = player;
            player->vcodec_context->get_format = get_format_hw;
            ret = av_hwdevice_ctx_create(&player->hwdec_devctx, player->hwdec_type, NULL, NULL, 0);
            if (ret >= 0) player->vcodec_context->hw_device_ctx = av_buffer_ref(player->hwdec_devctx);
        }

        if (decoder && avcodec_open2(player->vcodec_context, decoder, NULL) == 0) {
            player->vstream_index = idx;
        } else {
            av_log(NULL, AV_LOG_WARNING, "failed to find or open decoder for video !\n");
        }
        break;
    default:
        return -1;
    }
    return 0;
}

static int get_stream_total(PLAYER *player, enum AVMediaType type) {
    int  total, i;
    for (total = 0, i = 0; i < (int)player->avformat_context->nb_streams; i++) {
        if (player->avformat_context->streams[i]->codecpar->codec_type == type) total++;
    }
    return total;
}

static void player_send_message(PLAYER *player, int msg, void *buf, int len) {
    player->callback(player->cbctx, msg, buf, len);
}

static int player_prepare_or_free(PLAYER *player, int prepare)
{
    AVDictionary *opts = NULL;
    int           ret  = -1;
    char vsize[64], frate[64];

    if (player->acodec_context  ) avcodec_free_context(&player->acodec_context  );
    if (player->vcodec_context  ) avcodec_free_context(&player->vcodec_context  );
    if (player->avformat_context) avformat_close_input(&player->avformat_context);
    if (player->hwdec_devctx    ) av_buffer_unref     (&player->hwdec_devctx    );
    // avudpsrc 可能正被 player_state() 的 abort 访问（关窗打断阻塞的 io_read）：
    // 指针的"摘除"在锁内、"关闭"放到锁外，既避免 use-after-free，又不让 avudpsrc_close()
    // 里的阻塞（avudp_exit 等回调线程退出）压在 player->lock 上
    pthread_mutex_lock(&player->lock);
    AVUDPSRC *oldsrc = player->avudpsrc;
    player->avudpsrc = NULL;
    pthread_mutex_unlock(&player->lock);
    if (oldsrc) avudpsrc_close(&oldsrc); // close 内部会置 closed，阻塞中的 io_read 立刻返回 EOF
    if (!prepare) return 0;

    // open input file
    if (  strstr(player->url, "rtsp://" ) == player->url
       || strstr(player->url, "rtmp://" ) == player->url
       || strstr(player->url, "dshow://") == player->url) {
        if (player->rtsp_transport) {
            av_dict_set(&opts, "rtsp_transport", player->rtsp_transport == 1 ? "udp" : "tcp", 0);
        }
        av_dict_set(&opts, "buffer_size"    , "1048576", 0);
        av_dict_set(&opts, "fpsprobesize"   , "2"      , 0);
        av_dict_set(&opts, "analyzeduration", "5000000", 0);
    }
    if (player->video_vwidth != 0 && player->video_vheight != 0) {
        sprintf(vsize, "%dx%d", player->video_vwidth, player->video_vheight);
        av_dict_set(&opts, "video_size", vsize, 0);
    }
    if (player->video_frame_rate != 0) {
        sprintf(frate, "%d", player->video_frame_rate);
        av_dict_set(&opts, "framerate" , frate, 0);
    }

    // avudp：先建收流源（内部已经在 mux FLV 了），再让 avformat 从它的 avio 里读
    if (  strncmp(player->url, "avudp://" , 8) == 0
       || strncmp(player->url, "avudps://", 9) == 0
       || strncmp(player->url, "avudpc://", 9) == 0) {
        // 锁外把源建好，锁内只挂指针；若这期间播放器已被关掉（io_abort），
        // 新挂上的源也立刻哑掉，别让后面的 avformat_open_input 再等一个 timeout
        AVUDPSRC *src = avudpsrc_open(player->url, player->use_avio);
        if (!src) { av_log(NULL, AV_LOG_ERROR, "failed to open avudp url: %s !\n", player->url); goto done; }
        pthread_mutex_lock(&player->lock);
        player->avudpsrc = src;
        if (player->io_abort) avudpsrc_abort(src);
        pthread_mutex_unlock(&player->lock);
        av_log(NULL, AV_LOG_INFO, "avudp source opened: %s\n", player->url);
    }

    while (1) {
        // allocate avformat_context
        if (!(player->avformat_context = avformat_alloc_context())) goto done;

        // setup interrupt_callback
        player->avformat_context->interrupt_callback.callback = interrupt_callback;
        player->avformat_context->interrupt_callback.opaque = player;
        player->avformat_context->video_codec_id = player->video_codecid;

        // set init_timetick & init_timeout
        player->read_timelast = av_gettime_relative();
        player->read_timeout  = player->init_timeout ? player->init_timeout * 1000 : -1;

        if (player->avudpsrc) {
            // pb 归 avudpsrc 所有 ⇒ 必须打 CUSTOM_IO，否则 avformat_close_input 会把它 free 掉
            player->avformat_context->pb     = avudpsrc_pb((AVUDPSRC*)player->avudpsrc);
            player->avformat_context->flags |= AVFMT_FLAG_CUSTOM_IO;
            player->read_timeout = -1; // 直播流：空闲不该判 EOF（断流由 avio 读回调自己返回 EOF）
        }
        // avudp 模式下 pb 由 avudpsrc 提供，i_use_avio 已经换算成它的环形缓冲大小，
        // 这里不能再覆盖成"外部 avio 回调"，否则 avudp 的数据源就被换掉了
        if (player->use_avio && !player->avudpsrc) {
            player->avformat_context->pb = avio_alloc_context(player->avio_buf, player->use_avio, 0, NULL, avio_read_callback, NULL, avio_seek_callback);
            player->avformat_context->pb->opaque = player;
        }
        if (avformat_open_input(&player->avformat_context, player->url, NULL, &opts) != 0) { // if failed, no need call avformat_free_context
            av_usleep(100 * 1000);
            if (player->auto_reconnect > 0 && !(player->status & PS_CLOSE)) {
                av_log(NULL, AV_LOG_INFO, "retry to open url: %s ...\n", player->url);
            } else {
                av_log(NULL, AV_LOG_ERROR, "failed to open url: %s !\n", player->url); goto done;
            }
        } else { av_log(NULL, AV_LOG_INFO, "successed to open url: %s !\n", player->url); break; }
    }

    // find stream info
    if (avformat_find_stream_info(player->avformat_context, NULL) < 0) {
        av_log(NULL, AV_LOG_ERROR, "failed to find stream info !\n"); goto done;
    }

    // set current audio & video stream
    player->astream_index = -1; init_stream(player, AVMEDIA_TYPE_AUDIO, player->audio_stream_cur);
    player->vstream_index = -1; init_stream(player, AVMEDIA_TYPE_VIDEO, player->video_stream_cur);

    // for video
    AVRational vfrate = { .num = 1, .den = 1 };
    if (player->vstream_index != -1) {
        vfrate = player->avformat_context->streams[player->vstream_index]->avg_frame_rate;
        player->video_vwidth  = player->video_owidth  = player->vcodec_context->width;
        player->video_vheight = player->video_oheight = player->vcodec_context->height;
        if (vfrate.den == 0) vfrate.den = 1;
    }

    // calculate start_time
    player->start_time = player->avformat_context->start_time * 1000 / AV_TIME_BASE;

    // for player init params
    player->video_frame_rate   = vfrate.num / vfrate.den;
    player->video_stream_total = get_stream_total(player, AVMEDIA_TYPE_VIDEO);
    player->audio_channels     = player->acodec_context ? player->acodec_context->ch_layout.nb_channels : 0;
    player->audio_sample_rate  = player->acodec_context ? player->acodec_context->sample_rate : 0;
    player->audio_stream_total = get_stream_total(player, AVMEDIA_TYPE_AUDIO);
    player->video_codecid      = player->avformat_context->video_codec_id;
    ret = 0; // prepare ok

done:
    // send player init message
    player_send_message(player, ret == 0 ? PLAYER_OPEN_SUCCESS : PLAYER_OPEN_FAILED, NULL, 0);
    if (ret == 0 && player->open_autoplay) {
        // 本函数是在 demux 线程里跑的（handle_fseek_or_reconnect / 线程退出），
        // 不能在这里重入 player_state(1)：那会 pthread_create 并把 avdemux_thread
        // 句柄覆盖成新线程（而自己这条还活着），还会从线程内部改状态。
        // 此时只做"起播"里安全的那部分：清暂停/seek 等标志让解码线程继续跑 + reset render
        if (pthread_equal(pthread_self(), player->avdemux_thread)) {
            player_update_status(player, -1, 0);
            render_set(player->ffrender, "i_reset", (void*)-1);
        } else {
            player_set(player, PLAYER_KEY_STATE, (void*)1);
        }
    }
    return ret;
}

static int handle_fseek_or_reconnect(PLAYER *player)
{
    int PAUSE_REQ = 0, PAUSE_ACK = 0, ret = 0;

    if (player->avformat_context && (player->status & (PS_F_SEEK|PS_RECONNECT)) == 0) return 0;
    if (player->astream_index != -1) { PAUSE_REQ |= PS_A_PAUSE; PAUSE_ACK |= PS_A_PAUSE << 16; }
    if (player->vstream_index != -1) { PAUSE_REQ |= PS_V_PAUSE; PAUSE_ACK |= PS_V_PAUSE << 16; }

    // set audio & video decoding pause flags
    player_update_status(player, PAUSE_ACK, PAUSE_REQ);

    // wait for pause done
    while ((player->status & PAUSE_ACK) != PAUSE_ACK) {
        if (player->status & PS_CLOSE) return 0;
        av_usleep(20 * 1000);
    }

    if (!player->avformat_context || (player->status & PS_RECONNECT)) { // do reconnect
        if (ret == 0) player_send_message(player, PLAYER_STREAM_DISCONNECT, NULL, 0);
        ret = player_prepare_or_free(player, 1);
        if (ret == 0) player_send_message(player, PLAYER_STREAM_CONNECTED , NULL, 0);
    } else { // do seek
        av_seek_frame(player->avformat_context, -1, player->seek_pos, AVSEEK_FLAG_BACKWARD);
        if (player->astream_index != -1) avcodec_flush_buffers(player->acodec_context);
        if (player->vstream_index != -1) avcodec_flush_buffers(player->vcodec_context);
    }

    pktqueue_reset(player->pktqueue);                   // reset pktqueue
    render_set(player->ffrender, "i_reset", (void*)-1); // reset render

    // make audio & video decoding thread resume
    if (ret == 0) player_update_status(player, PS_F_SEEK|PS_RECONNECT|PAUSE_REQ|PAUSE_ACK, (player->status & PS_F_SEEK) ? (PS_A_SEEK|PS_V_SEEK) : 0);
    return ret;
}

static void check_play_completed(PLAYER *player, int av)
{
    #define MAX_COMPLETED_COUNT 20
    if (!(player->status & PS_COMPLETED) && player->avformat_context && player->avformat_context->duration != (1ull << 63)) {
        if (av) {
            if (player->v_completed_cnt < MAX_COMPLETED_COUNT) player->v_completed_cnt++;
            if (player->a_completed_cnt == MAX_COMPLETED_COUNT && player->v_completed_cnt == MAX_COMPLETED_COUNT) {
                player_update_status(player, PS_RECORD, PS_COMPLETED);
                recorder_free(player->recorder); player->recorder = NULL;
                player_send_message(player, PLAYER_PLAY_COMPLETED, NULL, 0);
            }
        } else {
            if (player->a_completed_cnt < MAX_COMPLETED_COUNT) player->a_completed_cnt++;
        }
    }
}

static void* audio_decode_thread_proc(void *param)
{
    PLAYER   *player = (PLAYER*)param;
    AVPacket *packet = NULL;
    AVFrame   frame  = {};
    int       npkt;
    while (!(player->status & PS_CLOSE)) {
        // handle audio decode pause
        if (player->status & PS_A_PAUSE) {
            player_update_status(player, 0, (PS_A_PAUSE << 16));
            av_usleep(20 * 1000); continue;
        }

        // dequeue audio packet
        if (!(packet = pktqueue_audio_dequeue(player->pktqueue, &npkt))) { check_play_completed(player, 0); av_usleep(20 * 1000); continue; }

        // decode audio packet
        int ret = avcodec_send_packet(player->acodec_context, packet);
        while (ret >= 0 && !(player->status & (PS_A_PAUSE|PS_CLOSE))) {
            if ((ret = avcodec_receive_frame(player->acodec_context, &frame)) == 0) {
                frame.pts = av_rescale_q(frame.best_effort_timestamp, player->astream_timebase, TIMEBASE_MS);
                if ( (player->status & PS_A_SEEK) && player->seek_dest - frame.pts < player->seek_diff) player_update_status(player, PS_A_SEEK, 0);
                if (!(player->status & PS_A_SEEK)) render_audio(player->ffrender, &frame, npkt);
                while ((player->status & PS_R_PAUSE) && !(player->status & (PS_CLOSE|PS_A_PAUSE|PS_A_SEEK))) av_usleep(20 * 1000);
            }
        }

        // release packet
        pktqueue_release_packet(player->pktqueue, packet);
    }
    av_frame_unref(&frame);
    return NULL;
}

static void* video_decode_thread_proc(void *param)
{
    PLAYER   *player  = (PLAYER*)param;
    AVPacket *packet  = NULL;
    AVFrame   frame[2]= {};
    int       npkt, idx = 0;
    while (!(player->status & PS_CLOSE)) {
        // handle video decode pause
        if (player->status & PS_V_PAUSE) {
            player_update_status(player, 0, (PS_V_PAUSE << 16));
            av_usleep(20 * 1000); continue;
        }

        // dequeue video packet
        if (!(packet = pktqueue_video_dequeue(player->pktqueue, &npkt))) { check_play_completed(player, 1); render_video(player->ffrender, &frame[idx], npkt); continue; }

        // decode video packet
decode: int ret = avcodec_send_packet(player->vcodec_context, packet);
        if (ret == -1 && player->vcodec_context->hw_device_ctx) { // if hardware decode failed fallback to software decode
            player->vcodec_context->get_format    = player->hwdec_get_format_sw;
            player->vcodec_context->hw_device_ctx = NULL;
            goto decode;
        }
        while (ret >= 0 && !(player->status & (PS_V_PAUSE|PS_CLOSE))) {
            if ((ret = avcodec_receive_frame(player->vcodec_context, &frame[idx])) == 0) {
                frame[idx].pts = av_rescale_q(frame[idx].best_effort_timestamp, player->vstream_timebase, TIMEBASE_MS);
                if ((player->status & PS_V_SEEK) && player->seek_dest - frame[idx].pts <= player->seek_diff) player_update_status(player, PS_V_SEEK, 0);
                else if (frame[idx].format == player->hwdec_fmt) {
                    if (av_hwframe_transfer_data(&(frame[(idx + 1) % 2]), &(frame[idx]), 0) >= 0) {
                        frame[(idx + 1) % 2].pts = frame[idx].pts;
                        idx = (idx + 1) % 2;
                    }
                }
                do {
                    if (!(player->status & PS_V_SEEK)) render_video(player->ffrender, &frame[idx], npkt);
                } while ((player->status & PS_R_PAUSE) && !(player->status & (PS_CLOSE|PS_V_PAUSE|PS_V_SEEK)));
            }
            idx = (idx + 1) % 2;
        }

        // release packet
        pktqueue_release_packet(player->pktqueue, packet);
    }
    av_frame_unref(&(frame[0]));
    av_frame_unref(&(frame[1]));
    return NULL;
}

static void* av_demux_thread_proc(void *param)
{
    PLAYER   *player = (PLAYER*)param;
    AVPacket *packet = NULL;
    player->pktqueue = pktqueue_create(0);
    while (!(player->status & PS_CLOSE)) {
        if (handle_fseek_or_reconnect(player) != 0) {
            if (!player->auto_reconnect) break;
            continue;
        }
        if ((packet = pktqueue_request_packet(player->pktqueue)) == NULL) continue;

        if (player->recorder == NULL && (player->status & PS_RECORD)) {
            player->recorder = recorder_init(player->rec, player->avformat_context);
        } else if (player->recorder != NULL && !(player->status & PS_RECORD)) {
            recorder_free(player->recorder); player->recorder = NULL;
        }

        if (av_read_frame(player->avformat_context, packet) < 0) {
            pktqueue_release_packet(player->pktqueue, packet);
            if (player->auto_reconnect > 0 && av_gettime_relative() - player->read_timelast > player->auto_reconnect * 1000) {
                player_update_status(player, 0, PS_RECONNECT);
            }
            av_usleep(20 * 1000);
        } else {
            player->read_timelast = av_gettime_relative();
            recorder_packet(player->recorder, packet);
            if      (packet->stream_index == player->astream_index) pktqueue_audio_enqueue (player->pktqueue, packet); // audio
            else if (packet->stream_index == player->vstream_index) pktqueue_video_enqueue (player->pktqueue, packet); // video
            else                                                    pktqueue_release_packet(player->pktqueue, packet); // other
        }
    }
    player_prepare_or_free(player, 0);
    recorder_free   (player->recorder); player->recorder = NULL;
    pktqueue_destroy(player->pktqueue); player->pktqueue = NULL;
    return NULL;
}

static void player_state(void *ctx, int state)
{
    if (!ctx) return;
    PLAYER *player = ctx;

    if (state == 0 || state == 4) { // 0 = close, 4 = close then reopen
        // 1) 一次加锁完成：先打断可能正阻塞在 io_read 里的拉流源（avudp 的读回调要等
        //    timeout_ms 才返回 EOF，不打断的话 close 会被拖住最长一个 timeout，默认 10s），
        //    再置 PS_CLOSE 让工作线程退出。io_abort 覆盖"刚好在重连、avudpsrc 还没挂上"
        //    的时间窗，见 player_prepare_or_free()
        pthread_mutex_lock(&player->lock);
        player->io_abort = 1;
        if (player->avudpsrc) avudpsrc_abort((AVUDPSRC*)player->avudpsrc);
        player->status = PS_CLOSE;
        pthread_mutex_unlock(&player->lock);

        // 2) join 必须放在锁外：工作线程退出路径会调 player_update_status() 拿同一把 lock，
        //    持锁 join 一旦撞上就是死锁
        if (player->adecode_thread) { pthread_join(player->adecode_thread, NULL); player->adecode_thread = (pthread_t)NULL; } // wait audio decoding thread exit
        if (player->vdecode_thread) { pthread_join(player->vdecode_thread, NULL); player->vdecode_thread = (pthread_t)NULL; } // wait video decoding thread exit
        if (player->avdemux_thread) { pthread_join(player->avdemux_thread, NULL); player->avdemux_thread = (pthread_t)NULL; } // wait avdemux thread exit

        pthread_mutex_lock(&player->lock);
        player->status = 0;
        pthread_mutex_unlock(&player->lock);

        if (state == 0) return;
        state = 1; // 4 = 关闭后重开
    }

    pthread_mutex_lock(&player->lock);
    player->io_abort = 0; // 重新起播前清掉 abort 标记
    switch (state) {
    case 1:
        if (!player->avdemux_thread) pthread_create(&player->avdemux_thread, NULL, av_demux_thread_proc    , player);
        if (!player->adecode_thread) pthread_create(&player->adecode_thread, NULL, audio_decode_thread_proc, player);
        if (!player->vdecode_thread) pthread_create(&player->vdecode_thread, NULL, video_decode_thread_proc, player);
        render_set(player->ffrender, "i_reset", (void*)-1);
        player->status &= PS_CLOSE;
        break;
    case 2:
        player->status |= PS_R_PAUSE;
        break;
    }
    pthread_mutex_unlock(&player->lock);
}

void* player_init(void *params, PFN_PLAYER_CB callback, void *cbctx)
{
    if (!params) return NULL;
    char strval[256] = "";
    char url[PATH_MAX] = "";
    int  use_avio, is_avudp;

    parse_params(params, "s_url", url, sizeof(url));
    // avudp:// 的 pb 由 avudpsrc 提供，环形缓冲也由它按 i_use_avio 自己申请，
    // 这里再跟在 PLAYER 后面留一份纯属浪费（i_use_avio 动辄几 MB）
    is_avudp = (strncmp(url, "avudp://" , 8) == 0) ||
               (strncmp(url, "avudps://", 9) == 0) ||
               (strncmp(url, "avudpc://", 9) == 0);
    use_avio = atoi(parse_params(params, "i_use_avio", strval, sizeof(strval)) ? strval : "0");
    use_avio = ALIGN(use_avio, 256);

    PLAYER *player = (PLAYER*)calloc(1, sizeof(PLAYER) + (is_avudp ? 0 : use_avio));
    if (!player) return NULL;

    player->callback = callback ? callback : player_callback;
    player->cbctx    = cbctx;
    player->hwdec_fmt= AV_PIX_FMT_NONE;

    player->video_vwidth     = atoi(parse_params(params, "i_video_vwidth"      , strval, sizeof(strval)) ? strval : "0");
    player->video_vheight    = atoi(parse_params(params, "i_video_vheight"     , strval, sizeof(strval)) ? strval : "0");
    player->video_frame_rate = atoi(parse_params(params, "i_video_frame_rate"  , strval, sizeof(strval)) ? strval : "0");
    player->video_stream_cur = atoi(parse_params(params, "i_video_stream_cur"  , strval, sizeof(strval)) ? strval : "0");
    player->video_codecid    = atoi(parse_params(params, "i_video_codecid"     , strval, sizeof(strval)) ? strval : "0");
    player->audio_stream_cur = atoi(parse_params(params, "i_audio_stream_cur"  , strval, sizeof(strval)) ? strval : "0");
    player->init_timeout     = atoi(parse_params(params, "i_init_timeout"      , strval, sizeof(strval)) ? strval : "0");
    player->open_autoplay    = atoi(parse_params(params, "i_open_autoplay"     , strval, sizeof(strval)) ? strval : "0");
    player->auto_reconnect   = atoi(parse_params(params, "i_auto_reconnect"    , strval, sizeof(strval)) ? strval : "0");
    player->rtsp_transport   = atoi(parse_params(params, "i_rtsp_transport"    , strval, sizeof(strval)) ? strval : "0");
    player->use_avio         = use_avio;
    player->avio_buf         = is_avudp ? NULL : (uint8_t*)(player + 1);
    parse_params(params, "s_hwdec_name", player->hwdec_str, sizeof(player->hwdec_str));
    snprintf(player->url, sizeof(player->url), "%s", url);

    // init network
    avformat_network_init();

    // for hwdec
    if (strlen(player->hwdec_str) > 0) {
        player->hwdec_type = av_hwdevice_find_type_by_name(player->hwdec_str);
        player->hwdec_fmt  = find_fmt_by_hw_type(player->hwdec_type);
    }

    // setup log
    av_log_set_level   (AV_LOG_WARNING);
    av_log_set_callback(avlog_callback);

    player->status   = PS_A_PAUSE|PS_V_PAUSE|PS_R_PAUSE; // make sure player paused
    player->ffrender = render_init(NULL, player->callback, player->cbctx);
    render_set(player->ffrender, PLAYER_KEY_AVSYNC_MODE, (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_AVSYNC_MODE, strval, sizeof(strval)) ? strval : "0"));
    render_set(player->ffrender, PLAYER_KEY_AUDIO_NPKT , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_AUDIO_NPKT , strval, sizeof(strval)) ? strval : "0"));
    render_set(player->ffrender, PLAYER_KEY_VIDEO_NPKT , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_VIDEO_NPKT , strval, sizeof(strval)) ? strval : "0"));

    pthread_mutex_init(&player->lock, NULL); // init lock
    if (player->url[0] && player->open_autoplay) player_set(player, PLAYER_KEY_STATE, (void*)1);
    return player;
}

void player_exit(void *ctx)
{
    if (!ctx) return;
    PLAYER *player = ctx;
    player_state(player, 0);
    pthread_mutex_destroy(&player->lock);
    render_exit(player->ffrender);
    avformat_network_deinit(); // deinit network
    free(player);
}

static void player_seek(void *ctx, int64_t ms)
{
    if (!ctx) return;
    PLAYER *player = ctx;
    if (player->status & (PS_F_SEEK|PS_A_SEEK|PS_V_SEEK)) { av_log(NULL, AV_LOG_WARNING, "seek busy !\n"); return; }
    player->seek_dest =  player->start_time + ms;
    player->seek_pos  = (player->start_time + ms) * AV_TIME_BASE / 1000;
    player->seek_diff = 50;
    player->a_completed_cnt = 0;
    player->v_completed_cnt = 0;
    player_update_status(player, PS_COMPLETED, PS_F_SEEK);
}

long player_set(void *ctx, char *key, void *val)
{
    if (!ctx || !key) return -1;
    PLAYER *player = ctx;
    if (key == PLAYER_KEY_MEDIA_POSITION) {
        player_seek(player, (intptr_t)val);
    } else if (strcmp(key, PLAYER_KEY_URL) == 0 && val) {
        strncpy(player->url, val, sizeof(player->url) - 1);
        if (player->url[0] && player->open_autoplay) player_set(player, PLAYER_KEY_STATE, (void*)4);
    } else if (strcmp(key, PLAYER_KEY_STATE) == 0) {
        player_state(player, (intptr_t)val);
    } else if (strcmp(key, PLAYER_KEY_RECFILE) == 0) {
        if (val) {
            strncpy(player->rec, val, sizeof(player->rec) - 1);
            player->status |=  PS_RECORD;
        } else {
            player->status &= ~PS_RECORD;
        }
    } else {
        return render_set(player->ffrender, key, val);
    }
    return 0;
}

long player_get(void *ctx, char *key, void *val)
{
    if (!ctx || !key) return 0;
    PLAYER  *player = ctx;
    uint32_t position;
    switch ((intptr_t)key) {
    case (intptr_t)PLAYER_KEY_MEDIA_DURATION:
        return (player->avformat_context ? (player->avformat_context->duration * 1000 / AV_TIME_BASE) : 1);
    case (intptr_t)PLAYER_KEY_MEDIA_POSITION:
        position = (intptr_t)render_get(player->ffrender, key, NULL);
        return (position > player->start_time ? position - player->start_time : position);
    case (intptr_t)PLAYER_KEY_VIDEO_WIDTH:
        return (player->vcodec_context ? player->video_owidth  : 0);
    case (intptr_t)PLAYER_KEY_VIDEO_HEIGHT:
        return (player->vcodec_context ? player->video_oheight : 0);
    }
    if (strcmp(key, PLAYER_KEY_VERSION) == 0) return (long)FANPLAYER_VERSION;
    if (strcmp(key, PLAYER_KEY_URL    ) == 0) return (long)player->url;
    if (strcmp(key, PLAYER_KEY_STATE  ) == 0) {
        if (player->status & PS_R_PAUSE) return 2;
        if (!player->avdemux_thread && !player->adecode_thread && !player->vdecode_thread) return 0;
        return 1;
    }
    if (strcmp(key, PLAYER_KEY_RECFILE  ) == 0) return (long)player->rec;
    if (strcmp(key, PLAYER_KEY_RECORDING) == 0) return (intptr_t)((player->status & PS_RECORD) ? player->rec : NULL);
    return render_get(player->ffrender, key, val);
}

void player_dump(void *ctx, char *str, int len, int page)
{
    if (!ctx || !str || !len) return;
    PLAYER  *player = ctx;
    int      pos = 0, n;

    #define DUMP(fmt, ...) \
        do { \
            if (pos < len) { \
                n = snprintf(str + pos, len - pos, fmt "\n", ##__VA_ARGS__); \
                if (n > 0) pos += n; \
            } \
        } while(0)

    DUMP("=== PLAYER DUMP ===");
    // format
    DUMP("avformat_context: %p", player->avformat_context);

    // audio
    DUMP("acodec_context  : %p", player->acodec_context);
    DUMP("astream_index   : %d", player->astream_index);
    DUMP("astream_timebase: %d/%d", player->astream_timebase.num, player->astream_timebase.den);

    // video
    DUMP("vcodec_context  : %p", player->vcodec_context);
    DUMP("vstream_index   : %d", player->vstream_index);
    DUMP("vstream_timebase: %d/%d", player->vstream_timebase.num, player->vstream_timebase.den);

    // pointers
    DUMP("pktqueue        : %p", player->pktqueue);
    DUMP("recorder        : %p", player->recorder);
    DUMP("ffrender        : %p", player->ffrender);
    DUMP("callback        : %p", player->callback);
    DUMP("cbctx           : %p", player->cbctx);

    // status & seek
    DUMP("status          : 0x%x", player->status);
    DUMP("seek_pos        : %lld", (long long)player->seek_pos);
    DUMP("seek_dest       : %lld", (long long)player->seek_dest);
    DUMP("seek_diff       : %d",   player->seek_diff);

    // threads
    DUMP("avdemux_thread  : %lu", (unsigned long)player->avdemux_thread);
    DUMP("adecode_thread  : %lu", (unsigned long)player->adecode_thread);
    DUMP("vdecode_thread  : %lu", (unsigned long)player->vdecode_thread);

    // timeout & time
    DUMP("read_timelast   : %lld", (long long)player->read_timelast);
    DUMP("read_timeout    : %lld", (long long)player->read_timeout);
    DUMP("start_time      : %lld", (long long)player->start_time);

    // completed cnt
    DUMP("a_completed_cnt : %d", player->a_completed_cnt);
    DUMP("v_completed_cnt : %d", player->v_completed_cnt);

    // video
    DUMP("video_vwidth      : %d", player->video_vwidth);
    DUMP("video_vheight     : %d", player->video_vheight);
    DUMP("video_owidth      : %d", player->video_owidth);
    DUMP("video_oheight     : %d", player->video_oheight);
    DUMP("video_frame_rate  : %d", player->video_frame_rate);
    DUMP("video_stream_total: %d", player->video_stream_total);
    DUMP("video_stream_cur  : %d", player->video_stream_cur);
    DUMP("video_codecid     : %d", player->video_codecid);

    // audio
    DUMP("audio_channels    : %d", player->audio_channels);
    DUMP("audio_sample_rate : %d", player->audio_sample_rate);
    DUMP("audio_stream_total: %d", player->audio_stream_total);
    DUMP("audio_stream_cur  : %d", player->audio_stream_cur);

    // params
    DUMP("init_timeout  : %d", player->init_timeout);
    DUMP("open_autoplay : %d", player->open_autoplay);
    DUMP("auto_reconnect: %d", player->auto_reconnect);
    DUMP("rtsp_transport: %d", player->rtsp_transport);

    // avio
    DUMP("use_avio: %d", player->use_avio);
    DUMP("avio_buf: %p", player->avio_buf);

    // hwdec
    DUMP("hwdec_str          : %s", player->hwdec_str);
    DUMP("hwdec_type         : %d", player->hwdec_type);
    DUMP("hwdec_fmt          : %d", player->hwdec_fmt);
    DUMP("hwdec_devctx       : %p", player->hwdec_devctx);
    DUMP("hwdec_get_format_sw: %p", player->hwdec_get_format_sw);

    // strings
    DUMP("rec: %s", player->rec);
    DUMP("url: %s", player->url);
    DUMP("===================");

    #undef DUMP
}
