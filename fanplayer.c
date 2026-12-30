#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#ifdef WIN32
#include <windows.h>
#endif

#include "pktqueue.h"
#include "recorder.h"
#include "ffrender.h"
#include "avudpsrc.h"
#include "ffrdpsrc.h"
#include "datarate.h"
#include "fanplayer.h"
#ifdef WITH_LIBAVDEV
#include "libavdev/vdev.h"
#endif
#ifdef WITH_LIBHW
#include "libhw/vdev.h"
#endif

#include "libavutil/avutil.h"
#include "libavutil/avstring.h"
#include "libavutil/time.h"
#include "libavutil/hwcontext.h"
#ifdef WIN32
#include "libavutil/hwcontext_dxva2.h"
#endif
#include "libavutil/opt.h"
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavdevice/avdevice.h"
#include "libavfilter/avfilter.h"
#include "libavfilter/buffersrc.h"
#include "libavfilter/buffersink.h"
#include "libswscale/swscale.h"

#define ALIGN(a, b) (((a) + (b) - 1) & ~((b) - 1))

// 视频关键帧索引：mpegts 等没有索引表的容器，av_seek_frame(-1) 只会做二进制搜索落到任意包，
// 如果落在非关键帧上，H.264 解码器要等到下一个关键帧才出帧（单 GOP 文件甚至永远等不到），
// 表现为 seek/单步后退没反应、PS_V_SEEK 一直清不掉。所以由 demux 线程顺带记录视频关键帧，
// seek 时先按目标时间找到它之前最近的关键帧，再以该关键帧的流时间戳发起 seek。
// 注意：有 B 帧时关键帧的 dts 比 pts 早若干帧，按 dts 判断"是否在目标之前"会把当前 GOP 的关键帧
// 误认成在目标之前（后退到关键帧前几帧时就会 seek 到当前关键帧、原地不动），所以记录用 pts，
// 真正发起 seek 用 dts。
#define KEYFRAME_MAX 4096
typedef struct {
    int64_t dts; // 视频流 time_base 下的解码时间戳（seek 用）
    int64_t ms;  // 该关键帧的显示时间 pts（ms，与 seek_dest / frame.pts 同一时间轴，用于比较）
} VIDEO_KEYFRAME;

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
    #define PS_R_STEP     (1 << 10) // step one frame while rendering pause
    uint32_t         status;
    int64_t          seek_pos ;
    int64_t          seek_dest;
    int              seek_diff;
    VIDEO_KEYFRAME  *keyframes;
    int              keyframe_cnt;

    pthread_mutex_t  status_lock;
    pthread_mutex_t  player_lock;
    pthread_t        avdemux_thread;
    pthread_t        adecode_thread;
    pthread_t        vdecode_thread;

    // player init timeout, and init params
    int64_t          read_timelast;
    int64_t          read_timeout;
    int64_t          start_time;
    int              render_paused; // 已通知 ffrender 的暂停态（暂停/播放完成时缓存 last_frame）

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
    void    *avudpsrc;             // avudp 拉流源（avudp:// 时非 NULL）
    void    *ffrdpsrc;             // ffrdp 拉流源（ffrdponffp2p:// 时非 NULL）
    char     p2p_dtoken[128];      // w  p2p 设备凭证（init_params 的 ffp2p_dtoken:，空 = 没有）

    char         hwdec_str[32];
    int          hwdec_type;
    int          hwdec_fmt;
    AVBufferRef *hwdec_devctx;
    void        *hwdec_get_format_sw;
    int          hwdec_zerocopy; // 1: dxva2 shared d3d device + app POST_SURFACE zero-copy render enabled
    int          hwdec_active;   // 1: get_format_hw actually selected hwdec_fmt for current stream

    char  rec[PATH_MAX]; // record file
    char  url[PATH_MAX]; // open url
    int   live;          // 1: live stream (rtsp/rtmp/ffrdp/avudp), pause disabled
    int   avsync_user;   // 1: i_avts_sync_mode explicitly set by user (do not override default for live)
    int   remote_mouse_speed;  // w  远程控制鼠标速度百分比，默认 PLAYER_REMOTE_MOUSE_SPEED_DEFAULT
    int   remote_mouse_rem_x;  // r  速度缩放余数（慢速时累积避免位移丢失）
    int   remote_mouse_rem_y;

    // video deinterlace (yadif: buffer -> yadif -> buffersink)
    int               video_deinterlace; // w  0 - disable, 1 - enable
    AVFilterGraph    *vfilter_graph;
    AVFilterContext  *vfilter_src_ctx;
    AVFilterContext  *vfilter_sink_ctx;
    int               vfilter_w;
    int               vfilter_h;
    int               vfilter_fmt;
    struct SwsContext*vfilter_sws;       // NV12 等不被 yadif 支持时转 yuv420p
    int               vfilter_sws_w;
    int               vfilter_sws_h;
    int               vfilter_sws_fmt;
    AVFrame          *vfilter_cvt;

    // datarate (bytes/s)
    void             *datarate;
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
    if (player->status & PS_CLOSE) return AVERROR_EOF; // 关闭时立即打断阻塞中的网络 I/O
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
    pthread_mutex_lock(&player->status_lock);
    player->status = (player->status & ~clear) | set;
    uint32_t status = player->status;
    pthread_mutex_unlock(&player->status_lock);
    // 播放中不缓存全分辨率 last_frame（省内存）；暂停/播放完成时才让渲染端保留当前帧，
    // 供 zoom/stretch/旋转等重绘使用。
    int paused = (status & (PS_R_PAUSE|PS_COMPLETED)) ? 1 : 0;
    if (player->ffrender && player->render_paused != paused) {
        player->render_paused = paused;
        render_set(player->ffrender, "i_paused", (void*)(intptr_t)paused);
    }
}

static int url_is_live(const char *url)
{
    if (!url) return 0;
    return strncmp(url, "rtsp://"        , 7 ) == 0
        || strncmp(url, "rtmp://"        , 7 ) == 0
        || strncmp(url, "ffrdp://"       , 8 ) == 0
        || strncmp(url, "ffrdponffp2p://", 15) == 0
        || strncmp(url, "avudp://"       , 8 ) == 0
        || strncmp(url, "avudponffp2p://", 15) == 0;
}

// URL 变化时更新直播标志；未显式设置 i_avts_sync_mode 时，直播流缺省 2（无 avts 同步），文件恢复 0
static void player_update_live(PLAYER *player)
{
    int live = url_is_live(player->url);
    player->live = live;
    if (!player->avsync_user && player->ffrender) {
        render_set(player->ffrender, PLAYER_KEY_AVSYNC_MODE, (void*)(intptr_t)(live ? 2 : 0));
    }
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
    for (p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == player->hwdec_fmt) { player->hwdec_active = 1; return *p; }
    }
    // 当前解码器不支持该硬解格式（如非 H.264/HEVC、或 DXVA2 不支持的 profile/PixFmt）：
    // 回退到原软件 get_format，而不是返回 AV_PIX_FMT_NONE 让 avcodec_open2 直接失败。
    player->hwdec_active = 0;
    if (player->hwdec_get_format_sw) {
        typedef enum AVPixelFormat (*PFN_GET_FORMAT)(AVCodecContext*, const enum AVPixelFormat*);
        return ((PFN_GET_FORMAT)player->hwdec_get_format_sw)(ctx, pix_fmts);
    }
    return pix_fmts[0];
}

