#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include "snapshot.h"
#include "ffrender.h"
#include "third_party/sonic/sonic.h"

#include "libavutil/time.h"
#include "libavutil/pixdesc.h"
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libswresample/swresample.h"
#include "libswscale/swscale.h"

#define DEF_FRAME_RATE 20
#define DEF_PLAY_SPEED 100
#define DEF_RENDER_QUEUE_NUM 3
#define DEF_RENDER_QUEUE_NUM_MAX 8

typedef struct {
    AVFrame *frame; // holds an av_frame_ref to queued decoded frame
    int      npkt;
    int      hw;
    int      drop;
    uint64_t gen;
} RENDER_ITEM;

typedef struct {
    #define FLAG_STRETCH  (1 << 0)
    #define FLAG_UPDATE   (1 << 1)
    #define FLAG_SNAPSHOT (1 << 2)
    #define FLAG_SRCRECT  (1 << 3)
    int                flags;

    // swresampler & swscaler
    struct SwrContext *swr_context;
    struct SwsContext *sws_context;

    int                avts_sync_mode;
    int                audio_buf_npkt;
    int                video_buf_npkt;
    int                cur_speed_type;
    int                new_speed_type;
    int                cur_speed_value;
    int                new_speed_value;

    // sonic (speed without pitch change)
    #define SPEED_TYPE_RESAMPLE 0
    #define SPEED_TYPE_SONIC    1
    void              *sonic_stream;
    int                sonic_samprate;
    int                sonic_channels;
    int16_t            sonic_dst_buf[48000 * 2 / DEF_FRAME_RATE];

    // software volume
    #define SW_VOLUME_MINDB (-30)
    #define SW_VOLUME_MAXDB (+12)
    int                vol_scaler[256];
    int                vol_zerodb;
    int                vol_curvol;
    int                vol_curdb;

    // source crop rect (zoom), in video pixel coordinates (w/h = 0 means full picture)
    int                src_rect_x;
    int                src_rect_y;
    int                src_rect_w;
    int                src_rect_h;

    int                adev_samprate;
    int                swr_src_format;
    int                swr_src_samprate;
    AVChannelLayout    swr_src_chlayout;
    int                swr_dst_format;
    int                swr_dst_samprate;
    AVChannelLayout    swr_dst_chlayout;
    int16_t            swr_dst_buf[48000 * 2 / DEF_FRAME_RATE];

    int                sws_src_pixfmt;
    int                sws_src_width;
    int                sws_src_height;
    int                sws_dst_pixfmt;
    int                sws_dst_width;
    int                sws_dst_height;
    int                sws_dst_offset;
    int                sws_scale_type;

    int64_t            frate_num, frate_den, apts, vpts, tick_start, tick_adjust, frame_count;
    int64_t            vdelta; // 上一帧与当前帧的真实 pts 间隔(ms)
    PFN_PLAYER_CB      callback;
    void              *cbctx;

    // last software-rendered frame, kept for redraw after vdev surface resize/lost.
    // Only cached while paused/completed (paused=1); during playback it is not held
    // to avoid pinning one extra full-resolution frame.
    pthread_mutex_t    lock;
    AVFrame           *last_frame;
    int                paused;

    // frame queue + independent render thread: decode thread only enqueues frame refs;
    // render thread waits for A/V sync due time, draws/submits (and vdev_render presents
    // synchronously), so the sync sleeps right before the frame is actually displayed.
    pthread_t          rthread;
    int                rthread_started;
    pthread_mutex_t    qlock;
    pthread_cond_t     qcond;
    int                qstop;
    uint64_t           qgen;
    int                qhead, qtail, qcount, qnum;
    RENDER_ITEM       *qitems;

    // last hard-decoded external frame state (for paused zoom/stretch update without re-upload)
    int                hw_ext_active;
    int                hw_vw, hw_vh, hw_align;

    char snapshot[PATH_MAX];
} RENDER;

static int swvol_scaler_init(int *scaler, int mindb, int maxdb)
{
    int i;
    for (i = 0; i < 256; i++) {
        double db = mindb + (maxdb - mindb) * i / 256.0;
        scaler[i] = (int)((1 << 14) * pow(10.0, db / 20.0) + 0.5); // Q14 fix point
    }
    i = (int)((0 - mindb) * 256.0 / (maxdb - mindb) + 0.5); // index of 0dB
    if (i < 0  ) i = 0;
    if (i > 255) i = 255;
    scaler[0] = 0;
    scaler[i] = (1 << 14);
    return i;
}

static int swvol_db_to_index(int db)
{
    int i = (int)((db - SW_VOLUME_MINDB) * 256.0 / (SW_VOLUME_MAXDB - SW_VOLUME_MINDB) + 0.5);
    if (i < 0  ) i = 0;
    if (i > 255) i = 255;
    return i;
}

static void swvol_scaler_run(int16_t *buf, int n, int multiplier)
{
    if (multiplier == (1 << 14)) return;
    if (multiplier > (1 << 14)) {
        int32_t v;
        while (n--) {
            v  = ((int32_t)*buf * multiplier) >> 14;
            v  = v < -0x7fff ? -0x7fff : v;
            v  = v >  0x7fff ?  0x7fff : v;
            *buf++ = (int16_t)v;
        }
    } else {
        while (n--) { *buf = (int16_t)(((int32_t)*buf * multiplier) >> 14); buf++; }
    }
}

