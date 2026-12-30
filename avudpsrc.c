#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifdef WIN32
#include <winsock2.h>   // 必须在 windows.h 之前
#include <ws2tcpip.h>
#include <iphlpapi.h>   // GetAdaptersAddresses
#include <ipifcons.h>   // IF_TYPE_SOFTWARE_LOOPBACK
#else
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>     // struct ifreq / SIOCGIFADDR
#endif

#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/time.h>
#include <ffhttpd/avmuxer.h>
#include <avudp/avudp.h>
#include "avudpsrc.h"

// 与发送端（ipcam-app 的 avudpsrv）的流序号约定
#define STREAM_AUDIO   0
#define STREAM_VIDEO   1
#define STREAM_META    2  // SDP

// SDP 之前最多攒多少视频帧 / 多少字节。字节上限还会再被环形缓冲的一半压一次（open 里算），
// 保证补进 muxer 时放得进环——撑爆环会触发 NEEDDROP，把后面活的帧一起丢掉。
#define PRE_SDP_FRAMES 64
#define PRE_SDP_BYTES  (192 * 1024)

struct AVUDPSRC {
    #define FLAG_CLOSED   (1 << 0)
    #define FLAG_SDPRDY   (1 << 1)
    #define FLAG_HDRRDY   (1 << 2)
    #define FLAG_NEEDDROP (1 << 3)
    uint32_t flags;
    void    *avudp;
    AVMUXER *muxer;

    // 以下全部来自 meta 流的 SDP（收到之前不建 muxer）
    int     aenc ;  // 0 = alaw, 1 = aac
    int     venc ;  // 0 = h264, 1 = h265
    int     frate;  // 视频帧率
    int     arate;  // 音频采样率
    int     chnum;  // 声道数
    char    mcast_if[32]; // 组播 join 的接口 IP，空 = 自动（有默认网关的那块网卡）
    char    dec_key [64]; // 载荷加密的预共享 key，空 = 不加密（必须和推送端 s_key 一致）
    uint8_t aac_info[2 ]; // aac info

    // 环形缓冲（大小由 URL 的 use_avio:<bytes> 决定，没给就用 RING_SIZE_DEF）
    uint8_t        *ring_buff;
    int             ring_size, ring_head, ring_tail, ring_curr;
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    uint32_t a_pts, v_pts;
    int64_t  a_frames, a_bytes, v_frames, v_bytes, drops, io_reads, io_bytes, ctrl_tx;

    // 首帧各段的到达时刻（ms，0 = 还没到）：open → sdp(meta) → 第一个关键帧进 muxer → avformat 读到首字节。
    // 出图慢的时候先看这三段，别在解码/渲染上瞎猜（dump 里打出来）。
    uint32_t open_ms, sdp_ms, key_ms, io_ms;
    int64_t  open_us;   // open 时刻的墙钟（us），把相对毫秒换算成 HH:MM:SS.mmm
    // 排"为什么 SDP 迟迟不到"用的两个原始到达时刻：第一个视频包、SDP 之前收到的第一个 I 帧。
    //   I 早于 sdp 很多 ⇒ 发端确实按要求出过 IDR，只是它的 SDP 丢了/晚了（收端问题）；
    //   I 和 sdp 同一时刻 ⇒ 发端在 SDP 之前根本没给过 IDR（发端问题，看摄像机日志）。
    uint32_t first_vid_ms, first_i_ms;
    uint32_t key_drop_no_sdp;   // 缓存溢出 / 放不下 ⇒ 这个 I 帧还是丢了，只能等下一个

    // SDP 之前的视频帧缓存（见 pre_cache_*）：meta 流的 SDP 一到就按到达顺序补进 muxer，
    // 省掉"丢一个 I 帧、再等摄像机的下一个 I 帧（GOP 多长等多久）"。
    // 不变式：缓存一定从某个关键帧开始、之后连续到底（P 帧的参考链完整）。
    uint8_t *pre_buf;           // 帧数据区（open 时单独 malloc，close 释放）
    int      pre_size, pre_used, pre_count;
    int      pre_lost;          // 溢出过 ⇒ 等下一个 I 帧再重新攒
    struct { int off, len, key; } pre_idx[PRE_SDP_FRAMES];
    uint32_t pre_sdp_frames;    // 从缓存补进 muxer 的帧数（dump 用）
};

static uint32_t avudpsrc_now_ms(void)
{
    return (uint32_t)(av_gettime_relative() / 1000);
}