#ifdef WIN32
// 与应用/渲染端（libhw vdev）共用同一个 D3D9 设备：从应用取回 vdev 在其 D3D9 设备上创建的
// IDirect3DDeviceManager9，填进 AVHWDeviceContext 的 AVDXVA2DeviceContext。
// 这样 DXVA2 解码输出表面与渲染设备同设备，可直接 StretchRect 零拷贝呈现；失败则回落默认路径。
static int hwdec_create_dxva2_shared(PLAYER *player)
{
    void *devmgr = NULL;
    if (!player->callback(player->cbctx, PLAYER_VDEV_GET_D3D_DEVMGR, &devmgr, sizeof(devmgr)) || !devmgr) return -1;
    AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_DXVA2);
    if (!ref) return -1;
    AVHWDeviceContext   *devctx = (AVHWDeviceContext*)ref->data;
    AVDXVA2DeviceContext *hwctx = (AVDXVA2DeviceContext*)devctx->hwctx;
    hwctx->devmgr = (IDirect3DDeviceManager9*)devmgr;
    if (av_hwdevice_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return -1;
    }
    player->hwdec_devctx   = ref;
    player->hwdec_zerocopy = 1; // 应用已提供共享设备管理器；POST_SURFACE 失败时每帧自动回退软件渲染
    return 0;
}
#endif

long player_vdev_handle_dxva2_hwaccel(void *vdev, int msg, void *buf, int len)
{
#if defined(WITH_LIBHW) || defined(WITH_LIBAVDEV)
    if (!vdev) return 0;
    if (msg == PLAYER_VDEV_GET_D3D_DEVMGR) {
        if (!buf || len < (int)sizeof(void*)) return 0;
        void *devmgr = NULL;
        if (vdev_get(vdev, VDEV_KEY_D3D_DEVMGR, &devmgr) == 0 && devmgr) {
            *(void**)buf = devmgr;
            return 1;
        }
        return 0;
    }
    if (msg == PLAYER_VDEV_POST_SURFACE) {
        (void)len;
        EXTERNAL_SURFACE *ext = buf;
        if (!ext || !ext->surface) {
            // surface == NULL: 仅更新当前外部帧的裁剪/填充参数（暂停时 zoom/stretch），不重新上传
            if (!ext) return 0;
            if (vdev_post_surface(vdev, 0, NULL, ext->width, ext->height,
                                  ext->src_x, ext->src_y, ext->src_w, ext->src_h, ext->stretch) != 0) {
                return 0;
            }
            vdev_render(vdev);
            return 1;
        }
        if (vdev_post_surface(vdev, 0, ext->surface, ext->width, ext->height,
                              ext->src_x, ext->src_y, ext->src_w, ext->src_h, ext->stretch) != 0) {
            return 0; // 失败由 fanplayer 回退软件下载路径
        }
        vdev_render(vdev);
        return 1;
    }
#else
    (void)vdev; (void)msg; (void)buf; (void)len;
#endif
    return 0;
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
    case AVMEDIA_TYPE_VIDEO: {
        AVCodecParameters *par = player->avformat_context->streams[idx]->codecpar;
        player->vcodec_context   = avcodec_alloc_context3(decoder);
        player->vstream_timebase = player->avformat_context->streams[idx]->time_base;
        if (player->vcodec_context) avcodec_parameters_to_context(player->vcodec_context, par);
        player->hwdec_active = 0;

        int hw_try = player->hwdec_fmt != AV_PIX_FMT_NONE && player->hwdec_type != AV_HWDEVICE_TYPE_NONE;
        if (hw_try) { // for hwdec
            player->hwdec_get_format_sw        = player->vcodec_context->get_format;
            player->vcodec_context->opaque     = player;
            player->vcodec_context->get_format = get_format_hw;
            ret = -1;
#ifdef WIN32
            if (player->hwdec_type == AV_HWDEVICE_TYPE_DXVA2) ret = hwdec_create_dxva2_shared(player);
#endif
            if (ret < 0) ret = av_hwdevice_ctx_create(&player->hwdec_devctx, player->hwdec_type, NULL, NULL, 0);
            if (ret >= 0) {
                player->vcodec_context->hw_device_ctx = av_buffer_ref(player->hwdec_devctx);
            } else {
                // 硬件设备上下文创建失败：按软件解码打开
                av_log(NULL, AV_LOG_WARNING, "failed to create hwdec device (%s), fallback to software !\n", player->hwdec_str);
                if (player->hwdec_devctx) av_buffer_unref(&player->hwdec_devctx);
                player->vcodec_context->get_format = player->hwdec_get_format_sw;
                player->vcodec_context->opaque     = NULL;
                player->hwdec_active   = 0;
                player->hwdec_zerocopy = 0;
            }
        }

        if (decoder && player->vcodec_context && avcodec_open2(player->vcodec_context, decoder, NULL) == 0) {
            player->vstream_index = idx;
        } else if (hw_try && player->vcodec_context && player->vcodec_context->hw_device_ctx) {
            // 硬解打开失败（解码器不支持该硬解格式 / 初始化失败）：重建上下文重试软件解码
            av_log(NULL, AV_LOG_WARNING, "hwdec open failed, fallback to software decoder !\n");
            avcodec_free_context(&player->vcodec_context);
            if (player->hwdec_devctx) av_buffer_unref(&player->hwdec_devctx);
            player->hwdec_active        = 0;
            player->hwdec_zerocopy      = 0;
            player->hwdec_get_format_sw = NULL;
            player->vcodec_context      = avcodec_alloc_context3(decoder);
            if (player->vcodec_context) {
                avcodec_parameters_to_context(player->vcodec_context, par);
                if (decoder && avcodec_open2(player->vcodec_context, decoder, NULL) == 0) {
                    player->vstream_index = idx;
                } else {
                    av_log(NULL, AV_LOG_WARNING, "failed to find or open decoder for video !\n");
                }
            } else {
                av_log(NULL, AV_LOG_WARNING, "failed to find or open decoder for video !\n");
            }
        } else {
            av_log(NULL, AV_LOG_WARNING, "failed to find or open decoder for video !\n");
        }
        break;
    }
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

static int vfilter_pixfmt_supported(int fmt)
{
    switch (fmt) {
    case AV_PIX_FMT_YUV420P:   case AV_PIX_FMT_YUV422P:   case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUV410P:   case AV_PIX_FMT_YUV411P:   case AV_PIX_FMT_YUV440P:
    case AV_PIX_FMT_GRAY8:     case AV_PIX_FMT_GRAY16:
    case AV_PIX_FMT_YUVJ420P:  case AV_PIX_FMT_YUVJ422P:  case AV_PIX_FMT_YUVJ444P: case AV_PIX_FMT_YUVJ440P:
    case AV_PIX_FMT_YUV420P9:  case AV_PIX_FMT_YUV422P9:  case AV_PIX_FMT_YUV444P9:
    case AV_PIX_FMT_YUV420P10: case AV_PIX_FMT_YUV422P10: case AV_PIX_FMT_YUV444P10:
    case AV_PIX_FMT_YUV420P12: case AV_PIX_FMT_YUV422P12: case AV_PIX_FMT_YUV444P12:
    case AV_PIX_FMT_YUV420P14: case AV_PIX_FMT_YUV422P14: case AV_PIX_FMT_YUV444P14:
    case AV_PIX_FMT_YUV420P16: case AV_PIX_FMT_YUV422P16: case AV_PIX_FMT_YUV444P16:
    case AV_PIX_FMT_YUVA420P:  case AV_PIX_FMT_YUVA422P:  case AV_PIX_FMT_YUVA444P:
    case AV_PIX_FMT_GBRP:      case AV_PIX_FMT_GBRP9:     case AV_PIX_FMT_GBRP10:
    case AV_PIX_FMT_GBRP12:    case AV_PIX_FMT_GBRP14:    case AV_PIX_FMT_GBRP16:
    case AV_PIX_FMT_GBRAP:
        return 1;
    default:
        return 0;
    }
}

static void vfilter_graph_free(PLAYER *player)
{
    if (player->vfilter_graph) {
        avfilter_graph_free(&player->vfilter_graph);
        player->vfilter_src_ctx  = NULL;
        player->vfilter_sink_ctx = NULL;
        player->vfilter_w        = 0;
        player->vfilter_h        = 0;
        player->vfilter_fmt      = AV_PIX_FMT_NONE;
    }
}

static void vfilter_free(PLAYER *player)
{
    vfilter_graph_free(player);
    if (player->vfilter_sws) { sws_freeContext(player->vfilter_sws); player->vfilter_sws = NULL; }
    player->vfilter_sws_w = player->vfilter_sws_h = 0;
    player->vfilter_sws_fmt = AV_PIX_FMT_NONE;
    if (player->vfilter_cvt) av_frame_free(&player->vfilter_cvt);
}

static int vfilter_graph_init(PLAYER *player, AVFrame *frame)
{
    const AVFilter *filter_src  = avfilter_get_by_name("buffer");
    const AVFilter *filter_sink = avfilter_get_by_name("buffersink");
    AVFilterInOut *inputs = NULL, *outputs = NULL;
    char args[256];
    int ret = AVERROR(ENOMEM);

    vfilter_graph_free(player);
    if (!filter_src || !filter_sink) return -1;
    player->vfilter_graph = avfilter_graph_alloc();
    if (!player->vfilter_graph) return -1;

    snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1",
             frame->width, frame->height, frame->format, TIMEBASE_MS.num, TIMEBASE_MS.den);
    ret = avfilter_graph_create_filter(&player->vfilter_src_ctx, filter_src, "in", args, NULL, player->vfilter_graph);
    if (ret >= 0) ret = avfilter_graph_create_filter(&player->vfilter_sink_ctx, filter_sink, "out", NULL, NULL, player->vfilter_graph);
    if (ret >= 0) {
        inputs  = avfilter_inout_alloc();
        outputs = avfilter_inout_alloc();
        if (!inputs || !outputs) ret = AVERROR(ENOMEM);
    }
    if (ret >= 0) {
        inputs->name        = av_strdup("out");
        inputs->filter_ctx  = player->vfilter_sink_ctx;
        inputs->pad_idx     = 0;
        outputs->name       = av_strdup("in");
        outputs->filter_ctx = player->vfilter_src_ctx;
        outputs->pad_idx    = 0;
        ret = avfilter_graph_parse_ptr(player->vfilter_graph, "yadif=0:-1:1", &inputs, &outputs, NULL);
    }
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (ret >= 0) ret = avfilter_graph_config(player->vfilter_graph, NULL);
    if (ret < 0) {
        av_log(NULL, AV_LOG_WARNING, "vfilter graph init failed: %d !\n", ret);
        vfilter_graph_free(player);
        return -1;
    }
    player->vfilter_w   = frame->width;
    player->vfilter_h   = frame->height;
    player->vfilter_fmt = frame->format;
    return 0;
}