static void render_audio_sonic(RENDER *render, AVFrame *audio, int adev_samprate, int adev_channels, int avsync_delta, int npkt)
{
    int16_t *out = render->swr_dst_buf;
    int16_t *dst = render->sonic_dst_buf;
    int chn  = adev_channels > 0 ? adev_channels : 1;
    int maxin  = (int)(sizeof(render->swr_dst_buf  ) / (sizeof(int16_t) * chn));
    int maxout = (int)(sizeof(render->sonic_dst_buf) / (sizeof(int16_t) * chn));
    int sampnum, samptotal = 0, got;

    if (!render->sonic_stream || render->sonic_samprate != adev_samprate || render->sonic_channels != adev_channels) {
        if (render->sonic_stream) { sonicDestroyStream((sonicStream)render->sonic_stream); render->sonic_stream = NULL; }
        render->sonic_stream = sonicCreateStream(adev_samprate, adev_channels);
        render->sonic_samprate = adev_samprate;
        render->sonic_channels = adev_channels;
    }
    if (!render->sonic_stream) return;
    sonicSetSpeed((sonicStream)render->sonic_stream, (float)render->cur_speed_value / 100.0f);

    do {
        sampnum = swr_convert(render->swr_context, (uint8_t**)&out, maxin, (const uint8_t**)audio->extended_data, audio->nb_samples);
        audio->extended_data = NULL, audio->nb_samples = 0;
        if (sampnum <= 0) break;
        if (!sonicWriteShortToStream((sonicStream)render->sonic_stream, render->swr_dst_buf, sampnum)) break;
        while ((got = sonicReadShortFromStream((sonicStream)render->sonic_stream, dst, maxout)) > 0) {
            render->apts = audio->pts + 1000 * samptotal * render->cur_speed_value / (adev_samprate * DEF_PLAY_SPEED) - avsync_delta;
            if (render->avts_sync_mode < PLAYER_AVSYNC_MODE_LIVE_SYNC0 || render->audio_buf_npkt >= npkt) {
                swvol_scaler_run(dst, got * adev_channels, render->vol_scaler[render->vol_curvol]);
                render->callback(render->cbctx, PLAYER_ADEV_WRITE, dst, got * adev_channels * sizeof(int16_t));
            }
            samptotal += got;
        }
    } while (sampnum);
}

void render_audio(void *ctx, AVFrame *audio, int npkt)
{
    RENDER *render = (RENDER*)ctx;
    if (!render || !audio) return;

    int16_t *out = render->swr_dst_buf;
    int adev_format   = AV_SAMPLE_FMT_S16;
    int adev_samprate = render->callback(render->cbctx, PLAYER_ADEV_SAMPRATE, NULL, 0);
    int adev_channels = render->callback(render->cbctx, PLAYER_ADEV_CHANNELS, NULL, 0);
    int adev_chn      = adev_channels > 0 ? adev_channels : 1;
    int avsync_delta  = render->callback(render->cbctx, PLAYER_AVSYNC_DELTA , NULL, 0) * DEF_FRAME_RATE / render->new_speed_value;
    int frate, sampnum, samptotal = 0;
    static AVChannelLayout s_chlayout_mono   = AV_CHANNEL_LAYOUT_MONO;
    static AVChannelLayout s_chlayout_stereo = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout *adev_chlayout = adev_channels == 1 ? &s_chlayout_mono : &s_chlayout_stereo;

    if (  render->adev_samprate != adev_samprate
       || av_channel_layout_compare(&render->swr_src_chlayout, &audio->ch_layout) != 0
       || av_channel_layout_compare(&render->swr_dst_chlayout, adev_chlayout    ) != 0
       || render->swr_src_format != audio->format || render->swr_src_samprate != audio->sample_rate || render->swr_dst_format != adev_format
       || render->cur_speed_value != render->new_speed_value || render->cur_speed_type != render->new_speed_type || !render->swr_context) {
        render->cur_speed_type   = render->new_speed_type;
        render->cur_speed_value  = render->new_speed_value;
        render->adev_samprate    = adev_samprate;
        render->swr_src_format   = (int)audio->format;
        render->swr_src_samprate = (int)audio->sample_rate;
        render->swr_src_chlayout = audio->ch_layout;
        render->swr_dst_format   = (int)adev_format;
        render->swr_dst_samprate = (render->cur_speed_type == SPEED_TYPE_SONIC && render->cur_speed_value != DEF_PLAY_SPEED)
                                 ? adev_samprate : (int)(adev_samprate * DEF_PLAY_SPEED / render->cur_speed_value);
        render->swr_dst_chlayout = *adev_chlayout;
        if (render->swr_context) swr_free(&render->swr_context);
        swr_alloc_set_opts2(&render->swr_context, &render->swr_dst_chlayout, render->swr_dst_format, render->swr_dst_samprate, &audio->ch_layout, audio->format, audio->sample_rate, 0, NULL);
        swr_init(render->swr_context);
        if (render->sonic_stream) { sonicDestroyStream((sonicStream)render->sonic_stream); render->sonic_stream = NULL; }
    }

    if (!render->swr_context) return;

    if (render->cur_speed_type == SPEED_TYPE_SONIC && render->cur_speed_value != DEF_PLAY_SPEED) {
        render_audio_sonic(render, audio, adev_samprate, adev_channels, avsync_delta, npkt);
        return;
    }

    frate   = (render->frate_num * render->cur_speed_value) / (render->frate_den * DEF_PLAY_SPEED);
    frate   = frate > DEF_FRAME_RATE ? frate : DEF_FRAME_RATE;
    sampnum = render->adev_samprate / frate;
    do {
        sampnum = swr_convert(render->swr_context, (uint8_t**)&out, sampnum, (const uint8_t**)audio->extended_data, audio->nb_samples);
        audio->extended_data = NULL, audio->nb_samples = 0;
        if (sampnum) {
            render->apts = audio->pts + 1000 * samptotal * render->cur_speed_value / (render->adev_samprate * DEF_PLAY_SPEED) - avsync_delta;
            if (render->avts_sync_mode < PLAYER_AVSYNC_MODE_LIVE_SYNC0 || render->audio_buf_npkt >= npkt) {
                swvol_scaler_run(out, sampnum * adev_chn, render->vol_scaler[render->vol_curvol]);
                render->callback(render->cbctx, PLAYER_ADEV_WRITE, out, sampnum * adev_channels * sizeof(int16_t));
            }
            samptotal += sampnum;
        }
    } while (sampnum);
}