// 定义在文件末尾（dump 用）；收帧回调里也要用它打墙钟，所以先声明
static const char* avudpsrc_lat_str(char *buf, int len, uint32_t t, uint32_t base, int64_t base_us);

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

/* ---------------- muxer 输出回调 ---------------- */
static void muxer_callback(void *cbctx, int cmd, uint8_t *buf, int len)
{
    AVUDPSRC *s = (AVUDPSRC*)cbctx;
    switch (cmd) {
    case AVMUXER_CMD_CHECK_BUF:
        if (s->ring_size - s->ring_curr < len) { s->flags |= FLAG_NEEDDROP; break; }
        int key = (long)buf;
        if (key) s->flags &= ~FLAG_NEEDDROP;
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

/* ---------------- SDP 之前的视频帧缓存 ----------------
 * 发端是"先 meta(SDP) 再 I 帧"，但两个流是各自独立跑的 UDP，顺序不保证：I 帧比 SDP 先到
 * 时还没有 muxer，以前只能丢掉，然后干等摄像机的下一个 I 帧（GOP 多长等多久）——这是
 * "出图慢"最典型的一段。现在先把视频帧攒起来，SDP 一到就按到达顺序补进 muxer，首帧不用再等。
 *
 * 不变式（破坏就会花屏）：
 *   · 缓存一定从某个关键帧开始，之后再连续攒（P 帧没有参考帧，单独攒着也解不出来）；
 *   · 一旦放不下就整段作废，等下一个 I 帧重新开始（pre_lost=1，期间的 P 帧不再进缓存）；
 *   · 字节上限不超过环形缓冲的一半，补进 muxer 时不会把环撑爆而触发 NEEDDROP
 *     （那会把后面活的帧一起丢掉，反而更糟）。
 */
static void video_feed(AVUDPSRC *s, uint8_t *buf, int len, int key)
{
    s->v_frames++; s->v_bytes += len;
    s->v_pts = 1000 * s->v_frames / s->frate;
    if (!(s->flags & FLAG_HDRRDY)) {
        if (!key) return;  // 没有 IDR 之前不建头，P 帧留着也没用
        s->muxer->video (s->muxer, buf, len, key, s->v_pts);  // 预喂：只为抓 SPS/PPS
        s->muxer->header(s->muxer, "all");
        s->flags |= FLAG_HDRRDY;
    }
    if (key && !s->key_ms) s->key_ms = avudpsrc_now_ms();
    s->muxer->video(s->muxer, buf, len, key, s->v_pts);
}

// 返回 0 = 已缓存；-1 = 放不下（调用方按"整段作废"处理）
static int pre_cache_add(AVUDPSRC *s, uint8_t *buf, int len, int key)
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

static void pre_cache_flush(AVUDPSRC *s)
{
    int i, freeb;
    if (!s->muxer) return;
    for (i = 0; i < s->pre_count; i++) {
        int len = s->pre_idx[i].len;
        pthread_mutex_lock(&s->lock);
        freeb = s->ring_size - s->ring_curr;
        pthread_mutex_unlock(&s->lock);
        if (freeb < len) break;  // 环里放不下就停：少补几帧，总比撑爆环把活的帧一起丢好
        video_feed(s, s->pre_buf + s->pre_idx[i].off, len, s->pre_idx[i].key);
    }
    s->pre_sdp_frames = (uint32_t)i;
    s->pre_count = s->pre_used = 0;
    s->pre_lost  = 0;
}

// SDP 只关心几行：视频 rtpmap（H264/H265）、a=framerate、音频 rtpmap（MPEG4-GENERIC/PCMA 的 rate/ch）
static void sdp_parse(AVUDPSRC *s, const char *sdp, int len)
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
    av_log(NULL, AV_LOG_INFO, "avudp: sdp: %s/%s, %dfps, %dHz x%d, aac: 0x%02x%02x\n",
           s->venc ? "h265" : "h264", s->aenc ? "aac" : "alaw", s->frate, s->arate, s->chnum, s->aac_info[0], s->aac_info[1]);
}

/* 首帧取证：把"第一条视频包"和"第一个 I 帧"各记一次，**不管 SDP 到没到**。
 * 原来只在"SDP 还没到"那条分支里记，于是 SDP 先到的轮次 dump 里两项都是 "-" ——
 * 而首帧优化最想看的恰恰是那些轮次（SDP 跟着 I 帧一起来）。 */
static void mark_first(AVUDPSRC *s, int key, int len)
{
    char t1[32];
    if (!s->first_vid_ms) {
        s->first_vid_ms = avudpsrc_now_ms();
        // 墙钟时刻打出来：和摄像机日志（有毫秒时间戳）逐条对齐，才看得出 IDR 是"没发"
        // 还是"发了没到"。只打一次。
        av_log(NULL, AV_LOG_WARNING, "avudp: first video packet at %s (%d B)%s\n",
               avudpsrc_lat_str(t1, sizeof(t1), s->first_vid_ms, s->open_ms, s->open_us), len,
               s->muxer ? "" : ", still waiting SDP");
    }
    if (key && !s->first_i_ms) {
        s->first_i_ms = avudpsrc_now_ms();
        av_log(NULL, AV_LOG_WARNING, "avudp: first I frame at %s (%d B)%s\n",
               avudpsrc_lat_str(t1, sizeof(t1), s->first_i_ms, s->open_ms, s->open_us), len,
               s->muxer ? "" : ", still waiting SDP");
    }
}

/* ---------------- avudp 收帧回调（lowlevel 线程，不能阻塞） ---------------- */
static long avudp_frame(void *cbctx, int type, const void *evp)
{
    AVUDPSRC     *s  = (AVUDPSRC*)cbctx;
    AVUDP_PACKET *ev = (AVUDP_PACKET*)evp;

    if (type != AVUDP_CALLBACK_PACKET) return 0;
    if (!s || !ev || !ev->packet_buf || ev->packet_len <= 0) return 0;

    uint8_t *buf = (uint8_t*)ev->packet_buf;
    int      len = ev->packet_len;

    if (ev->stream == STREAM_VIDEO) mark_first(s, ev->packet_type == AVUDP_PKT_KEY, len);

    if (ev->stream == STREAM_META) {
        if (!(s->flags & FLAG_SDPRDY)) {
            s->flags |= FLAG_SDPRDY;
            s->sdp_ms = avudpsrc_now_ms();
            sdp_parse(s, (const char*)buf, len);
            if (!s->muxer) s->muxer = flvmuxer_init(s->aenc, s->aac_info, s->venc, s->frate, muxer_callback, s);
            // SDP 之前先到的视频帧：muxer 建好就立刻补进去（第一帧一定是 I 帧，见 pre_cache_*）
            pre_cache_flush(s);
        }
    } else if (ev->stream == STREAM_AUDIO && s->muxer) {
        s->a_frames++; s->a_bytes += len;
        if (s->aenc) s->a_pts = 1000 * s->a_frames * 1024 / s->arate;
        else         s->a_pts = 1000 * s->a_bytes / (sizeof(int16_t) * s->chnum) / s->arate;
        s->muxer->audio(s->muxer, buf, len, 0, s->a_pts);
    } else if (ev->stream == STREAM_VIDEO && s->muxer) {
        video_feed(s, buf, len, ev->packet_type == AVUDP_PKT_KEY);
    } else if (ev->stream == STREAM_VIDEO) {
        // 还没有 SDP/muxer：先攒着（见 pre_cache_*），别再丢一个 I 帧等下一个 GOP。
        // 来了新 I 帧就从头攒（旧的 P 帧引用链已经断了）；溢出则整段作废、等下一个 I 帧。
        int key = (ev->packet_type == AVUDP_PKT_KEY);
        if (key) {
            s->pre_count = s->pre_used = 0;
            s->pre_lost  = 0;
            if (pre_cache_add(s, buf, len, 1) != 0) {
                s->pre_lost = 1;   // 这帧本身都放不下（或没分到内存）⇒ 还是得等下一个
                s->key_drop_no_sdp++;
                if (s->key_drop_no_sdp == 1)
                    av_log(NULL, AV_LOG_WARNING, "avudp: pre-SDP cache too small for a %d B I frame, "
                           "dropped, wait next\n", len);
            }
        } else if (s->pre_count > 0 && !s->pre_lost) {
            if (pre_cache_add(s, buf, len, 0) != 0) {
                // P 帧放不下：整段作废（留着会缺参考帧），等下一个 I 帧
                s->pre_count = s->pre_used = 0;
                s->pre_lost  = 1;
            }
        }
    }

    // resync apts & vpts
    if      ((int32_t)s->a_pts - (int32_t)s->v_pts >  1000) { s->v_pts = s->a_pts; s->v_frames = s->v_pts * s->frate / 1000; }
    else if ((int32_t)s->a_pts - (int32_t)s->v_pts < -1000) {
        s->a_pts = s->v_pts;
        if (s->aenc) s->a_frames = s->a_pts * s->arate / 1000 / 1024;
        else         s->a_bytes  = s->a_pts * s->arate / 1000 * (sizeof(int16_t) * s->chnum);
    }
    return 0;
}

/* ---------------- AVIOContext 读回调 ---------------- */
int avudpsrc_avio_read_cb(void *opaque, uint8_t *buf, int size)
{
    AVUDPSRC *s = (AVUDPSRC*)opaque;
    int       n;
    pthread_mutex_lock(&s->lock);
    while (s->ring_curr == 0 && !(s->flags & FLAG_CLOSED)) pthread_cond_wait(&s->cond, &s->lock);
    n = s->ring_curr < size ? s->ring_curr : size;
    s->ring_head  = ringbuf_read((char*)s->ring_buff, s->ring_size, s->ring_head, (char*)buf, n);
    s->ring_curr -= n;
    pthread_mutex_unlock(&s->lock);
    if (n <= 0) return AVERROR_EOF;
    if (!s->io_ms) s->io_ms = avudpsrc_now_ms();  // avformat 第一次读到字节（muxer 已写头）
    s->io_reads++;
    s->io_bytes += n;
    return n;
}

/* ---------------- URL 解析 ---------------- */
static int is_mcast(const char *ip)
{
    int a = atoi(ip);
    return a >= 224 && a <= 239;
}

/* ---------- 本机出口 IP（组播 join 用） ---------- */
static int avudpsrc_ip_usable(uint32_t ip_hostorder)
{
    uint8_t a = (uint8_t)(ip_hostorder >> 24);
    uint8_t b = (uint8_t)(ip_hostorder >> 16);

    if (ip_hostorder == 0   ) return 0;
    if (a == 0 || a == 127  ) return 0;
    if (a == 169 && b == 254) return 0;
    return 1;
}

/* ---------- 组播 join 的出口网卡 ----------
 * 让内核自己算：UDP socket connect 到组播地址只做一次路由查询（不发包），
 * getsockname 拿到的就是内核给这个组选的出口地址。
 *
 * 不能再用"有默认网关的那块网卡"去猜 —— 多网卡机器上（VPN / 隧道 / WSL 镜像网卡等）
 * 组播的出口常常不是默认网关那块，join 错了就一帧都收不到（实测：发端在 optun
 * 10.2.3.15 上回环，收端硬 join 到 WLAN 192.168.12.197，delivered=0）。
 * 返回 0 = 成功，点分 IP 写进 ip。
 */
static int avudpsrc_mcast_if(const char *group, int port, char *ip, int len)
{
    struct sockaddr_in dst, loc;
    socklen_t          llen = sizeof(loc);
    int                r;

#ifdef WIN32
    SOCKET fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET) return -1;
#else
    int    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
#endif
    ip[0] = '\0';
    memset(&dst, 0, sizeof(dst));
    memset(&loc, 0, sizeof(loc));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons((unsigned short)(port > 0 ? port : 9));
    dst.sin_addr.s_addr = inet_addr(group);

    r = connect(fd, (struct sockaddr*)&dst, sizeof(dst));
    if (r == 0 && getsockname(fd, (struct sockaddr*)&loc, &llen) == 0
        && loc.sin_family == AF_INET && avudpsrc_ip_usable(ntohl(loc.sin_addr.s_addr))) {
        snprintf(ip, (size_t)len, "%s", inet_ntoa(loc.sin_addr));
    }
#ifdef WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    return ip[0] ? 0 : -1;
}

