#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/time.h>
#include <ffhttpd/avmuxer.h>
#include <ffrdp.h>
#include "ffrdpsrc.h"

static int ringbuf_write(char *rbuf, int maxsize, int tail, char *src, int len)
{
    char *buf1 = rbuf    + tail;
    int   len1 = maxsize - tail < len ? maxsize - tail : len;
    char *buf2 = rbuf;
    int   len2 = len - len1;
    memcpy(buf1, src + 0   , len1);
    memcpy(buf2, src + len1, len2);
    return (tail + len) % maxsize;
}

static int ringbuf_read(char *rbuf, int maxsize, int head, char *dst, int len)
{
    char *buf1 = rbuf    + head;
    int   len1 = maxsize - head < len ? maxsize - head : len;
    char *buf2 = rbuf;
    int   len2 = len - len1;
    if (dst) {
        memcpy(dst + 0   , buf1, len1);
        memcpy(dst + len1, buf2, len2);
    }
    return (head + len) % maxsize;
}

/* 与发送端（ipcam-app 的 ffrdpsrv）的流序号约定，见 ffrdpsrc.h */
#define STREAM_AUDIO   FFRDPSRC_STREAM_AUDIO
#define STREAM_VIDEO   FFRDPSRC_STREAM_VIDEO
#define STREAM_META    FFRDPSRC_STREAM_META

/* 启动期"要 IDR"：连上就发一次，之后每 600ms 一次，拿到第一帧关键帧就停。
 * 最多 18s —— 与 avudpsrc 的默认口径一致（p2p 的"链路已通"常常早于真实通路）。 */
#define KEYREQ_INT_MS   600
#define KEYREQ_TRIES    30

/* SDP 之前最多攒多少视频帧 / 多少字节（I 帧先到也不丢，SDP 一到补进 muxer） */
#define PRE_SDP_FRAMES  64
#define PRE_SDP_BYTES   (192 * 1024)

/* ffp2p 的单包业务载荷上限比以太网 MTU 小（帧层加密时明文 1384）；
 * ffrdp 的帧 = 4 B 帧头 + mss（FEC 再 +2）⇒ mss 取 1376。用户自己写了 mss: 就尊重。 */
#define FFRDP_P2P_MSS   1376

/* TLV 重装缓冲：ffrdp 的 RECVDATA 是**按 mss 帧**回调的，一个 TLV 帧会跨多次回调 */
#define RX_CAP (FFRDPAV_MAX_PAYLOAD + 64 * 1024)

struct FFRDPSRC {
    #define FLAG_CLOSED    (1 << 0)
    #define FLAG_SDPRDY    (1 << 1)
    #define FLAG_HDRRDY    (1 << 2)
    #define FLAG_NEEDDROP  (1 << 3)
    #define FLAG_CONNECTED (1 << 4)
    #define FLAG_DEAD      (1 << 5)
    uint32_t flags;
    void    *ffrdp;
    int      conn;   // 客户端连接句柄（FFRDP_CONNECT 之后有效，-1 = 没有）
    AVMUXER *muxer;

    // 以下全部来自 meta 流的 SDP（收到之前不建 muxer）
    int      aenc ;  // 0 = alaw, 1 = aac
    int      venc ;  // 0 = h264, 1 = h265
    int      frate;  // 视频帧率
    int      arate;  // 音频采样率
    int      chnum;  // 声道数
    uint8_t  aac_info[2];

    // 环形缓冲（大小由 open 的 bufsize 给）
    uint8_t        *ring_buff;
    int             ring_size, ring_head, ring_tail, ring_curr;
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    uint32_t a_pts, v_pts;
    int64_t  a_frames, a_bytes, v_frames, v_bytes, drops, io_reads, io_bytes;

    // 首帧各段的到达时刻（ms，0 = 还没到）：open → sdp(meta) → 第一个关键帧 → avformat 读到首字节
    uint32_t open_ms, sdp_ms, key_ms, io_ms;
    int64_t  open_us;
    uint32_t first_vid_ms, first_i_ms;
    uint32_t key_drop_no_sdp;