static int render_rect_align(AVFrame *video)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(video->format);
    int sh, sv;
    if (!desc || desc->nb_components <= 1) return 1;
    sh = desc->log2_chroma_w;
    sv = desc->log2_chroma_h;
    if (sh || sv) return 1 << (sh > sv ? sh : sv);
    return 1;
}

static void render_setup_srcrect(AVFrame *video, int x, int y, int w, int h, uint8_t *data[4], int linesize[4])
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(video->format);
    int p, i;
    for (p = 0; p < 4; p++) {
        data[p]     = video->data[p];
        linesize[p] = video->linesize[p];
    }
    if (!desc || (x == 0 && y == 0 && w == video->width && h == video->height)) return;
    for (p = 0; p < 4 && data[p]; p++) {
        int step = 1, chroma = 0, comp_idx = -1;
        for (i = 0; i < desc->nb_components; i++) {
            if (desc->comp[i].plane == p) { comp_idx = i; break; }
        }
        if (comp_idx < 0) continue;
        step = desc->comp[comp_idx].step;
        if (step <= 0) step = 1;
        chroma = (p > 0 && p < 3 && desc->nb_components > 1) ? 1 : 0;
        if (chroma) data[p] += (y >> desc->log2_chroma_h) * linesize[p] + (x >> desc->log2_chroma_w) * step;
        else        data[p] += y * linesize[p] + x * step;
    }
}

static void render_clamp_src_rect(RENDER *render, int vw, int vh, int align, int *pcx, int *pcy, int *pcw, int *pch)
{
    int cx = 0, cy = 0, cw = vw, ch = vh;
    if ((render->flags & FLAG_SRCRECT) && vw > 0 && vh > 0) {
        int x = render->src_rect_x, y = render->src_rect_y, w = render->src_rect_w, h = render->src_rect_h;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > vw) x = vw;
        if (y > vh) y = vh;
        if (w > vw - x) w = vw - x;
        if (h > vh - y) h = vh - y;
        if (align > 1) {
            x &= ~(align - 1); y &= ~(align - 1);
            w &= ~(align - 1); h &= ~(align - 1);
        }
        if (w >= 16 && h >= 16 && (w != vw || h != vh)) { cx = x; cy = y; cw = w; ch = h; }
    }
    *pcx = cx; *pcy = cy; *pcw = cw; *pch = ch;
}

static void render_calc_src_rect(RENDER *render, AVFrame *video, int *pcx, int *pcy, int *pcw, int *pch)
{
    render_clamp_src_rect(render, video->width, video->height, render_rect_align(video), pcx, pcy, pcw, pch);
}

// 更新当前帧的时间戳/帧率/音视频偏差，并计算“距离本帧应显示时刻还需等待的毫秒数”。
// 调用方需持有 render->lock；实际 av_usleep 由调用方在锁外执行。
static int64_t render_video_clock(RENDER *render, AVFrame *video, int drop)
{
    int64_t tick_cur   = av_gettime_relative() / 1000;
    int64_t tick_avdiff= (render->apts && render->vpts != video->pts) ? render->apts - video->pts : 0;
    render->tick_start =  render->tick_start ? render->tick_start : tick_cur;
    if (render->vpts && video->pts > render->vpts) {
        render->vdelta = video->pts - render->vpts;
        render->frate_num += 1000;
        render->frate_den += video->pts - render->vpts;
    }
    render->vpts = video->pts > 0 ? video->pts : 0;
    // frame_count 为已显示帧数：当前帧应在 tick_start + frame_count * frame_period 时刻显示
    int64_t tick_next  = render->tick_start + (render->frame_count * DEF_PLAY_SPEED * 1000 * render->frate_den) / (render->new_speed_value * render->frate_num);
    int64_t tick_sleep = tick_next - tick_cur;

    if (render->avts_sync_mode == PLAYER_AVSYNC_MODE_LIVE_SYNC0) render->tick_adjust = 0;
    else if (tick_avdiff > 50 ) render->tick_adjust -= 2;
    else if (tick_avdiff > 20 ) render->tick_adjust -= 1;
    else if (tick_avdiff <-50 ) render->tick_adjust += 2;
    else if (tick_avdiff <-20 ) render->tick_adjust += 1;
    tick_sleep += render->tick_adjust;
    if (!drop) render->frame_count++;
    return (!drop && tick_sleep > 0) ? tick_sleep : 0;
}