static AVFrame* vfilter_convert(PLAYER *player, AVFrame *frame)
{
    if ( !player->vfilter_sws || player->vfilter_sws_w != frame->width
      || player->vfilter_sws_h != frame->height || player->vfilter_sws_fmt != frame->format) {
        if (player->vfilter_sws) sws_freeContext(player->vfilter_sws);
        player->vfilter_sws = sws_getContext(frame->width, frame->height, frame->format,
            frame->width, frame->height, AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
        player->vfilter_sws_w   = frame->width;
        player->vfilter_sws_h   = frame->height;
        player->vfilter_sws_fmt = frame->format;
        if (!player->vfilter_sws) return NULL;
    }
    if (!player->vfilter_cvt) player->vfilter_cvt = av_frame_alloc();
    if (!player->vfilter_cvt) return NULL;
    av_frame_unref(player->vfilter_cvt);
    player->vfilter_cvt->format = AV_PIX_FMT_YUV420P;
    player->vfilter_cvt->width  = frame->width;
    player->vfilter_cvt->height = frame->height;
    if (av_frame_get_buffer(player->vfilter_cvt, 0) < 0) return NULL;
    sws_scale(player->vfilter_sws, (const uint8_t* const*)frame->data, frame->linesize, 0, frame->height,
              player->vfilter_cvt->data, player->vfilter_cvt->linesize);
    player->vfilter_cvt->pts = frame->pts;
    return player->vfilter_cvt;
}

static void video_wait_pause(PLAYER *player)
{
    while ((player->status & PS_R_PAUSE) && !(player->status & (PS_CLOSE|PS_V_PAUSE|PS_V_SEEK))) {
        if (player->status & PS_R_STEP) {
            player_update_status(player, PS_R_STEP, 0);
            break;
        }
        av_usleep(20 * 1000);
    }
}

static void video_render_frame(PLAYER *player, AVFrame *frame, int npkt)
{
    if (!(player->status & PS_V_SEEK)) render_video(player->ffrender, frame, npkt, 0);
    video_wait_pause(player);
}

static void player_send_message(PLAYER *player, int msg, void *buf, int len) {
    uint32_t status;
    pthread_mutex_lock(&player->status_lock);
    status = player->status;
    pthread_mutex_unlock(&player->status_lock);
    if (!(status & PS_CLOSE)) player->callback(player->cbctx, msg, buf, len);
}

static int dshow_dev_supports(AVDeviceInfo *dev, enum AVMediaType type)
{
    int i;
    if (!dev || !dev->media_types) return 0;
    for (i = 0; i < dev->nb_media_types; i++) {
        if (dev->media_types[i] == type) return 1;
    }
    return 0;
}

// 解析 dshow 单个设备参数：auto = 第一个设备，纯数字 = 该媒体类型的设备序号（从 0 开始），否则按原设备名交给 ffmpeg
static int dshow_resolve_spec(enum AVMediaType type, const char *spec, char *out, int outlen)
{
    const char *type_name = type == AVMEDIA_TYPE_VIDEO ? "video" : "audio";
    const AVInputFormat *iformat;
    AVDeviceInfoList *devlist = NULL;
    char *end = NULL;
    long val;
    int idx = -1, i, n = 0, ret = -1;

    if (!spec || !spec[0]) return -1;
    if (av_strcasecmp(spec, "auto") == 0) {
        idx = 0;
    } else {
        val = strtol(spec, &end, 10);
        if (end && end != spec && *end == '\0' && val >= 0 && val <= 1000) idx = (int)val;
    }
    if (idx < 0) {
        av_strlcpy(out, spec, outlen);
        return 0;
    }

    iformat = av_find_input_format("dshow");
    if (!iformat || avdevice_list_input_sources(iformat, NULL, NULL, &devlist) < 0 || !devlist) {
        av_log(NULL, AV_LOG_ERROR, "failed to list dshow devices !\n");
        return -1;
    }
    // 先按已知媒体类型匹配；再兜底匹配媒体类型未知的设备（例如无权打开时 BindToObject 失败导致 media_types 为空）
    for (i = 0; i < 2 && ret < 0; i++) {
        int j;
        for (j = 0; j < devlist->nb_devices; j++) {
            AVDeviceInfo *dev = devlist->devices[j];
            int known;
            if (!dev) continue;
            known = dev->nb_media_types > 0 && dev->media_types != NULL;
            if (i == 0 && (!known || !dshow_dev_supports(dev, type))) continue;
            if (i == 1 && known) continue;
            if (!dev->device_name && !dev->device_description) continue;
            if (n++ == idx) {
                const char *name = (dev->device_name && dev->device_name[0]) ? dev->device_name : dev->device_description;
                av_strlcpy(out, name, outlen);
                av_log(NULL, AV_LOG_INFO, "dshow %s #%d: %s\n", type_name, idx,
                       (dev->device_description && dev->device_description[0]) ? dev->device_description : name);
                ret = 0;
                break;
            }
        }
    }
    if (ret < 0) {
        av_log(NULL, AV_LOG_ERROR, "dshow %s device #%d not found, available %s devices:\n", type_name, idx, type_name);
        n = 0;
        for (i = 0; i < devlist->nb_devices; i++) {
            AVDeviceInfo *dev = devlist->devices[i];
            int known;
            if (!dev) continue;
            known = dev->nb_media_types > 0 && dev->media_types != NULL;
            if (known && !dshow_dev_supports(dev, type)) continue;
            av_log(NULL, AV_LOG_ERROR, "  %s #%d: \"%s\"%s\n", type_name, n++,
                   dev->device_description ? dev->device_description : "",
                   known ? "" : " (media type unknown)");
        }
        if (n == 0) av_log(NULL, AV_LOG_ERROR, "  (none)\n");
    }
    avdevice_free_list_devices(&devlist);
    return ret;
}

// 把 dshow:// 后面的人性化写法解析成 ffmpeg dshow 设备串 video=<name>[:audio=<name>]：
//   "" / auto / 0 / <设备名>        -> video=<auto 或序号对应设备名 或原设备名>
//   video=auto / video=0 / audio=0  -> 分别解析
//   video=auto:audio=0 等组合
static int dshow_resolve_url(const char *spec, char *out, int outlen)
{
    char buf[PATH_MAX];
    char resolved[PATH_MAX];
    int has_key = spec ? (strchr(spec, '=') != NULL) : 0;

    out[0] = '\0';
    if (!spec || !spec[0] || !has_key) {
        if (dshow_resolve_spec(AVMEDIA_TYPE_VIDEO, (!spec || !spec[0]) ? "auto" : spec, resolved, sizeof(resolved)) < 0) return -1;
        av_strlcpy(out, "video=", outlen);
        av_strlcat(out, resolved, outlen);
        return 0;
    }
    if (strlen(spec) >= sizeof(buf)) return -1;
    strcpy(buf, spec);
    char *p = buf;
    while (p && *p) {
        char *sep = strchr(p, ':');
        char *eq;
        if (sep) { *sep = '\0'; } else { sep = NULL; }
        eq = strchr(p, '=');
        if (!eq) goto malformed;
        *eq = '\0';
        if (strcmp(p, "video") == 0 || strcmp(p, "audio") == 0) {
            enum AVMediaType type = strcmp(p, "video") == 0 ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
            if (dshow_resolve_spec(type, eq + 1, resolved, sizeof(resolved)) < 0) return -1;
            if (out[0]) av_strlcat(out, ":", outlen);
            av_strlcatf(out, outlen, "%s=%s", p, resolved);
        } else {
            goto malformed;
        }
        p = sep ? sep + 1 : NULL;
    }
    return 0;
malformed:
    av_log(NULL, AV_LOG_ERROR, "malformed dshow url: dshow://%s (examples: dshow://auto, dshow://0, dshow://video=0:audio=0)\n", spec);
    return -1;
}

static void keyframe_index_add(PLAYER *player, int64_t dts, int64_t pts, AVRational timebase)
{
    if (dts == AV_NOPTS_VALUE) return;
    if (pts == AV_NOPTS_VALUE) pts = dts;
    int64_t ms = av_rescale_q(pts, timebase, (AVRational){1, 1000});
    if (!player->keyframes) {
        player->keyframes = (VIDEO_KEYFRAME*)malloc(KEYFRAME_MAX * sizeof(VIDEO_KEYFRAME));
        if (!player->keyframes) return;
    }
    // 按 dts 升序存放并去重（seek 后会重读旧关键帧；时间戳回绕的直播流也会插入到正确位置）
    int i, cnt = player->keyframe_cnt, ins = cnt;
    for (i = 0; i < cnt; i++) {
        if (player->keyframes[i].dts == dts) return;
        if (player->keyframes[i].dts > dts) { ins = i; break; }
    }
    if (cnt >= KEYFRAME_MAX) {
        if (ins <= 0) return;
        memmove(&player->keyframes[0], &player->keyframes[1], (cnt - 1) * sizeof(VIDEO_KEYFRAME));
        cnt--; ins--;
    }
    if (ins < cnt) memmove(&player->keyframes[ins + 1], &player->keyframes[ins], (cnt - ins) * sizeof(VIDEO_KEYFRAME));
    player->keyframes[ins].dts = dts;
    player->keyframes[ins].ms  = ms;
    player->keyframe_cnt = cnt + 1;
}

// 返回目标时间之前（含）最近的关键帧下标；目标早于所有记录时返回最早的关键帧；无记录返回 -1
static int keyframe_index_find(PLAYER *player, int64_t target_ms)
{
    int i, idx = -1;
    for (i = 0; i < player->keyframe_cnt; i++) {
        if (player->keyframes[i].ms <= target_ms &&
            (idx < 0 || player->keyframes[i].ms > player->keyframes[idx].ms)) idx = i;
    }
    if (idx < 0 && player->keyframe_cnt > 0) idx = 0;
    return idx;
}

static int player_prepare_or_free(PLAYER *player, int prepare)
{
    AVIOContext  *avioctx   = player->avformat_context ? player->avformat_context->pb : NULL;
    int           custom_io = player->avformat_context ? (player->avformat_context->flags & AVFMT_FLAG_CUSTOM_IO) : 0;
    AVDictionary *opts      = NULL;
    int           use_avio  = player->use_avio;
    int           use_avudp = 0;
    int           use_ffrdp = 0;
    int           ret       = -1;
    const char   *url       = player->url;
    const AVInputFormat *iformat = NULL;
    char vsize[64], frate[64], dshow_url[PATH_MAX];

    if (player->acodec_context  ) avcodec_free_context(&player->acodec_context  );
    if (player->vcodec_context  ) avcodec_free_context(&player->vcodec_context  );
    if (player->avformat_context) avformat_close_input(&player->avformat_context);
    // avformat_close_input 会释放非自定义的 pb；只有我们自己用 avio_alloc_context 建的才需要手动释放
    if (custom_io && avioctx    ) av_freep            (&avioctx->buffer         );
    if (custom_io && avioctx    ) avio_context_free   (&avioctx                 );
    if (player->hwdec_devctx    ) av_buffer_unref     (&player->hwdec_devctx    );
    if (player->avudpsrc        ) avudpsrc_close  ((AVUDPSRC**)&player->avudpsrc);
    if (player->ffrdpsrc        ) ffrdpsrc_close  ((FFRDPSRC**)&player->ffrdpsrc);
    player->hwdec_zerocopy = player->keyframe_cnt = 0;
    player->hwdec_active = 0;
    vfilter_free(player);
    if (!prepare) return 0;

    // dshow:// / gdigrab:// 输入设备（仅 Windows 提供；Linux 上 av_find_input_format 返回 NULL）
    if (strncmp(url, "dshow://", 8) == 0) {
        iformat = av_find_input_format("dshow");
        url += 8;
        if (iformat) {
            if (dshow_resolve_url(url, dshow_url, sizeof(dshow_url)) < 0) goto done;
            url = dshow_url;
            av_log(NULL, AV_LOG_DEBUG, "dshow input url: %s\n", url);
        }
    } else if (strncmp(url, "gdigrab://", 10) == 0) {
        iformat = av_find_input_format("gdigrab");
        url += 10;
    }
    if (!iformat && (strncmp(player->url, "dshow://", 8) == 0 || strncmp(player->url, "gdigrab://", 10) == 0)) {
        av_log(NULL, AV_LOG_ERROR, "failed to find avdevice input format for url: %s !\n", player->url);
        goto done;
    }

    // open input file
    if (  strstr(player->url, "rtsp://"   ) == player->url
       || strstr(player->url, "rtmp://"   ) == player->url
       || strstr(player->url, "dshow://"  ) == player->url
       || strstr(player->url, "gdigrab://") == player->url) {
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

    // avudp：先建收流源（内部已经在 mux FLV 了），再让 avformat 从它的 avio 里读。
    // p2p 走同一条路径（avudpsrc 内部把整条 URL 交给 avudp，并负责 set dtoken + i_state 1 起链）。
    if (strncmp(player->url, "avudp://", 8) == 0
        || strncmp(player->url, "avudponffp2p://", 15) == 0) {
        use_avudp = use_avio > AVUDP_MIN_BUFF_SIZE ? use_avio : AVUDP_MIN_BUFF_SIZE;
        use_avio  = AVUDP_MIN_AVIO_SIZE;
        player->avudpsrc = avudpsrc_open(player->url, use_avudp, player->p2p_dtoken);
        if (!player->avudpsrc) { av_log(NULL, AV_LOG_ERROR, "failed to open avudp url: %s !\n", player->url); goto done; }
    }
    // ffrdp on ffp2p：同样是"先建收流源（内部 mux FLV），再让 avformat 从它的 avio 读"，
    // 区别只在传输层是 ffrdp 的可靠有序流（TLV 分帧在 ffrdpsrc.c 里）。
    // 直连只认 ffrdp://（ffrdpsrc 进库前翻成 ffrdpc://），p2p 用 ffrdponffp2p://。
    // 注意长度：strlen("ffrdponffp2p://") = 15，
    // 写 16 会把 scheme 后的第一个字符（如 uuid 的 '9'）跟字面量的 '\0' 比 ⇒ p2p URL 永远不命中。
    if (strncmp(player->url, "ffrdponffp2p://", 15) == 0
        || strncmp(player->url, "ffrdp://", 8) == 0) {
        int bufsize = use_avio > FFRDP_MIN_BUFF_SIZE ? use_avio : FFRDP_MIN_BUFF_SIZE;
        use_ffrdp = 1;
        use_avio  = FFRDP_MIN_AVIO_SIZE;
        player->ffrdpsrc = ffrdpsrc_open(player->url, bufsize, player->p2p_dtoken);
        if (!player->ffrdpsrc) { av_log(NULL, AV_LOG_ERROR, "failed to open ffrdp url: %s !\n", player->url); goto done; }
    }

    while (1) {
        // allocate avformat_context
        if (!(player->avformat_context = avformat_alloc_context())) goto done;

        // setup interrupt_callback
        player->avformat_context->interrupt_callback.callback = interrupt_callback;
        player->avformat_context->interrupt_callback.opaque   = player;
        player->avformat_context->video_codec_id = player->video_codecid;

        // set init_timetick & init_timeout
        player->read_timelast = av_gettime_relative();
        player->read_timeout  = player->init_timeout ? player->init_timeout * 1000 : -1;

        if (use_avio) {
            void *read_cb = use_ffrdp ? (void*)ffrdpsrc_avio_read_cb
                          : use_avudp ? (void*)avudpsrc_avio_read_cb : avio_read_callback;
            void *seek_cb = (use_avudp || use_ffrdp) ? NULL : avio_seek_callback;
            uint8_t *buf = av_malloc(use_avio);
            if (!buf) { av_log(NULL, AV_LOG_ERROR, "failed to alloc avio buffer !\n"); goto done; }
            player->avformat_context->pb = avio_alloc_context(buf, use_avio, 0, NULL, read_cb, NULL, seek_cb);
            if (!player->avformat_context->pb) { av_free(buf); av_log(NULL, AV_LOG_ERROR, "failed to alloc avio context !\n"); goto done; }
            player->avformat_context->pb->opaque = player->ffrdpsrc ? player->ffrdpsrc
                                                 : player->avudpsrc ? player->avudpsrc : player;
        }
        if (avformat_open_input(&player->avformat_context, url, iformat, &opts) != 0) { // if failed, no need call avformat_free_context
            av_usleep(100 * 1000);
            if (player->auto_reconnect > 0 && !(player->status & PS_CLOSE)) {
                av_log(NULL, AV_LOG_INFO, "retry to open url: %s ...\n", player->url);
            } else {
                av_log(NULL, AV_LOG_ERROR, "failed to open url: %s !\n", player->url); goto done;
            }
        } else { av_log(NULL, AV_LOG_INFO, "successed to open url: %s !\n", player->url); break; }
    }

    // find stream info
    // 这一步会卡死的情况：发端 SDP 声明了音频、却一包音频都不发（例如摄像机没接 mic），
    // 收端的 FLV 里就只有一条 AAC 序列头、没有任何音频包，而活流永远不会 EOF
    // ⇒ find_stream_info 一直等音频包不返回，表现为"首帧日志打完就不出图"。
    // 上限直接用 i_init_timeout（live 流防卡死的那个参数，默认 0 = 不设上限）；
    // avudp 上被它打断时不算失败：视频参数在 FLV 头/AVC 序列头里已经齐了，继续即可。
    if (avformat_find_stream_info(player->avformat_context, NULL) < 0) {
        int nb = (int)player->avformat_context->nb_streams;
        // 超时给得太短会连流都没解析出来（nb=0）：那种情况没法继续，照旧判失败
        if ((!(use_avudp || use_ffrdp)) || nb == 0) {
            av_log(NULL, AV_LOG_ERROR, "failed to find stream info !%s\n",
                   (use_avudp || use_ffrdp) ? "（i_init_timeout 太短？）" : "");
            goto done;
        }
    }
    // 被打断后必须重置：否则紧接着的 av_read_frame 一进去就判超时
    player->read_timelast = av_gettime_relative();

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
    datarate_reset(player->datarate);
    ret = 0; // prepare ok

done:;
    // if player prepare failed
    if (ret != 0) player_prepare_or_free(player, 0);
    // send player init message
    player_send_message(player, ret == 0 ? PLAYER_OPEN_SUCCESS : PLAYER_OPEN_FAILED, NULL, 0);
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
        int kfi = keyframe_index_find(player, player->seek_dest);
        if (kfi >= 0) {
            av_seek_frame(player->avformat_context, player->vstream_index, player->keyframes[kfi].dts, AVSEEK_FLAG_BACKWARD);
        } else {
            av_seek_frame(player->avformat_context, -1, player->seek_pos, AVSEEK_FLAG_BACKWARD);
        }
        if (player->astream_index != -1) avcodec_flush_buffers(player->acodec_context);
        if (player->vstream_index != -1) avcodec_flush_buffers(player->vcodec_context);
    }

    pktqueue_reset(player->pktqueue);                   // reset pktqueue
    vfilter_free(player);                               // reset deinterlace filter
    datarate_reset(player->datarate);                   // reset datarate
    render_set(player->ffrender, "i_reset", (void*)-1); // reset render

    // make audio & video decoding thread resume
    if (ret == 0) {
        int seek_flags = 0;
        if (player->status & PS_F_SEEK) {
            if (player->astream_index != -1) seek_flags |= PS_A_SEEK;
            if (player->vstream_index != -1) seek_flags |= PS_V_SEEK;
        }
        player_update_status(player, PS_F_SEEK|PS_RECONNECT|PAUSE_REQ|PAUSE_ACK, seek_flags);
    }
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
                // 暂停（含单步后退的 seek）期间不渲染音频，避免 seek 完成时冒出一小段杂音
                if (!(player->status & (PS_A_SEEK|PS_R_PAUSE))) render_audio(player->ffrender, &frame, npkt);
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
    AVFrame   filt    = {};
    int       npkt, idx = 0;
    int64_t   prev_pts  = -1;
    while (!(player->status & PS_CLOSE)) {
        // handle video decode pause
        if (player->status & PS_V_PAUSE) {
            player_update_status(player, 0, (PS_V_PAUSE << 16));
            av_usleep(20 * 1000); continue;
        }

        // dequeue video packet
        if (!(packet = pktqueue_video_dequeue(player->pktqueue, &npkt))) { check_play_completed(player, 1); render_video(player->ffrender, &frame[idx], npkt, 0); continue; }

        // decode video packet
        // 注：标签后必须跟语句，而这里紧跟声明（硬件解码失败 goto 回来要重新初始化）⇒ 用空语句占位
decode: ;
        int ret = avcodec_send_packet(player->vcodec_context, packet);
        if (ret == -1 && player->vcodec_context->hw_device_ctx) { // if hardware decode failed fallback to software decode
            player->vcodec_context->get_format    = player->hwdec_get_format_sw;
            av_buffer_unref(&player->vcodec_context->hw_device_ctx);
            player->vcodec_context->hw_device_ctx = NULL;
            player->hwdec_zerocopy = 0;
            player->hwdec_active   = 0;
            goto decode;
        }
        while (ret >= 0 && !(player->status & (PS_V_PAUSE|PS_CLOSE))) {
            if ((ret = avcodec_receive_frame(player->vcodec_context, &frame[idx])) == 0) {
                frame[idx].pts = av_rescale_q(frame[idx].best_effort_timestamp, player->vstream_timebase, TIMEBASE_MS);
                // 记录相邻两帧的真实 pts 间隔：seek/单步跳过不渲染的帧时也要更新，供单步后退定位真正的上一帧
                if (prev_pts >= 0 && frame[idx].pts > prev_pts) {
                    render_set(player->ffrender, "i_frame_delta", (void*)(intptr_t)(frame[idx].pts - prev_pts));
                }
                prev_pts = frame[idx].pts;
                if ((player->status & PS_V_SEEK) && player->seek_dest - frame[idx].pts <= player->seek_diff) player_update_status(player, PS_V_SEEK, 0);
                // video size changed
                if (frame[idx].width > 0 && (player->video_vwidth != frame[idx].width || player->video_vheight != frame[idx].height)) {
                    player->video_vwidth  = player->video_owidth  = frame[idx].width;
                    player->video_vheight = player->video_oheight = frame[idx].height;
                    player_send_message(player, PLAYER_VIDEO_RESIZED, NULL, 0);
                }
                AVFrame *out = &frame[idx];
                if (frame[idx].format == player->hwdec_fmt) {
                    // 硬解零拷贝：解码表面直接交给应用/渲染端呈现（去交错/待抓拍/seek 期间不走零拷贝，
                    // 传回内存走软件 sws 路径；提交失败也在这里逐帧回退）
                    int zc_try = player->hwdec_zerocopy && !player->video_deinterlace
                              && !(player->status & PS_V_SEEK)
                              && !render_get(player->ffrender, "i_snapshot_pending", NULL);
                    if (zc_try && render_video(player->ffrender, &frame[idx], npkt, 1)) {
                        video_wait_pause(player);
                        av_frame_unref(&frame[idx]); // 解码表面已在 POST_SURFACE 中拷入渲染端，及时归还表面池
                        out = NULL; // already rendered via external surface
                    } else {
                        av_frame_unref(&frame[(idx + 1) % 2]); // transfer 要求目标帧为空（avcodec_receive_frame 会自动 unref）
                        if (av_hwframe_transfer_data(&(frame[(idx + 1) % 2]), &frame[idx], 0) >= 0) {
                            frame[(idx + 1) % 2].pts = frame[idx].pts;
                            av_frame_unref(&frame[idx]);
                            idx = (idx + 1) % 2;
                            out = &frame[idx];
                        } else {
                            av_frame_unref(&frame[idx]);
                            out = NULL; // download failed, drop frame
                        }
                    }
                }
                if (out && player->video_deinterlace && !(player->status & PS_V_SEEK)) {
                    AVFrame *fin = out;
                    if (!vfilter_pixfmt_supported(fin->format)) {
                        AVFrame *cvt = vfilter_convert(player, fin);
                        if (cvt) fin = cvt;
                    }
                    out = fin;
                    if (vfilter_pixfmt_supported(fin->format)) {
                        if (!player->vfilter_graph || player->vfilter_w != fin->width || player->vfilter_h != fin->height || player->vfilter_fmt != fin->format) {
                            vfilter_graph_init(player, fin);
                        }
                        if (player->vfilter_graph) {
                            AVFrame *inref = av_frame_clone(fin);
                            if (inref && av_buffersrc_add_frame(player->vfilter_src_ctx, inref) >= 0) {
                                while (av_buffersink_get_frame(player->vfilter_sink_ctx, &filt) >= 0) {
                                    if (filt.pts != AV_NOPTS_VALUE) {
                                        filt.pts = av_rescale_q(filt.pts, av_buffersink_get_time_base(player->vfilter_sink_ctx), TIMEBASE_MS);
                                    }
                                    video_render_frame(player, &filt, npkt);
                                    av_frame_unref(&filt);
                                }
                            }
                            if (inref) av_frame_free(&inref);
                            out = NULL; // 输出已由滤镜给出
                        }
                    }
                    // 滤镜不可用/建图失败时 out 保持 fin，走下面统一渲染
                }
                if (out) video_render_frame(player, out, npkt);
            }
            idx = (idx + 1) % 2;
        }

        // release packet
        pktqueue_release_packet(player->pktqueue, packet);
    }
    av_frame_unref(&(frame[0]));
    av_frame_unref(&(frame[1]));
    av_frame_unref(&filt);
    return NULL;
}

static void* av_demux_thread_proc(void *param)
{
    PLAYER   *player = (PLAYER*)param;
    AVPacket *packet = NULL;
    pktqueue_reset(player->pktqueue);

    if (!player->adecode_thread) pthread_create(&player->adecode_thread, NULL, audio_decode_thread_proc, player);
    if (!player->vdecode_thread) pthread_create(&player->vdecode_thread, NULL, video_decode_thread_proc, player);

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
            if (packet->stream_index == player->vstream_index && (packet->flags & AV_PKT_FLAG_KEY)) {
                keyframe_index_add(player,
                    packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts,
                    packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts,
                    player->vstream_timebase);
            }
            if      (packet->stream_index == player->astream_index) {
                datarate_audio_packet(player->datarate, packet);
                pktqueue_audio_enqueue (player->pktqueue, packet);  // audio
            }
            else if (packet->stream_index == player->vstream_index) {
                datarate_video_packet(player->datarate, packet);
                pktqueue_video_enqueue (player->pktqueue, packet);  // video
            }
            else pktqueue_release_packet(player->pktqueue, packet); // other
        }
    }

    if (player->adecode_thread) { pthread_join(player->adecode_thread, NULL); player->adecode_thread = (pthread_t)NULL; } // wait audio decoding thread exit
    if (player->vdecode_thread) { pthread_join(player->vdecode_thread, NULL); player->vdecode_thread = (pthread_t)NULL; } // wait video decoding thread exit
    player_prepare_or_free(player, 0);

    recorder_free(player->recorder); player->recorder = NULL;
    return NULL;
}