/* 兜底：连选路都查不出来时，退化成"有默认网关的那块网卡" */
static int avudpsrc_local_ip(char *ip, int len)
{
    if (!ip || len < 8) return -1;
    ip[0] = '\0';

#ifdef WIN32
    {
        ULONG                 size = 16 * 1024;
        IP_ADAPTER_ADDRESSES *list = (IP_ADAPTER_ADDRESSES*)malloc(size);
        IP_ADAPTER_ADDRESSES *ad;
        char                  fallback[32] = "";
        int                   ret = -1;

        if (!list) return -1;
        if (GetAdaptersAddresses(AF_INET,
                                 GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                 GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
                                 NULL, list, &size) != NO_ERROR) {
            free(list);
            return -1;
        }
        for (ad = list; ad && ret != 0; ad = ad->Next) {
            IP_ADAPTER_UNICAST_ADDRESS *ua;
            if (ad->OperStatus != IfOperStatusUp) continue;
            if (ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (ua = ad->FirstUnicastAddress; ua; ua = ua->Next) {
                struct sockaddr_in *sin = (struct sockaddr_in*)ua->Address.lpSockaddr;
                char                tmp[32];
                if (!sin || sin->sin_family != AF_INET) continue;
                if (!avudpsrc_ip_usable(ntohl(sin->sin_addr.s_addr))) continue;
                snprintf(tmp, sizeof(tmp), "%s", inet_ntoa(sin->sin_addr));
                if (ad->FirstGatewayAddress) {  // 有默认网关的那块：就用它
                    snprintf(ip, (size_t)len, "%s", tmp);
                    ret = 0;
                    break;
                }
                if (!fallback[0]) snprintf(fallback, sizeof(fallback), "%s", tmp);
            }
        }
        free(list);
        if (ret != 0 && fallback[0]) { snprintf(ip, (size_t)len, "%s", fallback); ret = 0; }
        return ret;
    }
#else
    {
        FILE         *fp;
        char          line[256];
        char          defif[IFNAMSIZ] = "", upif[IFNAMSIZ] = "";
        unsigned long best_metric = ~0UL;
        struct ifreq  ifr;
        int           fd, ret = -1;

        fp = fopen("/proc/net/route", "r");
        if (!fp) return -1;
        if (!fgets(line, sizeof(line), fp)) { fclose(fp); return -1; }  // 跳过表头
        while (fgets(line, sizeof(line), fp)) {
            char          dev[IFNAMSIZ];
            unsigned long dest, gw, flags, mask, metric = 0;
            int           refcnt, use, mtu, window, irtt;

            if (sscanf(line, "%15s %lx %lx %lx %d %d %lu %lx %d %d %d",
                       dev, &dest, &gw, &flags, &refcnt, &use, &metric,
                       &mask, &mtu, &window, &irtt) < 8) continue;
            if (dest != 0 || !(flags & 0x1)) continue;  // 只看 up 的默认路由
            if (!upif[0]) snprintf(upif, sizeof(upif), "%s", dev);
            if ((flags & 0x2) && gw != 0 && metric < best_metric) {  // RTF_GATEWAY
                snprintf(defif, sizeof(defif), "%s", dev);
                best_metric = metric;
            }
        }
        fclose(fp);
        if (!defif[0]) snprintf(defif, sizeof(defif), "%s", upif);
        if (!defif[0]) return -1;

        fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return -1;
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", defif);
        if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            struct sockaddr_in *sin = (struct sockaddr_in*)&ifr.ifr_addr;
            if (avudpsrc_ip_usable(ntohl(sin->sin_addr.s_addr))) {
                snprintf(ip, (size_t)len, "%s", inet_ntoa(sin->sin_addr));
                ret = 0;
            }
        }
        close(fd);
        return ret;
    }
#endif
}