static void render_keep_last_frame(RENDER *render, AVFrame *video)
{
    if (!render->last_frame) render->last_frame = av_frame_alloc();
    if (render->last_frame) {
        av_frame_unref(render->last_frame);
        if (av_frame_ref(render->last_frame, video) < 0) av_frame_unref(render->last_frame);
    }
}

// 清空/填充 surface 底色（重建 sws 上下文、切换尺寸时用）：ARGB 清零；打包 YUV 4:2:2 填
// limited-range 黑色(Y=16, U=V=128)，否则清零会呈暗绿色，letterbox 黑边不对。
static void render_clear_surface(const SURFACE *surface)
{
    if (!surface || !surface->data || surface->stride <= 0 || surface->h <= 0) return;
    if (surface->format == SURFACE_FMT_YUYV422 || surface->format == SURFACE_FMT_UYVY422) {
        uint32_t black = surface->format == SURFACE_FMT_YUYV422 ? 0x80108010u : 0x10801080u;
        uint32_t *p = (uint32_t*)surface->data;
        int n = surface->stride * surface->h / 4;
        for (int i = 0; i < n; i++) p[i] = black;
        return;
    }
    memset(surface->data, 0, surface->stride * surface->h);
}

// 软件 sws 路径：把 video 帧画到 vdev surface 0（调用方需持有 render->lock）
static int render_video_draw_sw(RENDER *render, AVFrame *video)
{
    if (!video || video->width <= 0 || video->height <= 0 || (!video->data[0] && !video->data[3])) return 0;
    render->hw_ext_active = 0; // software path takes over the surface (vdev_lock drops external frame)
    int cx, cy, cw, ch;
    render_calc_src_rect(render, video, &cx, &cy, &cw, &ch);

    SURFACE surface;
    render->callback(render->cbctx, PLAYER_VDEV_LOCK, &surface, sizeof(surface));

    if ( (render->flags & FLAG_UPDATE) || render->sws_src_width != cw || render->sws_src_height != ch || render->sws_src_pixfmt != video->format
       || render->sws_dst_width != surface.w || render->sws_dst_height != surface.h || render->sws_dst_pixfmt != surface.format || render->sws_context == NULL)
    {
        render->sws_src_width  = cw;
        render->sws_src_height = ch;
        render->sws_src_pixfmt = video->format;
        render->sws_dst_width  = surface.w;
        render->sws_dst_height = surface.h;
        render->sws_dst_pixfmt = surface.format;
        if (render->sws_context) { sws_freeContext(render->sws_context); render->sws_context = NULL; }

        if (cw && ch && surface.w && surface.h) {
            int dstw, dsth, dstx, dsty;
            if (render->flags & FLAG_STRETCH) {
                dstw = surface.w, dsth = surface.h;
            } else {
                if (cw * surface.h > ch * surface.w) {
                    dstw = surface.w & ~7, dsth = (surface.w * ch / cw) & ~7;
                } else {
                    dsth = surface.h & ~7, dstw = (surface.h * cw / ch) & ~7;
                }
            }
            dstx = (surface.w - dstw) / 2;
            dsty = (surface.h - dsth) / 2;
            if ((surface.format == SURFACE_FMT_YUYV422 || surface.format == SURFACE_FMT_UYVY422) && (dstx & 1)) dstx--; // 4:2:2 宏像素对齐
            render->sws_dst_offset = dsty * surface.stride + dstx * (surface.cdepth / 8);
            render->sws_context    = sws_getContext(render->sws_src_width, render->sws_src_height, render->sws_src_pixfmt,
                dstw, dsth, render->sws_dst_pixfmt, render->sws_scale_type, 0, 0, 0);
            render_clear_surface(&surface);
            render->flags &= ~FLAG_UPDATE;
        }
    }

    if (render->flags & FLAG_SNAPSHOT) {
        render->flags &= ~FLAG_SNAPSHOT;
        take_snapshot(render->snapshot, 0, 0, video);
    }

    if (render->sws_context && surface.data) {
        uint8_t *src_data[4];
        int      src_linesize[4];
        render_setup_srcrect(video, cx, cy, cw, ch, src_data, src_linesize);
        AVFrame dstpic = { .data[0] = (uint8_t*)surface.data + render->sws_dst_offset, .linesize[0] = surface.stride };
        sws_scale(render->sws_context, (const uint8_t**)src_data, src_linesize, 0, render->sws_src_height, dstpic.data, dstpic.linesize);
    }
    render->callback(render->cbctx, PLAYER_VDEV_UNLOCK, NULL, 0);
    return 1;
}