static void player_state(void *ctx, int state)
{
    if (!ctx) return;
    PLAYER *player = ctx;
    pthread_mutex_lock(&player->player_lock);
    switch (state) {
    case 0: case 4:
        avudpsrc_abort(player->avudpsrc);
        ffrdpsrc_abort(player->ffrdpsrc);
        player_update_status(player, 0xFFFFFFFF, PS_CLOSE);
        pktqueue_abort(player->pktqueue); // 唤醒阻塞在入队等待的 demux 线程
        if (player->avdemux_thread) { pthread_join(player->avdemux_thread, NULL); player->avdemux_thread = (pthread_t)NULL; } // wait avdemux thread exit
        player_update_status(player, 0xFFFFFFFF, 0);
        if (state == 0) break;
    case 1:
        if (player->live) player_update_status(player, PS_R_PAUSE|PS_A_PAUSE|PS_V_PAUSE, 0);
        if (!player->avdemux_thread) pthread_create(&player->avdemux_thread, NULL, av_demux_thread_proc, player);
        render_set(player->ffrender, "i_reset", (void*)-1);
        player_update_status(player, ~PS_CLOSE, 0);
        break;
    case 2:
        if (player->live) break; // 直播流不支持暂停
        player_update_status(player, 0, PS_R_PAUSE);
        break;
    }
    pthread_mutex_unlock(&player->player_lock);
}