// p2p（avudp on ffp2p）：URL 里没有 ip:port，整条交给 avudp（local/remote/server 由 URL 给），
// 本文件只补流参数。地址是 ffp2p 打洞成功后注入的，mcast_if / bind 都不适用。
//   avudponffp2p://<信令主机>              本端是发端（server）
//   avudponffp2p://<对端 uuid>@<信令主机>  本端是收端（client），@ 前是要连的摄像机
#define P2P_SCHEME     "avudponffp2p://"
#define P2P_SCHEME_LEN 15

static int is_p2p_url(const char *url)
{
    if (!url) return 0;
    return strncmp(url, P2P_SCHEME, P2P_SCHEME_LEN) == 0;
}

// 把 URL 里切出来的 token 拷进目标缓冲。token 最长 255 B，而目标有 32 / 64 字节的
// （mcast_if / dec_key / host），snprintf("%s") 会被 -Wformat-truncation 判死 ——
// 用 "%.*s" 显式给出上界，语义也正是"按目标长度截断"。
static void copy_token(char *dst, int dlen, const char *src)
{
    if (!dst || dlen <= 0) return;
    snprintf(dst, (size_t)dlen, "%.*s", dlen - 1, src ? src : "");
}

// URL 只给"怎么连"：host:port、mcast_if、key。
// 编解码/帧率/采样率/声道全部来自 meta 流的 SDP；环形缓冲大小由 avudpsrc_open() 的参数给。
static int parse_url(const char *url, char *host, int hlen, int *port,
                     char *mcast_if, int mlen, char *key, int klen)
{
    char  buf[256], *p, *save = NULL, *tok;
    int   host_set = 0;

    snprintf(buf, sizeof(buf), "%s", url);
    p = buf;
    if (strncmp(p, "avudp://", 8) == 0) p += 8;

    host[0]     = '\0';
    *port       = 0;
    mcast_if[0] = '\0';
    key[0]      = '\0';
    for (tok = p; tok && *tok; tok = save) {
        char *val = NULL;

        save = strchr(tok, ',');
        if (save) *save++ = '\0';
        // 先认关键字 token，再认 <host>:<port>，否则 "mcast_if:1.2.3.4" / "key:xxx" 会被当成 host
        if (strncmp(tok, "mcast_if:", 9) == 0) {
            copy_token(mcast_if, mlen, tok + 9);
            continue;
        }
        if (strncmp(tok, "key:", 4) == 0) {
            copy_token(key, klen, tok + 4);
            continue;
        }
        if ((val = strchr(tok, ':')) != NULL && !host_set) {
            *val++ = '\0';
            copy_token(host, hlen, tok);
            *port = atoi(val);
            host_set = 1;
            continue;
        }
    }
    if (*port <= 0 || *port > 65535) return -1;
    return 0;
}