static void render_redraw_locked(RENDER *render)
{
    if (render->last_frame && render->last_frame->width > 0 && render->last_frame->height > 0)
        render_video_draw_sw(render, render->last_frame);
}

// 暂停时当前显示的是外部解码帧（零拷贝）：只更新裁剪/填充参数并重绘，无需重新上传帧
static int render_hw_update(RENDER *render)
{
    if (!render->hw_ext_active || render->hw_vw <= 0 || render->hw_vh <= 0) return 0;
    int cx, cy, cw, ch;
    render_clamp_src_rect(render, render->hw_vw, render->hw_vh, render->hw_align, &cx, &cy, &cw, &ch);
    EXTERNAL_SURFACE ext = {0};
    ext.surface = NULL;
    ext.width   = render->hw_vw;
    ext.height  = render->hw_vh;
    ext.src_x   = cx; ext.src_y = cy; ext.src_w = cw; ext.src_h = ch;
    ext.stretch = !!(render->flags & FLAG_STRETCH);
    return render->callback(render->cbctx, PLAYER_VDEV_POST_SURFACE, &ext, sizeof(ext)) ? 1 : 0;
}

// 硬解零拷贝路径（调用方需持有 render->lock）：把外部解码表面交给渲染端；提交失败
// （设备丢失/不支持/待抓拍）时下载为内存帧回退软件 sws 绘制。
static void render_draw_hw_locked(RENDER *render, AVFrame *video)
{
    EXTERNAL_SURFACE ext = {0};
    render_calc_src_rect(render, video, &ext.src_x, &ext.src_y, &ext.src_w, &ext.src_h);
    ext.surface = video->data[3];
    ext.width   = video->width;
    ext.height  = video->height;
    ext.stretch = !!(render->flags & FLAG_STRETCH);
    if (!(render->flags & FLAG_SNAPSHOT) && ext.surface &&
        render->callback(render->cbctx, PLAYER_VDEV_POST_SURFACE, &ext, sizeof(ext))) {
        render->hw_ext_active = 1;
        render->hw_vw = video->width; render->hw_vh = video->height;
        render->hw_align = render_rect_align(video);
        return;
    }
    AVFrame *sw = av_frame_alloc();
    if (sw && av_hwframe_transfer_data(sw, video, 0) >= 0) {
        sw->pts = video->pts;
        if (render->paused) render_keep_last_frame(render, sw);
        render_video_draw_sw(render, sw);
    }
    if (sw) av_frame_free(&sw);
}

// 处理一帧：先按音视频时钟等待到本帧显示时刻（锁外 sleep），再绘制/提交并同步呈现。
// 队列 reset（gen 变化）或退出时丢弃过期帧；drop=1 只更新同步统计不显示。
static void render_process_frame(RENDER *render, AVFrame *video, int hw, int drop, uint64_t gen, int check_gen)
{
    int64_t wait_ms = 0;
    pthread_mutex_lock(&render->lock);
    if (check_gen) {
        pthread_mutex_lock(&render->qlock);
        int stale = (render->qgen != gen);
        pthread_mutex_unlock(&render->qlock);
        if (stale) { pthread_mutex_unlock(&render->lock); return; }
    }
    wait_ms = render_video_clock(render, video, drop);
    pthread_mutex_unlock(&render->lock);

    if (!drop && wait_ms > 0) {
        while (wait_ms > 0) {
            int64_t chunk = wait_ms > 10 ? 10 : wait_ms;
            av_usleep((unsigned)(chunk * 1000));
            wait_ms -= chunk;
            pthread_mutex_lock(&render->qlock);
            int abort = render->qstop || (check_gen && render->qgen != gen);
            pthread_mutex_unlock(&render->qlock);
            if (abort) return;
        }
    }
    if (drop) return;

    pthread_mutex_lock(&render->lock);
    if (check_gen) {
        pthread_mutex_lock(&render->qlock);
        int stale = (render->qgen != gen || render->qstop);
        pthread_mutex_unlock(&render->qlock);
        if (stale) { pthread_mutex_unlock(&render->lock); return; }
    }
    if (hw) {
        render_draw_hw_locked(render, video);
    } else {
        if (render->paused) render_keep_last_frame(render, video);
        render_video_draw_sw(render, video);
    }
    pthread_mutex_unlock(&render->lock);
}

static void* render_thread_proc(void *param)
{
    RENDER *render = (RENDER*)param;
    AVFrame *cur = av_frame_alloc();
    if (!cur) return NULL;
    for (;;) {
        pthread_mutex_lock(&render->qlock);
        while (render->qcount <= 0 && !render->qstop) pthread_cond_wait(&render->qcond, &render->qlock);
        if (render->qstop) { pthread_mutex_unlock(&render->qlock); break; }
        RENDER_ITEM *slot = &render->qitems[render->qhead];
        av_frame_move_ref(cur, slot->frame);
        int hw = slot->hw, drop = slot->drop;
        uint64_t gen = slot->gen;
        render->qhead = (render->qhead + 1) % render->qnum;
        render->qcount--;
        pthread_cond_broadcast(&render->qcond);
        pthread_mutex_unlock(&render->qlock);

        render_process_frame(render, cur, hw, drop, gen, 1);
        av_frame_unref(cur);
    }
    av_frame_free(&cur);
    return NULL;
}