void* player_init(void *params, PFN_PLAYER_CB callback, void *cbctx)
{
    if (!params) return NULL;
    char strval[256] = "";
    PLAYER *player   = (PLAYER*)calloc(1, sizeof(PLAYER));
    if (!player) return NULL;

    player->callback = callback ? callback : player_callback;
    player->cbctx    = cbctx;
    player->hwdec_fmt= AV_PIX_FMT_NONE;

    player->video_vwidth     = atoi(parse_params(params, "i_video_vwidth"     , strval, sizeof(strval)) ? strval : "0");
    player->video_vheight    = atoi(parse_params(params, "i_video_vheight"    , strval, sizeof(strval)) ? strval : "0");
    player->video_frame_rate = atoi(parse_params(params, "i_video_frame_rate" , strval, sizeof(strval)) ? strval : "0");
    player->video_stream_cur = atoi(parse_params(params, "i_video_stream_cur" , strval, sizeof(strval)) ? strval : "0");
    player->video_codecid    = atoi(parse_params(params, "i_video_codecid"    , strval, sizeof(strval)) ? strval : "0");
    player->audio_stream_cur = atoi(parse_params(params, "i_audio_stream_cur" , strval, sizeof(strval)) ? strval : "0");
    player->init_timeout     = atoi(parse_params(params, "i_init_timeout"     , strval, sizeof(strval)) ? strval : "0");
    player->open_autoplay    = atoi(parse_params(params, "i_open_autoplay"    , strval, sizeof(strval)) ? strval : "0");
    player->auto_reconnect   = atoi(parse_params(params, "i_auto_reconnect"   , strval, sizeof(strval)) ? strval : "0");
    player->rtsp_transport   = atoi(parse_params(params, "i_rtsp_transport"   , strval, sizeof(strval)) ? strval : "0");
    player->use_avio         = atoi(parse_params(params, "i_use_avio"         , strval, sizeof(strval)) ? strval : "0");
    player->video_deinterlace= atoi(parse_params(params, "i_video_deinterlace", strval, sizeof(strval)) ? strval : "0");
    player->remote_mouse_speed = PLAYER_REMOTE_MOUSE_SPEED_DEFAULT;
    {
        char *ms = parse_params(params, PLAYER_KEY_REMOTE_MOUSE_SPEED, strval, sizeof(strval));
        if (ms) {
            int v = atoi(ms);
            if (v >= PLAYER_REMOTE_MOUSE_SPEED_MIN && v <= PLAYER_REMOTE_MOUSE_SPEED_MAX)
                player->remote_mouse_speed = v;
        }
    }
    parse_params(params, "s_hwdec_name", player->hwdec_str, sizeof(player->hwdec_str));
#ifdef WIN32
    // Windows 默认尝试 DXVA2 硬解；不支持时 init_stream 自动回退软件解码。
    // 显式传 s_hwdec_name:none 可关闭；其它平台仍需显式指定才启用。
    if (player->hwdec_str[0] == '\0') {
        strncpy(player->hwdec_str, "dxva2", sizeof(player->hwdec_str) - 1);
    }
#endif
    if (strcmp(player->hwdec_str, "none") == 0 || strcmp(player->hwdec_str, "off") == 0 ||
        strcmp(player->hwdec_str, "no"  ) == 0 || strcmp(player->hwdec_str, "0"  ) == 0) {
        player->hwdec_str[0] = '\0';
    }
    parse_params(params, "s_url"       , player->url      , sizeof(player->url      ));
    // p2p 设备凭证：--init_params=ffp2p_dtoken:xxx（也接受 avudp 那边的 s_dtoken:）
    if (!parse_params(params, "ffp2p_dtoken", player->p2p_dtoken, sizeof(player->p2p_dtoken))) {
        parse_params(params, "s_dtoken", player->p2p_dtoken, sizeof(player->p2p_dtoken));
    }

    // init network & device
    avformat_network_init();
    avdevice_register_all();

    // for hwdec
    if (strlen(player->hwdec_str) > 0) {
        player->hwdec_type = av_hwdevice_find_type_by_name(player->hwdec_str);
        player->hwdec_fmt  = find_fmt_by_hw_type(player->hwdec_type);
    }

    // setup log
    av_log_set_level   (AV_LOG_WARNING);
    av_log_set_callback(avlog_callback);

    player->status   = PS_A_PAUSE|PS_V_PAUSE|PS_R_PAUSE; // make sure player paused
    int render_queue = atoi(parse_params(params, "i_render_queue", strval, sizeof(strval)) ? strval : "0");
    player->ffrender = render_init(NULL, player->callback, player->cbctx, render_queue);
    {
        char *avsync = parse_params(params, PLAYER_KEY_AVSYNC_MODE, strval, sizeof(strval));
        if (avsync) {
            player->avsync_user = 1;
            render_set(player->ffrender, PLAYER_KEY_AVSYNC_MODE, (void*)(intptr_t)atoi(avsync));
        } else {
            render_set(player->ffrender, PLAYER_KEY_AVSYNC_MODE, (void*)(intptr_t)0);
        }
    }
    render_set(player->ffrender, PLAYER_KEY_AUDIO_NPKT , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_AUDIO_NPKT , strval, sizeof(strval)) ? strval : "0"));
    render_set(player->ffrender, PLAYER_KEY_VIDEO_NPKT , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_VIDEO_NPKT , strval, sizeof(strval)) ? strval : "0"));
    render_set(player->ffrender, PLAYER_KEY_SPEED_TYPE , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_SPEED_TYPE , strval, sizeof(strval)) ? strval : "0"));
    render_set(player->ffrender, PLAYER_KEY_VOLUME     , (void*)(intptr_t)atoi(parse_params(params, PLAYER_KEY_VOLUME     , strval, sizeof(strval)) ? strval : "0"));
    player->datarate = datarate_create();
    player->pktqueue = pktqueue_create(0);
    player_update_live(player);

    pthread_mutex_init(&player->player_lock, NULL); // init player lock
    pthread_mutex_init(&player->status_lock, NULL); // init status lock
    if (player->url[0] && player->open_autoplay) player_set(player, PLAYER_KEY_STATE, (void*)1);
    return player;
}