/* ---------------- open / close ---------------- */
AVUDPSRC* avudpsrc_open(const char *url, int bufsize, const char *dtoken)
{
    AVUDPSRC *s;
    char      host[64], params[256];
    int       port = 0, off, p2p;
    if (!url || bufsize < AVUDP_MIN_BUFF_SIZE) return NULL;
    p2p = is_p2p_url(url);
    s = (AVUDPSRC*)malloc(sizeof(AVUDPSRC) + bufsize);
    if (!s) return NULL;

    // 编解码/帧率/采样率/声道等 SDP 到了才有真实值，这里只是让字段有初值
    memset(s, 0, sizeof(*s));
    s->aenc      = 1;
    s->venc      = 0;
    s->frate     = 25;
    s->arate     = 16000;
    s->chnum     = 1;
    s->ring_buff = (uint8_t*)(s + 1);
    s->ring_size = bufsize;
    s->open_ms   = avudpsrc_now_ms();  // 首帧计时的起点
    s->open_us   = av_gettime();       // 墙钟起点（只用于把相对时间打印成时分秒）
    // SDP 之前的视频帧缓存：字节上限压到环形缓冲的一半，保证补进 muxer 时放得进环
    s->pre_size  = bufsize / 2 < PRE_SDP_BYTES ? bufsize / 2 : PRE_SDP_BYTES;
    s->pre_buf   = (uint8_t*)malloc((size_t)s->pre_size);
    if (!s->pre_buf) s->pre_size = 0;  // 没分到内存就退回"丢帧等下一个 I 帧"
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init (&s->cond, NULL);

    if (p2p) {
        // p2p：整条 URL 原样交给 avudp（它是 avudp 的参数串，不是 ip:port）
        // 启动期"要 IDR"的默认配置是 keyreq_delay 200 / keyreq_int 400 / keyreq_tries 3，
        // 到期时刻从 avudp_init 起算 ⇒ p2p 的 dest 一出现（往往只是 relay 腿 READY、真实通路还没有）
        // 这三次就瞬间全发完，之后不再重试。于是发端那次 IDR 打在空路上，收端只能等摄像机
        // 自然 I 帧（GOP 2~4s）—— 首帧慢的主因。这里改成"每 600ms 要一次，最多 18s，拿到关键帧就停"：
        // 真实通路一通，下一条 REQ 就能把 IDR 要回来。URL 里显式写了 keyreq_* 就尊重用户配置。
        int n = snprintf(params, sizeof(params), "%s,stream0:aac,stream1:h264,stream2:meta%s%s", url,
                         strstr(url, "keyreq_") ? "" : ",keyreq_delay:0,keyreq_int:600,keyreq_tries:30",
                         // 重组槽默认只有 2 个（avudp reasm 上限 16）：p2p 刚通时一次 40KB 的 I 帧
                         // 就是 40 个分片，和音频帧交错进来很容易把槽占满 ⇒ 整帧被 evict（日志里
                         // wait_key ... reason=evict），只能等下一个 I 帧（GOP 1.3~3s）。给 8 个槽。
                         strstr(url, "reasm:")   ? "" : ",reasm:8");
        if (n < 0 || n >= (int)sizeof(params)) {
            av_log(NULL, AV_LOG_ERROR, "avudp: p2p url too long");
            goto fail;
        }
        goto do_init;
    }

    if (parse_url(url, host, sizeof(host), &port, s->mcast_if, sizeof(s->mcast_if), s->dec_key, sizeof(s->dec_key)) != 0) {
        av_log(NULL, AV_LOG_ERROR, "bad url: %s", url); goto fail;
    }

    // 组播：绑组地址，avudp 的 url_parse 会自动 join；单播：只听端口（绑 0.0.0.0）
    if (host[0] && is_mcast(host)) {
        // join 网卡：URL 里没写 mcast_if 就按内核选路结果挑（和发端默认行为一致）；
        // 选路查不出来才退化成"有默认网关的那块"。猜错网卡的表现是一帧都收不到。
        if (!s->mcast_if[0] && avudpsrc_mcast_if(host, port, s->mcast_if, sizeof(s->mcast_if)) != 0) {
            if (avudpsrc_local_ip(s->mcast_if, sizeof(s->mcast_if)) != 0) s->mcast_if[0] = '\0';
            av_log(NULL, AV_LOG_WARNING, "avudp: no route to %s, multicast if fallback: %s\n",
                   host, s->mcast_if[0] ? s->mcast_if : "(system default)");
        }
        off = snprintf(params, sizeof(params), "avudpc://%s:%d,stream0:aac,stream1:h264,stream2:meta", host, port);
        if (s->mcast_if[0] && off > 0 && off < (int)sizeof(params)) {
            int n = snprintf(params + off, (size_t)(sizeof(params) - (size_t)off), ",mcast_if:%s", s->mcast_if);
            if (n > 0) off += n;
            av_log(NULL, AV_LOG_INFO, "avudp: join multicast on if %s\n", s->mcast_if);
        }
        // 载荷加密：两端 key 一致才解得开（avudp §18）
        if (s->dec_key[0] && off > 0 && off < (int)sizeof(params)) {
            snprintf(params + off, (size_t)(sizeof(params) - (size_t)off), ",key:%s", s->dec_key);
        }
    } else {
        // 单播 = client：连到摄像机（server）的 ip:port，自己不绑固定端口。
        // 只给端口（":9510"）会被 avudp 当成"只监听"的收端 —— 它不发 KEEP，server 就
        // 永远不知道往哪送，表现就是"连上了但一帧都没有"。
        int off = (host[0] && strcmp(host, "0.0.0.0") != 0)
                ? snprintf(params, sizeof(params), "avudpc://%s:%d,stream0:aac,stream1:h264,stream2:meta", host, port)
                : snprintf(params, sizeof(params), "avudpc://:%d,stream0:aac,stream1:h264,stream2:meta", port);
        if (!host[0] || strcmp(host, "0.0.0.0") == 0) {
            // avudp 把 "avudpc://:port" 解释成 GROUP_RX（只监听、不发 KEEP），
            // 服务端单播要等客户端首包/KEEP 才建会话，所以这种写法收不到单播推流。
            // 注意：日志必须纯 ASCII —— Windows 控制台是 GBK 代码页，源码是 UTF-8，
            // 直接打中文会变乱码（没有做 UTF-8 -> ACP 转换）。
            av_log(NULL, AV_LOG_WARNING, "avudp: port only (%d), treated as group-rx (no KEEP), "
                   "use <server-ip>:%d to receive unicast\n", port, port);
        }
        if (s->dec_key[0] && off > 0 && off < (int)sizeof(params)) {
            snprintf(params + off, (size_t)(sizeof(params) - (size_t)off), ",key:%s", s->dec_key);
        }
    }

do_init:
    // 这几条用 WARNING 而不是 INFO：player_init 把 av_log 级别压到了 AV_LOG_WARNING，
    // 打 INFO 在播放器里一条都看不到（排查"打开后没画面"时最需要的就是这几行）。
    av_log(NULL, AV_LOG_WARNING, "avudp: open url: %s\n", url);
    av_log(NULL, AV_LOG_WARNING, "avudp: params: %s, ring %d B\n", params, s->ring_size);

    s->avudp = avudp_init(params, avudp_frame, s);
    if (!s->avudp) {
        av_log(NULL, AV_LOG_ERROR, "avudp_init failed: %s", params);
        goto fail;
    }
    // p2p 两段式：init 只创建、不建链 ⇒ 凭证先 set，再用 i_state 1 起链（否则无凭证连一次 → 1002）。
    if (p2p) {
        if (dtoken && dtoken[0]) {
            if (avudp_set(s->avudp, "dtoken", (char*)dtoken) != 0) {
                av_log(NULL, AV_LOG_ERROR, "avudp: p2p set dtoken failed\n");
                goto fail;
            }
            av_log(NULL, AV_LOG_WARNING, "avudp: p2p dtoken set\n");
        } else {
            av_log(NULL, AV_LOG_WARNING, "avudp: p2p 没有 dtoken（靠 URL 里的 local:<uuid> 建链）\n");
        }
        if (avudp_set(s->avudp, "i_state", "1") != 0) {
            av_log(NULL, AV_LOG_ERROR, "avudp: p2p start (i_state=1) failed\n");
            goto fail;
        }
        av_log(NULL, AV_LOG_WARNING, "avudp: p2p start, waiting for peer\n");
    }
    // 注意：mux 不在这里开。要等 meta 流的 SDP（SDP 之前先到的视频帧由 pre_cache_* 攒着），
    // 否则 flvmuxer 第一次 video() 收到的是 P 帧，写不出 avcC 序列头。
    return s;

fail:
    av_log(NULL, AV_LOG_ERROR, "avudpsrc_open failed !\n");
    avudpsrc_close(&s);
    return NULL;
}