// 渲染一帧视频：有效帧（或 drop 帧）返回 1，无效帧返回 0。
// 解码线程只把帧引用入 ffrender 内部队列后立即返回；由独立渲染线程在显示时刻做音视频同步等待，
// 再绘制/提交并同步调用 vdev_render 呈现（因此同步基准就是实际显示时刻，不再经过 vdev 队列）。
// hw=1 为硬解零拷贝（提交失败时渲染线程内部下载回退软件绘制）；hw=0 为软件 sws 路径。
int render_video(void *ctx, AVFrame *video, int npkt, int hw)
{
    RENDER *render = (RENDER*)ctx;
    if (!render || !video) return 0;
    if (video->width <= 0 || video->height <= 0 || (!video->data[0] && !video->data[3])) return 0;
    int drop = render->avts_sync_mode >= PLAYER_AVSYNC_MODE_LIVE_SYNC0 && render->video_buf_npkt < npkt;

    if (!render->rthread_started) { // 渲染线程创建失败时的同步兜底
        render_process_frame(render, video, hw, drop, 0, 0);
        return 1;
    }

    pthread_mutex_lock(&render->qlock);
    while (render->qcount >= render->qnum && !render->qstop) pthread_cond_wait(&render->qcond, &render->qlock);
    if (render->qstop) { pthread_mutex_unlock(&render->qlock); return 0; }
    RENDER_ITEM *slot = &render->qitems[render->qtail];
    if (av_frame_ref(slot->frame, video) < 0) { pthread_mutex_unlock(&render->qlock); return 0; }
    slot->npkt = npkt;
    slot->hw   = hw;
    slot->drop = drop;
    slot->gen  = render->qgen;
    render->qtail = (render->qtail + 1) % render->qnum;
    render->qcount++;
    pthread_cond_broadcast(&render->qcond);
    pthread_mutex_unlock(&render->qlock);
    return 1;
}

void* render_init(void *type, PFN_PLAYER_CB callback, void *cbctx, int queue_num)
{
    RENDER *render = (RENDER*)calloc(1, sizeof(RENDER));
    if (!render) return NULL;
    int qnum = queue_num > 0 ? queue_num : DEF_RENDER_QUEUE_NUM;
    if (qnum > DEF_RENDER_QUEUE_NUM_MAX) qnum = DEF_RENDER_QUEUE_NUM_MAX;
    render->qnum   = qnum;
    render->qitems = (RENDER_ITEM*)calloc(qnum, sizeof(RENDER_ITEM));
    if (!render->qitems) { free(render); return NULL; }
    render->sws_scale_type  = SWS_FAST_BILINEAR;
    render->new_speed_value = DEF_PLAY_SPEED;
    render->frate_num       = 1000;
    render->frate_den       = 1000 / DEF_FRAME_RATE;
    render->vdelta          = 0;
    render->callback        = callback;
    render->cbctx           = cbctx;
    render->vol_zerodb      = swvol_scaler_init(render->vol_scaler, SW_VOLUME_MINDB, SW_VOLUME_MAXDB);
    render->vol_curvol      = render->vol_zerodb;
    render->vol_curdb       = 0;
    pthread_mutex_init(&render->lock, NULL);
    pthread_mutex_init(&render->qlock, NULL);
    pthread_cond_init (&render->qcond, NULL);
    render->qgen = 1;
    for (int i = 0; i < render->qnum; i++) render->qitems[i].frame = av_frame_alloc();
    if (pthread_create(&render->rthread, NULL, render_thread_proc, render) == 0) render->rthread_started = 1;
    return render;
}

void render_exit(void *ctx)
{
    RENDER *render = (RENDER*)ctx;
    if (!render) return;
    if (render->rthread_started) {
        pthread_mutex_lock(&render->qlock);
        render->qstop = 1;
        pthread_cond_broadcast(&render->qcond);
        pthread_mutex_unlock(&render->qlock);
        pthread_join(render->rthread, NULL);
        render->rthread_started = 0;
    }
    for (int i = 0; i < render->qnum; i++) {
        if (render->qitems[i].frame) av_frame_free(&render->qitems[i].frame);
    }
    free(render->qitems);
    pthread_mutex_destroy(&render->qlock);
    pthread_cond_destroy (&render->qcond);
    if (render->swr_context ) swr_free(&render->swr_context);
    if (render->sws_context ) sws_freeContext(render->sws_context);
    if (render->sonic_stream) sonicDestroyStream((sonicStream)render->sonic_stream);
    if (render->last_frame  ) av_frame_free(&render->last_frame);
    pthread_mutex_destroy(&render->lock);
    free(render);
}