    // 收包计数（排障用）
    int64_t  rx_frames, rx_bytes, ctrl_rx, bad_frames, keyreq_tx, ctrl_tx, conn_lost;

    // TLV 重装（只有 ffrdp 的回调线程碰它，不需要锁）
    uint8_t *rx_buf;
    int      rx_len;

    // SDP 之前的视频帧缓存（从 I 帧开始的连续段，见 pre_cache_*）
    uint8_t *pre_buf;
    int      pre_size, pre_used, pre_count;
    int      pre_lost;
    struct { int off, len, key; } pre_idx[PRE_SDP_FRAMES];
    uint32_t pre_sdp_frames;

    // 启动期要 IDR 的线程（不能在 ffrdp 的协议回调里调 ffrdp_send）
    pthread_t   key_th;
    int         key_th_run;
    uint32_t    keyreq_next_ms;  // 下一次该发 KEYREQ 的时刻
    int         key_cnt;
};

static uint32_t ffrdpsrc_now_ms(void)
{
    return (uint32_t)(av_gettime_relative() / 1000);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static const char* ffrdpsrc_lat_str(char *buf, int len, uint32_t t, uint32_t base, int64_t base_us);

/* ---------------- muxer 输出回调 ---------------- */
static void muxer_callback(void *cbctx, int cmd, uint8_t *buf, int len)
{
    FFRDPSRC *s = (FFRDPSRC*)cbctx;
    switch (cmd) {
    case AVMUXER_CMD_CHECK_BUF:
        if (s->ring_size - s->ring_curr < len) { s->flags |= FLAG_NEEDDROP; break; }
        if ((long)buf) s->flags &= ~FLAG_NEEDDROP;   // 关键帧来了：清掉"等关键帧"的丢弃标记
        break;
    case AVMUXER_CMD_WRITE_HDR:
    case AVMUXER_CMD_WRITE_BUF:
        if (  (s->flags & FLAG_NEEDDROP)
           || (cmd == AVMUXER_CMD_WRITE_HDR &&  (s->flags & FLAG_HDRRDY))
           || (cmd == AVMUXER_CMD_WRITE_BUF && !(s->flags & FLAG_HDRRDY))) { s->drops++; break; }
        pthread_mutex_lock(&s->lock);
        if (s->ring_size - s->ring_curr >= len) {
            s->ring_tail  = ringbuf_write((char*)s->ring_buff, s->ring_size, s->ring_tail, (char*)buf, len);
            s->ring_curr += len;
            pthread_cond_signal(&s->cond);
        }
        pthread_mutex_unlock(&s->lock);
        break;
    }
}

/* ---------------- SDP 之前的视频帧缓存 ---------------- */
static void video_feed(FFRDPSRC *s, uint8_t *buf, int len, int key)
{
    s->v_frames++; s->v_bytes += len;
    s->v_pts = 1000 * s->v_frames / s->frate;
    if (!(s->flags & FLAG_HDRRDY)) {
        if (!key) return;   // 没有 IDR 之前不建头
        s->muxer->video (s->muxer, buf, len, key, s->v_pts);  // 预喂：只为抓 SPS/PPS
        s->muxer->header(s->muxer, "all");
        s->flags |= FLAG_HDRRDY;
    }
    if (key && !s->key_ms) s->key_ms = ffrdpsrc_now_ms();
    s->muxer->video(s->muxer, buf, len, key, s->v_pts);
}

static int pre_cache_add(FFRDPSRC *s, uint8_t *buf, int len, int key)
{
    if (!s->pre_buf || s->pre_count >= PRE_SDP_FRAMES || s->pre_used + len > s->pre_size) return -1;
    memcpy(s->pre_buf + s->pre_used, buf, (size_t)len);
    s->pre_idx[s->pre_count].off = s->pre_used;
    s->pre_idx[s->pre_count].len = len;
    s->pre_idx[s->pre_count].key = key;
    s->pre_count++;
    s->pre_used += len;
    return 0;
}

static void pre_cache_flush(FFRDPSRC *s)
{
    int i, freeb;

    if (!s->muxer) return;
    for (i = 0; i < s->pre_count; i++) {
        int len = s->pre_idx[i].len;
        pthread_mutex_lock(&s->lock);
        freeb = s->ring_size - s->ring_curr;
        pthread_mutex_unlock(&s->lock);
        if (freeb < len) break;   // 环里放不下就停：少补几帧，总比撑爆环把活的帧一起丢好
        video_feed(s, s->pre_buf + s->pre_idx[i].off, len, s->pre_idx[i].key);
    }
    s->pre_sdp_frames = (uint32_t)i;
    s->pre_count = s->pre_used = 0;
    s->pre_lost  = 0;
}

// SDP 只关心几行：视频 rtpmap（H264/H265）、a=framerate、音频 rtpmap（MPEG4-GENERIC/PCMA 的 rate/ch）
static void sdp_parse(FFRDPSRC *s, const char *sdp, int len)
{
    char *p;
    if ((p = strstr(sdp, "a=rtpmap:")) != NULL) {
        if      (strstr(p, "H265") != NULL) s->venc = 1;
        else if (strstr(p, "H264") != NULL) s->venc = 0;
    }
    if ((p = strstr(sdp, "a=framerate:")) != NULL) {
        int fps = atoi(p + 12);
        if (fps > 0) s->frate = fps;
    }
    if ((p = strstr(sdp, "MPEG4-GENERIC/")) != NULL) {
        int rate = 0, ch = 0, aacinfo = 0;
        s->aenc = 1;
        if (sscanf(p + 14, "%d/%d/%x", &rate, &ch, &aacinfo) == 3 && rate > 0 && ch > 0) {
            s->arate = rate; s->chnum = ch;
            s->aac_info[0] = (aacinfo >> 0) & 0xFF;
            s->aac_info[1] = (aacinfo >> 8) & 0xFF;
        }
    } else if ((p = strstr(sdp, "PCMA/")) != NULL) {
        int rate = 0, ch = 0;
        s->aenc = 0;
        if (sscanf(p + 5, "%d/%d", &rate, &ch) == 2 && rate > 0) { s->arate = rate; s->chnum = ch > 0 ? ch : 1; }
    }
    av_log(NULL, AV_LOG_INFO, "ffrdp: sdp: %s/%s, %dfps, %dHz x%d, aac: 0x%02x%02x\n",
           s->venc ? "h265" : "h264", s->aenc ? "aac" : "alaw", s->frate, s->arate, s->chnum,
           s->aac_info[0], s->aac_info[1]);
    (void)len;
}

/* 首帧取证：第一条视频包 / 第一个 I 帧各记一次，不管 SDP 到没到 */
static void mark_first(FFRDPSRC *s, int key, int len)
{
    char t1[32];

    if (!s->first_vid_ms) {
        s->first_vid_ms = ffrdpsrc_now_ms();
        av_log(NULL, AV_LOG_WARNING, "ffrdp: first video packet at %s (%d B)%s\n",
               ffrdpsrc_lat_str(t1, sizeof(t1), s->first_vid_ms, s->open_ms, s->open_us), len,
               s->muxer ? "" : ", still waiting SDP");
    }
    if (key && !s->first_i_ms) {
        s->first_i_ms = ffrdpsrc_now_ms();
        av_log(NULL, AV_LOG_WARNING, "ffrdp: first I frame at %s (%d B)%s\n",
               ffrdpsrc_lat_str(t1, sizeof(t1), s->first_i_ms, s->open_ms, s->open_us), len,
               s->muxer ? "" : ", still waiting SDP");
    }
}

/* 收到一个完整 TLV 帧：与 avudpsrc 的 avudp_frame 同一套 muxer / pts / 预缓存逻辑 */
static void handle_frame(FFRDPSRC *s, int type, int key, uint8_t *buf, int len)
{
    if (type == FFRDPAV_T_VIDEO) mark_first(s, key, len);

    if (type == FFRDPAV_T_META) {
        if (!(s->flags & FLAG_SDPRDY)) {
            s->flags |= FLAG_SDPRDY;
            s->sdp_ms = ffrdpsrc_now_ms();
            sdp_parse(s, (const char*)buf, len);
            if (!s->muxer) s->muxer = flvmuxer_init(s->aenc, s->aac_info, s->venc, s->frate,
                                                    muxer_callback, s);
            pre_cache_flush(s);   // SDP 之前先到的视频帧（第一帧一定是 I 帧）
        }
    } else if (type == FFRDPAV_T_AUDIO && s->muxer) {
        s->a_frames++; s->a_bytes += len;
        if (s->aenc) s->a_pts = 1000 * s->a_frames * 1024 / s->arate;
        else         s->a_pts = 1000 * s->a_bytes / (sizeof(int16_t) * s->chnum) / s->arate;
        s->muxer->audio(s->muxer, buf, len, 0, s->a_pts);
    } else if (type == FFRDPAV_T_VIDEO && s->muxer) {
        video_feed(s, buf, len, key);
    } else if (type == FFRDPAV_T_VIDEO) {
        // 还没有 SDP/muxer：从 I 帧开始攒，SDP 一到补进去
        if (key) {
            s->pre_count = s->pre_used = 0;
            s->pre_lost  = 0;
            if (pre_cache_add(s, buf, len, 1) != 0) {
                s->pre_lost = 1;
                s->key_drop_no_sdp++;
                if (s->key_drop_no_sdp == 1)
                    av_log(NULL, AV_LOG_WARNING, "ffrdp: pre-SDP cache too small for a %d B I frame, "
                           "dropped, wait next\n", len);
            }
        } else if (s->pre_count > 0 && !s->pre_lost) {
            if (pre_cache_add(s, buf, len, 0) != 0) {
                s->pre_count = s->pre_used = 0;
                s->pre_lost  = 1;
            }
        }
    }

    // resync apts & vpts（音视频各自按帧率/采样率推时间，漂了 1s 就拉齐）
    if      ((int32_t)s->a_pts - (int32_t)s->v_pts >  1000) { s->v_pts = s->a_pts; s->v_frames = s->v_pts * s->frate / 1000; }
    else if ((int32_t)s->a_pts - (int32_t)s->v_pts < -1000) {
        s->a_pts = s->v_pts;
        if (s->aenc) s->a_frames = s->a_pts * s->arate / 1000 / 1024;
        else         s->a_bytes  = s->a_pts * s->arate / 1000 * (sizeof(int16_t) * s->chnum);
    }
}

/* TLV 重装：RECVDATA 只给 mss 大小的片，凑满一个帧头 + 载荷才交付 */
static void rx_parse(FFRDPSRC *s)
{
    while (s->rx_len >= FFRDPAV_HDR_LEN) {
        uint8_t *p    = s->rx_buf;
        uint32_t len  = get_be32(p + 4);
        int      type = p[0];
        int      key  = p[1] & 1;

        if (len > (uint32_t)FFRDPAV_MAX_PAYLOAD) {
            // 流已经乱了（或对端不是这套协议）：整段丢掉，等下一个头
            s->bad_frames++;
            s->rx_len = 0;
            return;
        }
        if ((uint32_t)s->rx_len < FFRDPAV_HDR_LEN + len) return;   // 还没收全
        s->rx_bytes += (int64_t)len;
        if (type == FFRDPAV_T_CTRL) {
            // v1 只定义 KEYREQ（客户端→服务端的反方向）；其它子命令先记数，以后给 PTZ 用
            s->ctrl_rx++;
        } else if (type == FFRDPAV_T_VIDEO || type == FFRDPAV_T_AUDIO || type == FFRDPAV_T_META) {
            handle_frame(s, type, key, p + FFRDPAV_HDR_LEN, (int)len);
        } else {
            s->bad_frames++;
        }
        s->rx_frames++;
        memmove(p, p + FFRDPAV_HDR_LEN + len, (size_t)(s->rx_len - FFRDPAV_HDR_LEN - (int)len));
        s->rx_len -= FFRDPAV_HDR_LEN + (int)len;
    }
}

/* ---------------- ffrdp 事件回调（协议线程，不能阻塞、不能调 ffrdp_*）---------------- */
static long ffrdp_on_event(void *cbctx, const FFRDP_EVENT *ev)
{
    FFRDPSRC *s = (FFRDPSRC*)cbctx;

    if (!s || !ev) return FFRDP_NOT_CONSUMED;

    if (ev->type == FFRDP_CONNECT) {
        pthread_mutex_lock(&s->lock);
        s->conn = ev->conn;
        s->flags |= FLAG_CONNECTED;
        pthread_cond_signal(&s->cond);
        pthread_mutex_unlock(&s->lock);
        av_log(NULL, AV_LOG_WARNING, "ffrdp: connected (conn %d)\n", ev->conn);
    } else if (ev->type == FFRDP_DISCONN) {
        pthread_mutex_lock(&s->lock);
        s->conn_lost++;
        s->conn = -1;
        s->flags |= FLAG_DEAD | FLAG_CLOSED;   // 断了：让 io_read 返回 EOF，由上层决定是否重开
        pthread_cond_signal(&s->cond);
        pthread_mutex_unlock(&s->lock);
        av_log(NULL, AV_LOG_WARNING, "ffrdp: disconnected (conn %d, code %d)\n", ev->conn, ev->code);
    } else if (ev->type == FFRDP_RECVDATA) {
        int n = ev->len;
        if (!ev->buf || n <= 0) return FFRDP_CONSUMED;
        if (s->rx_len + n > RX_CAP) {   // 不可能：单帧上限内一定放得下；真溢出说明流乱了
            s->bad_frames++;
            s->rx_len = 0;
            return FFRDP_CONSUMED;
        }
        memcpy(s->rx_buf + s->rx_len, ev->buf, (size_t)n);
        s->rx_len += n;
        rx_parse(s);
        return FFRDP_CONSUMED;
    }
    return FFRDP_NOT_CONSUMED;
}

/* ---------------- 启动期要 IDR 的线程 ---------------- */
static int ffrdpsrc_send_keyreq(FFRDPSRC *s)
{
    uint8_t f[FFRDPAV_HDR_LEN + 1];
    int     conn;

    pthread_mutex_lock(&s->lock);
    conn = s->conn;
    pthread_mutex_unlock(&s->lock);
    if (conn < 0 || !s->ffrdp) return -1;

    memset(f, 0, sizeof(f));
    f[0] = FFRDPAV_T_CTRL;
    put_be32(f + 4, 1);
    f[FFRDPAV_HDR_LEN] = FFRDPAV_CTRL_KEYREQ;
    if (ffrdp_send(s->ffrdp, conn, (char*)f, (int)sizeof(f), 0) <= 0) return -1;
    s->keyreq_tx++;
    return 0;
}

int ffrdpsrc_send_ctrl(FFRDPSRC *s, const void *payload, int len)
{
    uint8_t f[FFRDPAV_HDR_LEN + 64];
    int     conn;

    if (!s || !payload || len < 1 || len > 64) return -1;

    pthread_mutex_lock(&s->lock);
    conn = s->conn;
    if ((s->flags & FLAG_CLOSED) || !s->ffrdp) conn = -1;
    pthread_mutex_unlock(&s->lock);
    if (conn < 0) return -1;

    memset(f, 0, FFRDPAV_HDR_LEN);
    f[0] = FFRDPAV_T_CTRL;
    put_be32(f + 4, (uint32_t)len);
    memcpy(f + FFRDPAV_HDR_LEN, payload, (size_t)len);
    if (ffrdp_send(s->ffrdp, conn, (char*)f, FFRDPAV_HDR_LEN + len, 0) <= 0) return -1;
    s->ctrl_tx++;
    return 0;
}

static void* ffrdpsrc_key_thread(void *arg)
{
    FFRDPSRC *s = (FFRDPSRC*)arg;

    while (s->key_th_run) {
        uint32_t now = ffrdpsrc_now_ms();
        int      need;

        pthread_mutex_lock(&s->lock);
        need = (s->flags & FLAG_CONNECTED) && !(s->flags & (FLAG_CLOSED | FLAG_DEAD));
        pthread_mutex_unlock(&s->lock);

        if (need && !s->first_i_ms && s->key_cnt < KEYREQ_TRIES &&
            (!s->keyreq_next_ms || (int32_t)(now - s->keyreq_next_ms) >= 0)) {
            if (ffrdpsrc_send_keyreq(s) == 0) s->key_cnt++;
            s->keyreq_next_ms = now + KEYREQ_INT_MS;
        }
        av_usleep(100 * 1000);
    }
    return NULL;
}

/* ---------------- AVIOContext 读回调 ---------------- */
int ffrdpsrc_avio_read_cb(void *opaque, uint8_t *buf, int size)
{
    FFRDPSRC *s = (FFRDPSRC*)opaque;
    int       n;

    pthread_mutex_lock(&s->lock);
    while (s->ring_curr == 0 && !(s->flags & FLAG_CLOSED)) pthread_cond_wait(&s->cond, &s->lock);
    n = s->ring_curr < size ? s->ring_curr : size;
    s->ring_head  = ringbuf_read((char*)s->ring_buff, s->ring_size, s->ring_head, (char*)buf, n);
    s->ring_curr -= n;
    pthread_mutex_unlock(&s->lock);
    if (n <= 0) return AVERROR_EOF;
    if (!s->io_ms) s->io_ms = ffrdpsrc_now_ms();
    s->io_reads++;
    s->io_bytes += n;
    return n;
}

/* ---------------- URL / open ---------------- */
#define FFRDP_P2P_SCHEME   "ffrdponffp2p://"
#define FFRDP_TCP_SCHEME   "ffrdpc://"  // libffrdp 要的库内 scheme，只作翻译目标、不对外
#define FFRDP_PLAIN_SCHEME "ffrdp://"   // 对外唯一接受的直连写法

static int is_p2p_url(const char *url)
{
    return url && strncmp(url, FFRDP_P2P_SCHEME, strlen(FFRDP_P2P_SCHEME)) == 0;
}

static int is_tcp_url(const char *url)
{
    // ffrdp:// 不与 ffrdponffp2p:// 前缀冲突（第 6 个字符 ':' vs 'o'）
    return url && strncmp(url, FFRDP_PLAIN_SCHEME, strlen(FFRDP_PLAIN_SCHEME)) == 0;
}

FFRDPSRC* ffrdpsrc_open(const char *url, int bufsize, const char *dtoken)
{
    FFRDPSRC *s;
    char      params[512];
    int       p2p, n;

    if (!url || bufsize < FFRDP_MIN_BUFF_SIZE) return NULL;
    p2p = is_p2p_url(url);
    if (!p2p && !is_tcp_url(url)) {
        av_log(NULL, AV_LOG_ERROR, "ffrdp: only ffrdponffp2p:// or ffrdp:// is supported: %s\n", url);
        return NULL;
    }
    s = (FFRDPSRC*)malloc(sizeof(FFRDPSRC) + (size_t)bufsize);
    if (!s) return NULL;

    memset(s, 0, sizeof(*s));
    s->conn      = -1;
    s->aenc      = 1;
    s->venc      = 0;
    s->frate     = 25;
    s->arate     = 16000;
    s->chnum     = 1;
    s->ring_buff = (uint8_t*)(s + 1);
    s->ring_size = bufsize;
    s->open_ms   = ffrdpsrc_now_ms();
    s->open_us   = av_gettime();
    s->pre_size  = bufsize / 2 < PRE_SDP_BYTES ? bufsize / 2 : PRE_SDP_BYTES;
    s->pre_buf   = (uint8_t*)malloc((size_t)s->pre_size);
    s->rx_buf    = (uint8_t*)malloc(RX_CAP);
    if (!s->pre_buf || !s->rx_buf) {
        av_log(NULL, AV_LOG_ERROR, "ffrdp: out of memory\n");
        free(s->pre_buf);
        free(s->rx_buf);
        free(s);
        return NULL;
    }
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init (&s->cond, NULL);

    /* 直连 ffrdp://：本端只会是收端，就地翻成库要的 ffrdpc://。
     * ffp2p 的业务载荷上限比以太网 MTU 小：mss 不钳住就是"链路通了、一个字节都过不去"。
     * 用户自己写了 mss: 就尊重。 */
    if (!p2p) {
        n = snprintf(params, sizeof(params), "%s%s", FFRDP_TCP_SCHEME, url + strlen(FFRDP_PLAIN_SCHEME));
    } else {
        n = snprintf(params, sizeof(params), "%s", url);
    }
    if (n < 0 || n >= (int)sizeof(params)) { av_log(NULL, AV_LOG_ERROR, "ffrdp: url too long\n"); goto fail; }
    if (p2p && !strstr(url, "mss:")) {
        n += snprintf(params + n, sizeof(params) - (size_t)n, ",mss:%d", FFRDP_P2P_MSS);
        if (n < 0 || n >= (int)sizeof(params)) { av_log(NULL, AV_LOG_ERROR, "ffrdp: url too long\n"); goto fail; }
    }

    av_log(NULL, AV_LOG_WARNING, "ffrdp: open url: %s\n", url);
    av_log(NULL, AV_LOG_WARNING, "ffrdp: params: %s, ring %d B\n", params, s->ring_size);

    s->ffrdp = ffrdp_init(params, ffrdp_on_event, s);
    if (!s->ffrdp) { av_log(NULL, AV_LOG_ERROR, "ffrdp_init failed: %s\n", params); goto fail; }

    if (!p2p) {
        // 直连（ffrdp://）：init 里就开始握手，没有 dtoken/i_state 这两步
        av_log(NULL, AV_LOG_WARNING, "ffrdp: tcp client, connecting\n");
    } else {
        if (dtoken && dtoken[0]) {
            if (ffrdp_set(s->ffrdp, "dtoken", (char*)dtoken) != 0) {
                av_log(NULL, AV_LOG_ERROR, "ffrdp: set dtoken failed\n");
                goto fail;
            }
            av_log(NULL, AV_LOG_WARNING, "ffrdp: p2p dtoken set\n");
        } else {
            av_log(NULL, AV_LOG_WARNING, "ffrdp: p2p 没有 dtoken（靠 URL 里的 local:<uuid> 建链）\n");
        }
        if (ffrdp_set(s->ffrdp, "i_state", "1") != 0) {
            av_log(NULL, AV_LOG_ERROR, "ffrdp: p2p start (i_state=1) failed\n");
            goto fail;
        }
        av_log(NULL, AV_LOG_WARNING, "ffrdp: p2p start, waiting for peer\n");
    }

    s->key_th_run = 1;
    if (pthread_create(&s->key_th, NULL, ffrdpsrc_key_thread, s) != 0) {
        s->key_th_run = 0;
        av_log(NULL, AV_LOG_ERROR, "ffrdp: create keyreq thread failed\n");
        goto fail;
    }
    return s;

fail:
    ffrdpsrc_close(&s);
    return NULL;
}

void ffrdpsrc_abort(FFRDPSRC *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->flags |= FLAG_CLOSED;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

void ffrdpsrc_close(FFRDPSRC **psrc)
{
    FFRDPSRC *s = psrc ? *psrc : NULL;
    if (!s) return;

    ffrdpsrc_abort(s);
    if (s->key_th_run) {
        s->key_th_run = 0;
        pthread_join(s->key_th, NULL);
    }
    av_log(NULL, AV_LOG_ERROR, "[exit] ffrdpsrc_close: ffrdp_exit begin\n");
    if (s->ffrdp) ffrdp_exit(s->ffrdp);
    av_log(NULL, AV_LOG_ERROR, "[exit] ffrdpsrc_close: ffrdp_exit done\n");
    if (s->muxer) s->muxer->exit(s->muxer);
    av_log(NULL, AV_LOG_ERROR, "[exit] ffrdpsrc_close: muxer exit done\n");

    pthread_cond_destroy (&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s->pre_buf);
    free(s->rx_buf);
    free(s);
    *psrc = NULL;
    av_log(NULL, AV_LOG_ERROR, "[exit] ffrdpsrc_close: done\n");
}

/* 首帧各段：墙钟时刻（HH:MM:SS.mmm，便于和摄像机日志对齐）+ 相对 open 的毫秒数 */
static const char* ffrdpsrc_lat_str(char *buf, int len, uint32_t t, uint32_t base, int64_t base_us)
{
    if (!t) { snprintf(buf, (size_t)len, "-"); return buf; }
    {
        int64_t    us = base_us + (int64_t)(t - base) * 1000;
        time_t     tt = (time_t)(us / 1000000);
        struct tm *lt = localtime(&tt);

        if (!lt) { snprintf(buf, (size_t)len, "+%ums", (unsigned)(t - base)); return buf; }
        snprintf(buf, (size_t)len, "%02d:%02d:%02d.%03d +%ums",
                 lt->tm_hour, lt->tm_min, lt->tm_sec, (int)((us / 1000) % 1000),
                 (unsigned)(t - base));
    }
    return buf;
}

void ffrdpsrc_dump(FFRDPSRC *src, int page, char *str, int len)
{
    char s1[32], s2[32], s3[32], s4[32], s5[32];

    (void)page;
    if (!src || !str || len <= 0) return;
    snprintf(str, (size_t)len,
             "ffrdp: a=%lld(%lld B) v=%lld(%lld B) drops=%lld io=%lld(%lld B)\n"
             "ffrdp rx: %lld frames (%lld B), ctrl %lld, keyreq tx %lld, ctrl tx %lld, bad %lld, disconn %lld\n"
             "ffrdp lat: sdp %s, key %s, io %s, dropped(no sdp) %u, pre-sdp flush %u\n"
             "ffrdp lat2: first vid %s, first I %s\n",
             (long long)src->a_frames, (long long)src->a_bytes,
             (long long)src->v_frames, (long long)src->v_bytes,
             (long long)src->drops, (long long)src->io_reads, (long long)src->io_bytes,
             (long long)src->rx_frames, (long long)src->rx_bytes, (long long)src->ctrl_rx,
             (long long)src->keyreq_tx, (long long)src->ctrl_tx, (long long)src->bad_frames, (long long)src->conn_lost,
             ffrdpsrc_lat_str(s1, sizeof(s1), src->sdp_ms, src->open_ms, src->open_us),
             ffrdpsrc_lat_str(s2, sizeof(s2), src->key_ms, src->open_ms, src->open_us),
             ffrdpsrc_lat_str(s3, sizeof(s3), src->io_ms , src->open_ms, src->open_us),
             src->key_drop_no_sdp, src->pre_sdp_frames,
             ffrdpsrc_lat_str(s4, sizeof(s4), src->first_vid_ms, src->open_ms, src->open_us),
             ffrdpsrc_lat_str(s5, sizeof(s5), src->first_i_ms  , src->open_ms, src->open_us));
}