int avudpsrc_send_ctrl(AVUDPSRC *s, const void *payload, int len)
{
    void *avudp;

    if (!s || !payload || len < 1 || len > 64) return -1;
    pthread_mutex_lock(&s->lock);
    avudp = (s->flags & FLAG_CLOSED) ? NULL : s->avudp;
    pthread_mutex_unlock(&s->lock);
    if (!avudp) return -1;
    if (avudp_send(avudp, STREAM_META, 0, (void*)payload, len) != 0) return -1;
    s->ctrl_tx++;
    return 0;
}

void avudpsrc_abort(AVUDPSRC *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->flags |= FLAG_CLOSED;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

void avudpsrc_close(AVUDPSRC **psrc)
{
    AVUDPSRC *s = psrc ? *psrc : NULL;
    if (!s) return;

    avudpsrc_abort(s);
    if (s->avudp) avudp_exit(s->avudp);
    if (s->muxer) s->muxer->exit(s->muxer);

    pthread_cond_destroy (&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s->pre_buf);
    free(s); *psrc = NULL;
}

// 首帧各段：墙钟时刻（HH:MM:SS.mmm，便于和摄像机 logcat 对齐）+ 相对 open 的毫秒数。
// 还没到就写 "-"（value 是绝对时刻，0 = 没有）。
static const char* avudpsrc_lat_str(char *buf, int len, uint32_t t, uint32_t base, int64_t base_us)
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

void avudpsrc_dump(AVUDPSRC *src, int page, char *str, int len)
{
    char s1[32], s2[32], s3[32], s4[32], s5[32];
    int  off;
    if (!src || !str || len <= 0) return;
    off = snprintf(str, (size_t)len,
             "avudp: a=%lld(%lld B) v=%lld(%lld B) drops=%lld io=%lld(%lld B) ctrl tx=%lld\n"
             "avudp lat: sdp %s, key %s, io %s, dropped(no sdp) %u, pre-sdp flush %u\n"
             "avudp lat2: first vid %s, first I %s\n",
             (long long)src->a_frames, (long long)src->a_bytes,
             (long long)src->v_frames, (long long)src->v_bytes,
             (long long)src->drops, (long long)src->io_reads, (long long)src->io_bytes,
             (long long)src->ctrl_tx,
             avudpsrc_lat_str(s1, sizeof(s1), src->sdp_ms, src->open_ms, src->open_us),
             avudpsrc_lat_str(s2, sizeof(s2), src->key_ms, src->open_ms, src->open_us),
             avudpsrc_lat_str(s3, sizeof(s3), src->io_ms , src->open_ms, src->open_us),
             src->key_drop_no_sdp, src->pre_sdp_frames,
             avudpsrc_lat_str(s4, sizeof(s4), src->first_vid_ms, src->open_ms, src->open_us),
             avudpsrc_lat_str(s5, sizeof(s5), src->first_i_ms  , src->open_ms, src->open_us));
    if (off < 0) return;
    if (off >= len) return; // snprintf 返回的是"本可以写多长"，可能已经超了
    // avudp 自己的统计接在后面：keyreq tx/rx 与 keep tx/rx/ack 是判断
    // "IDR 请求/心跳到底有没有到对端"的唯一直接证据（链路单向丢包时二者会分叉）。
    if (src->avudp)
        avudp_dump_buffer(src->avudp, str + off, len - off, 1);
}