long render_set(void *ctx, char *key, void *val)
{
    RENDER *render = (RENDER*)ctx;
    if (!ctx || !key) return -1;
    if (strcmp(key, PLAYER_KEY_SPEED) == 0 || strcmp(key, "i_reset") == 0) {
        int n = (intptr_t)val;
        n = n < 300 ? n : 300;
        n = n > 10  ? n : 10;
        int reset = strcmp(key, "i_reset") == 0;
        pthread_mutex_lock(&render->lock);
        if ((intptr_t)val != -1) render->new_speed_value = n;
        if (reset) {
            // seek/reconnect：丢弃旧位置的排队帧，避免 reset 后渲染线程仍显示旧帧
            pthread_mutex_lock(&render->qlock);
            render->qgen++;
            while (render->qcount > 0) {
                RENDER_ITEM *slot = &render->qitems[render->qhead];
                av_frame_unref(slot->frame);
                render->qhead = (render->qhead + 1) % render->qnum;
                render->qcount--;
            }
            render->qtail = render->qhead;
            pthread_cond_broadcast(&render->qcond);
            pthread_mutex_unlock(&render->qlock);
        }
        render->vpts = render->frame_count = render->tick_start = render->tick_adjust = 0;
        if (reset) render->apts = 0;
        pthread_mutex_unlock(&render->lock);
        if (reset && render->sonic_stream) {
            sonicDestroyStream((sonicStream)render->sonic_stream);
            render->sonic_stream = NULL;
        }
    }
    else if (strcmp(key, "i_paused") == 0) {
        int paused = (intptr_t)val ? 1 : 0;
        pthread_mutex_lock(&render->lock);
        render->paused = paused;
        if (!paused && render->last_frame) av_frame_unref(render->last_frame);
        pthread_mutex_unlock(&render->lock);
    }
    else if (strcmp(key, "i_frame_delta") == 0) {
        int64_t d = (int64_t)(intptr_t)val;
        if (d > 0) render->vdelta = d;
    }
    else if (strcmp(key, PLAYER_KEY_SPEED_TYPE) == 0) {
        int t = (intptr_t)val ? SPEED_TYPE_SONIC : SPEED_TYPE_RESAMPLE;
        render->new_speed_type = t;
    }
    else if (strcmp(key, PLAYER_KEY_VOLUME) == 0) {
        int db = (int)(intptr_t)val;
        if (db < SW_VOLUME_MINDB) db = SW_VOLUME_MINDB;
        if (db > SW_VOLUME_MAXDB) db = SW_VOLUME_MAXDB;
        render->vol_curdb  = db;
        render->vol_curvol = swvol_db_to_index(db);
        if (db == SW_VOLUME_MINDB) render->vol_curvol = 0;
    }
    else if (strcmp(key, PLAYER_KEY_SRC_RECT) == 0) {
        int x = 0, y = 0, w = 0, h = 0;
        if (!val || sscanf((const char*)val, "%d,%d,%d,%d", &x, &y, &w, &h) != 4 || x < 0 || y < 0 || w <= 0 || h <= 0) {
            x = y = w = h = 0; render->flags &= ~FLAG_SRCRECT;
        } else {
            render->flags |= FLAG_SRCRECT;
        }
        render->src_rect_x = x; render->src_rect_y = y; render->src_rect_w = w; render->src_rect_h = h;
        render->flags |= FLAG_UPDATE;
        pthread_mutex_lock(&render->lock);
        if (!render_hw_update(render)) render_redraw_locked(render);
        pthread_mutex_unlock(&render->lock);
    }
    else if (strcmp(key, PLAYER_KEY_STRETCH) == 0) {
        if ((intptr_t)val) render->flags |= FLAG_STRETCH;
        else render->flags &= ~FLAG_STRETCH;
        render->flags |= FLAG_UPDATE;
        pthread_mutex_lock(&render->lock);
        if (!render_hw_update(render)) render_redraw_locked(render);
        pthread_mutex_unlock(&render->lock);
    }
    else if (strcmp(key, PLAYER_KEY_REDRAW) == 0) {
        pthread_mutex_lock(&render->lock);
        if (!render_hw_update(render)) render_redraw_locked(render);
        pthread_mutex_unlock(&render->lock);
    }
    else if (strcmp(key, PLAYER_KEY_SNAPSHOT) == 0 && val) {
        strncpy(render->snapshot, val, sizeof(render->snapshot) - 1);
        render->flags |= FLAG_SNAPSHOT;
    }
    else if (strcmp(key, PLAYER_KEY_AVSYNC_MODE) == 0) render->avts_sync_mode = (intptr_t)val;
    else if (strcmp(key, PLAYER_KEY_AUDIO_NPKT ) == 0) render->audio_buf_npkt = (intptr_t)val;
    else if (strcmp(key, PLAYER_KEY_VIDEO_NPKT ) == 0) render->video_buf_npkt = (intptr_t)val;
    else return -1;
    return 0;
}