void player_exit(void *ctx)
{
    if (!ctx) return;
    PLAYER *player = ctx;
    player_state(player, 0);
    pthread_mutex_destroy(&player->player_lock);
    pthread_mutex_destroy(&player->status_lock);
    pktqueue_destroy(player->pktqueue);
    vfilter_free(player);
    datarate_destroy(player->datarate);
    render_exit(player->ffrender);
    free(player->keyframes);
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

static void player_step_backward(PLAYER *player)
{
    if (!player || !player->ffrender) return;
    if (player->status & (PS_F_SEEK|PS_A_SEEK|PS_V_SEEK)) { av_log(NULL, AV_LOG_WARNING, "step busy !\n"); return; }
    // 必须用最后一帧视频的 pts，不能用 MEDIA_POSITION：后者取 max(apts, vpts)，
    // 有音频时 apts 可能领先 vpts（解码/缓冲超前），会导致回退目标跑到当前帧之后
    int64_t vpts     = (int64_t)render_get(player->ffrender, "i_video_pts", NULL);
    int64_t frame_ms = (int64_t)render_get(player->ffrender, "i_frame_ms", NULL);
    if (frame_ms <= 0) frame_ms = 40;
    if (vpts <= 0) return;
    // frame_ms 优先取上一帧到当前帧的真实 pts 间隔（VFR 也准），退回平均帧间隔
    player->seek_dest = vpts - frame_ms;
    player->seek_pos  = (vpts - frame_ms) * AV_TIME_BASE / 1000;
    if (player->seek_pos < 0) player->seek_pos = 0;
    player->seek_diff = 0;
    player->a_completed_cnt = 0;
    player->v_completed_cnt = 0;
    player_update_status(player, PS_COMPLETED, PS_R_PAUSE|PS_F_SEEK);
}

long player_set(void *ctx, char *key, void *val)
{
    if (!ctx || !key) return -1;
    PLAYER *player = ctx;
    if (key == PLAYER_KEY_MEDIA_POSITION) {
        player_seek(player, (intptr_t)val);
    } else if (strcmp(key, PLAYER_KEY_URL) == 0 && val) {
        strncpy(player->url, val, sizeof(player->url) - 1);
        player_update_live(player);
        if (player->url[0] && player->open_autoplay) player_set(player, PLAYER_KEY_STATE, (void*)4);
    } else if (strcmp(key, PLAYER_KEY_STATE) == 0) {
        player_state(player, (intptr_t)val);
    } else if (strcmp(key, PLAYER_KEY_STEP) == 0) {
        int dir = (int)(intptr_t)val;
        if (player->live) return 0; // 直播流不支持单步
        if (dir > 0) player_update_status(player, 0, PS_R_PAUSE | PS_R_STEP);
        else if (dir < 0) player_step_backward(player);
    } else if (strcmp(key, PLAYER_KEY_AVSYNC_MODE) == 0) {
        player->avsync_user = 1;
        return render_set(player->ffrender, key, val);
    } else if (strcmp(key, PLAYER_KEY_REMOTE_MOUSE_SPEED) == 0) {
        int v = (int)(intptr_t)val;
        if (v < PLAYER_REMOTE_MOUSE_SPEED_MIN || v > PLAYER_REMOTE_MOUSE_SPEED_MAX) return -1;
        pthread_mutex_lock(&player->player_lock);
        player->remote_mouse_speed = v;
        player->remote_mouse_rem_x = 0;
        player->remote_mouse_rem_y = 0;
        pthread_mutex_unlock(&player->player_lock);
    } else if (strcmp(key, PLAYER_KEY_REMOTE_CTRL) == 0) {
        PLAYER_REMOTE_CTRL *ctrl = (PLAYER_REMOTE_CTRL*)val;
        long ret = -1;
        uint8_t buf[64];
        const void *data;
        int len;
        if (!ctrl || !ctrl->data || ctrl->len < 1 || ctrl->len > 64) return -1;
        data = ctrl->data;
        len  = ctrl->len;
        pthread_mutex_lock(&player->player_lock);
        if (((const uint8_t*)data)[0] == 2 && len >= 3) {
            /* 鼠标移动包 [2, int8 dx, int8 dy, ...] 按 speed 百分比缩放，余数累积 */
            memcpy(buf, data, (size_t)len);
            int dx = (int)(int8_t)buf[1];
            int dy = (int)(int8_t)buf[2];
            int sx = dx * player->remote_mouse_speed + player->remote_mouse_rem_x;
            int sy = dy * player->remote_mouse_speed + player->remote_mouse_rem_y;
            int ox = sx / 100;
            int oy = sy / 100;
            player->remote_mouse_rem_x = sx - ox * 100;
            player->remote_mouse_rem_y = sy - oy * 100;
            if (ox > 127) ox = 127; else if (ox < -127) ox = -127;
            if (oy > 127) oy = 127; else if (oy < -127) oy = -127;
            buf[1] = (uint8_t)(int8_t)ox;
            buf[2] = (uint8_t)(int8_t)oy;
            data = buf;
        }
        if (player->ffrdpsrc)
            ret = ffrdpsrc_send_ctrl((FFRDPSRC*)player->ffrdpsrc, data, len);
        else if (player->avudpsrc)
            ret = avudpsrc_send_ctrl((AVUDPSRC*)player->avudpsrc, data, len);
        pthread_mutex_unlock(&player->player_lock);
        return ret;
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
    int64_t  position;
    switch ((intptr_t)key) {
    case (intptr_t)PLAYER_KEY_MEDIA_DURATION:
        return (player->avformat_context ? (player->avformat_context->duration * 1000 / AV_TIME_BASE) : 1);
    case (intptr_t)PLAYER_KEY_MEDIA_POSITION:
        // seek 进行中（含拖动进度条、单步后退）：直接返回目标位置，
        // 否则旧帧的 apts/vpts 会在新位置渲染出来之前把进度条拉回旧位置（回跳）。
        if (player->status & (PS_F_SEEK|PS_A_SEEK|PS_V_SEEK)) {
            position = player->seek_dest;
            return (position > player->start_time ? position - player->start_time : position);
        }
        // 暂停/单步时用当前视频帧 pts：render 的 MEDIA_POSITION 取 max(apts,vpts)，
        // 而暂停期间音频不再渲染、apts 停在暂停前领先的位置，单步前后退时进度会纹丝不动
        position = (player->status & PS_R_PAUSE) ? (int64_t)(intptr_t)render_get(player->ffrender, "i_video_pts", NULL) : 0;
        if (position <= 0) position = (int64_t)(intptr_t)render_get(player->ffrender, key, NULL);
        return (position > player->start_time ? position - player->start_time : position);
    case (intptr_t)PLAYER_KEY_VIDEO_WIDTH:
        return (player->vcodec_context ? player->video_owidth  : 0);
    case (intptr_t)PLAYER_KEY_VIDEO_HEIGHT:
        return (player->vcodec_context ? player->video_oheight : 0);
    }
    if (strcmp(key, PLAYER_KEY_VERSION) == 0) return (long)FANPLAYER_VERSION;
    if (strcmp(key, PLAYER_KEY_VIDEO_CODEC) == 0) {
        enum AVCodecID codec = player->vcodec_context ? player->vcodec_context->codec_id : (enum AVCodecID)player->video_codecid;
        return (long)avcodec_get_name(codec);
    }
    if (strcmp(key, PLAYER_KEY_VIDEO_FPS) == 0) return player->video_frame_rate;
    if (strcmp(key, PLAYER_KEY_HWDEC) == 0) {
        int hw = player->vcodec_context && player->vcodec_context->hw_device_ctx
              && player->hwdec_str[0] && player->hwdec_active;
        return hw ? (long)player->hwdec_str : 0;
    }
    if (strcmp(key, PLAYER_KEY_URL    ) == 0) return (long)player->url;
    if (strcmp(key, PLAYER_KEY_LIVE   ) == 0) return player->live ? 1 : 0;
    if (strcmp(key, PLAYER_KEY_REMOTE_MOUSE_SPEED) == 0) return player->remote_mouse_speed;
    if (strcmp(key, PLAYER_KEY_STATE  ) == 0) {
        if (player->status & PS_R_PAUSE) return 2;
        if (!player->avdemux_thread && !player->adecode_thread && !player->vdecode_thread) return 0;
        return 1;
    }
    if (strcmp(key, PLAYER_KEY_RECFILE  ) == 0) return (long)player->rec;
    if (strcmp(key, PLAYER_KEY_RECORDING) == 0) return (intptr_t)((player->status & PS_RECORD) ? player->rec : NULL);
    if (strcmp(key, PLAYER_KEY_DATARATE ) == 0) {
        int arate = 0, vrate = 0, drate = 0;
        datarate_result(player->datarate, &arate, &vrate, &drate);
        if (val) { int *r = (int*)val; r[0] = arate; r[1] = vrate; r[2] = drate; }
        return drate;
    }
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
    DUMP("deinterlace   : %d", player->video_deinterlace);

    // deinterlace filter & datarate
    DUMP("vfilter_graph : %p", player->vfilter_graph);
    DUMP("datarate      : %p", player->datarate);

    // avio
    DUMP("use_avio: %d", player->use_avio);
    DUMP("live    : %d (avsync_user %d)", player->live, player->avsync_user);

    // avudp 收流源：帧数 + 首帧各段耗时（sdp/key/io 相对 open）
    if (player->avudpsrc) {
        char sbuf[2048];
        size_t l;
        avudpsrc_dump((AVUDPSRC*)player->avudpsrc, 0, sbuf, sizeof(sbuf));
        l = strlen(sbuf);
        if (l) sbuf[l - 1] = '\0'; // dump 自带换行，去掉；DUMP 会补
        DUMP("%s", sbuf);
    }

    // ffrdp 收流源：帧数 + 首帧各段耗时（sdp/key/io 相对 open）
    if (player->ffrdpsrc) {
        char sbuf[2048];
        size_t l;
        ffrdpsrc_dump((FFRDPSRC*)player->ffrdpsrc, 0, sbuf, sizeof(sbuf));
        l = strlen(sbuf);
        if (l) sbuf[l - 1] = '\0'; // dump 自带换行，去掉；DUMP 会补
        DUMP("%s", sbuf);
    }

    // hwdec
    DUMP("hwdec_str          : %s", player->hwdec_str);
    DUMP("hwdec_type         : %d", player->hwdec_type);
    DUMP("hwdec_fmt          : %d", player->hwdec_fmt);
    DUMP("hwdec_devctx       : %p", player->hwdec_devctx);
    DUMP("hwdec_get_format_sw: %p", player->hwdec_get_format_sw);
    DUMP("hwdec_zerocopy     : %d", player->hwdec_zerocopy);

    // strings
    DUMP("rec: %s", player->rec);
    DUMP("url: %s", player->url);
    DUMP("===================");

    #undef DUMP
}