long render_get(void *ctx, char *key, void *val)
{
    RENDER *render = (RENDER*)ctx;
    if (!ctx || !key) return 0;
    if (key == PLAYER_KEY_MEDIA_POSITION) return (render->apts > render->vpts ? render->apts : render->vpts);
    if (strcmp(key, "i_video_pts") == 0) return render->vpts;
    if (strcmp(key, PLAYER_KEY_SPEED      ) == 0) return render->cur_speed_value;
    if (strcmp(key, PLAYER_KEY_SPEED_TYPE ) == 0) return render->new_speed_type;
    if (strcmp(key, PLAYER_KEY_STRETCH    ) == 0) return !!(render->flags & FLAG_STRETCH);
    if (strcmp(key, PLAYER_KEY_VOLUME     ) == 0) return render->vol_curdb;
    if (strcmp(key, PLAYER_KEY_AVSYNC_MODE) == 0) return render->avts_sync_mode;
    if (strcmp(key, PLAYER_KEY_AUDIO_NPKT ) == 0) return render->audio_buf_npkt;
    if (strcmp(key, PLAYER_KEY_VIDEO_NPKT ) == 0) return render->video_buf_npkt;
    if (strcmp(key, PLAYER_KEY_SRC_RECT   ) == 0) {
        if (val) {
            int *r = (int*)val;
            r[0] = (render->flags & FLAG_SRCRECT) ? render->src_rect_x : 0;
            r[1] = (render->flags & FLAG_SRCRECT) ? render->src_rect_y : 0;
            r[2] = (render->flags & FLAG_SRCRECT) ? render->src_rect_w : 0;
            r[3] = (render->flags & FLAG_SRCRECT) ? render->src_rect_h : 0;
        }
        return (render->flags & FLAG_SRCRECT) ? 1 : 0;
    }
    if (strcmp(key, "i_frame_ms") == 0) return render->vdelta > 0 ? render->vdelta : (render->frate_num ? (long)(render->frate_den * 1000 / render->frate_num) : 40);
    if (strcmp(key, "i_snapshot_pending") == 0) return !!(render->flags & FLAG_SNAPSHOT);
    return 0;
}

void render_dump(void *ctx, char *str, int len, int page)
{
    if (!ctx || !str || !len) return;
    RENDER *render = ctx;
    int     pos = 0, n;

    #define DUMP(fmt, ...) \
        do { \
            if (pos < len) { \
                n = snprintf(str + pos, len - pos, fmt "\n", ##__VA_ARGS__); \
                if (n > 0) pos += n; \
            } \
        } while(0)

    DUMP("=== RENDER DUMP ===");

    // flags
    DUMP("flags          : 0x%x", render->flags);

    // swr & sws context
    DUMP("swr_context    : %p", render->swr_context);
    DUMP("sws_context    : %p", render->sws_context);

    // sync & buf
    DUMP("avts_sync_mode : %d", render->avts_sync_mode);
    DUMP("audio_buf_npkt : %d", render->audio_buf_npkt);
    DUMP("video_buf_npkt : %d", render->video_buf_npkt);
    DUMP("render_queue   : %d", render->qnum);
    DUMP("paused         : %d", render->paused);

    // speed
    DUMP("cur_speed_type : %d", render->cur_speed_type);
    DUMP("new_speed_type : %d", render->new_speed_type);
    DUMP("cur_speed_value: %d", render->cur_speed_value);
    DUMP("new_speed_value: %d", render->new_speed_value);
    DUMP("sonic_stream   : %p", render->sonic_stream);

    // software volume
    DUMP("vol_curvol: %d", render->vol_curvol);
    DUMP("vol_curdb : %d", render->vol_curdb);
    DUMP("vol_zerodb: %d", render->vol_zerodb);

    // source crop rect
    DUMP("src_rect  : %d,%d,%d,%d", render->src_rect_x, render->src_rect_y, render->src_rect_w, render->src_rect_h);

    // audio device & swr src
    DUMP("adev_samprate   : %d", render->adev_samprate);
    DUMP("swr_src_format  : %d", render->swr_src_format);
    DUMP("swr_src_samprate: %d", render->swr_src_samprate);

    // swr dst (skip swr_dst_chlayout, swr_dst_buf)
    DUMP("swr_dst_format  : %d", render->swr_dst_format);
    DUMP("swr_dst_samprate: %d", render->swr_dst_samprate);

    // sws src
    DUMP("sws_src_pixfmt: %d", render->sws_src_pixfmt);
    DUMP("sws_src_width : %d", render->sws_src_width);
    DUMP("sws_src_height: %d", render->sws_src_height);

    // sws dst
    DUMP("sws_dst_pixfmt: %d", render->sws_dst_pixfmt);
    DUMP("sws_dst_width : %d", render->sws_dst_width);
    DUMP("sws_dst_height: %d", render->sws_dst_height);
    DUMP("sws_dst_offset: %d", render->sws_dst_offset);
    DUMP("sws_scale_type: %d", render->sws_scale_type);

    // timing
    DUMP("frate_num   : %lld", (long long)render->frate_num);
    DUMP("frate_den   : %lld", (long long)render->frate_den);
    DUMP("apts        : %lld", (long long)render->apts);
    DUMP("vpts        : %lld", (long long)render->vpts);
    DUMP("tick_start  : %lld", (long long)render->tick_start);
    DUMP("tick_adjust : %lld", (long long)render->tick_adjust);
    DUMP("frame_count : %lld", (long long)render->frame_count);

    // callback
    DUMP("callback: %p", render->callback);
    DUMP("cbctx   : %p", render->cbctx);

    // snapshot
    DUMP("snapshot: %s", render->snapshot);

    DUMP("===================");
    #undef DUMP
}
