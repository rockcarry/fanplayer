// avudp 拉流源：avudp 收帧 → flv muxer → 环形缓冲 → AVIOContext → avformat_open_input
//
// 为什么绕一圈 FLV：avudp 只是传输层（裸 ES、不带时间戳），libavformat 需要一个"容器 +
// 时间戳"才能把 H264/H265 + AAC/G711A 解出来。ipcam 侧 avhttpd 输出的就是 FLV，
// 这里用的 flvmuxer 也正是它那套。其行为已用反汇编（libffhttpd.a:flvmuxer.o）确认：
//   · audio()/video() 的第一个参数是 muxer 句柄本身；pts 单位 = ms（FLV 24+8 位时间戳）
//   · AAC 的 ADTS 头由 muxer 自己剥（带头喂即可），aacinfo 必须在 init 时给
//   · header() 写 FLV 文件头 + AAC sequence header + AVC sequence header(avcC)，
//     而 avcC 只能从"已经通过 video() 抓到的 SPS/PPS"生成：sps/pps 长度为 0 时
//     header() 直接返回、不写 avcC（反汇编 flvmuxer.o:+0x269）。所以 header()
//     必须在喂过带 SPS/PPS 的关键帧之后调，见 mux_open()。
//
// 参数（编解码/帧率/采样率/声道）不再从 URL 猜：发送端（ipcam-app 的 avudpsrv）
// 在每条流的 stream2（meta）里随每个 I 帧发一份 SDP，这里收到后解析并初始化 muxer。
// 时间戳按 SDP 保证的帧率/采样率推算（avudp 包内没有 ts）：
//   视频 = 帧序号 × 1000/frate；音频 = 累计样本数（AAC 1024 样本/帧，G711A 1 字节/样本）
// 注意 flvmuxer 落 FLV tag 时会把时间戳搞成 pts & 0xFF00（256ms 粒度），
// mux_callback() 里会把这些 tag 的时间戳改回真实值，理由见那里的注释。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef WIN32
#include <winsock2.h>      // 必须在 windows.h 之前
#include <ws2tcpip.h>
#include <iphlpapi.h>      // GetAdaptersAddresses
#include <ipifcons.h>      // IF_TYPE_SOFTWARE_LOOPBACK
#else
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>        // struct ifreq / SIOCGIFADDR
#endif

#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/time.h>
#include <pthread.h>

#include <avudp/avudp.h>
#include <ffhttpd/avmuxer.h>

#include "avudpsrc.h"

#define RING_SIZE_DEF  (2 * 1024 * 1024)   // 环形缓冲默认 2MB，URL 里 use_avio:<bytes> 可改
#define RING_SIZE_MIN  (64 * 1024)         // 下限：再小就没有抗抖动的意义了
#define RING_WAIT_MS   200                 // 满时最多等读者 200ms，别把 avudp 线程卡死
#define IO_BUF_SIZE    (64 * 1024)         // avio 的内部缓冲

// 与发送端（ipcam-app 的 avudpsrv）的流序号约定
#define STREAM_AUDIO   0
#define STREAM_VIDEO   1
#define STREAM_META    2                   // SDP

struct AVUDPSRC {
    void        *avudp;
    AVMUXER     *muxer;
    AVIOContext *pb;

    // 以下全部来自 meta 流的 SDP（收到之前不建 muxer）
    int  aenc;        // 0 = alaw, 1 = aac
    int  venc;        // 0 = h264, 1 = h265
    int  frate;       // 视频帧率
    int  arate;       // 音频采样率
    int  ach;         // 声道数
    int  timeout_ms;  // 多久没数据判流断（默认 10s）
    char mcast_if[32];// 组播 join 的接口 IP，空 = 自动（有默认网关的那块网卡）

    uint8_t  aacinfo[2];
    int      sdp_ready;  // 收到过 SDP
    int      mux_ready;
    char     msg[128];

    // 环形缓冲（大小由 URL 的 use_avio:<bytes> 决定，没给就用 RING_SIZE_DEF）
    uint8_t        *ring;
    int             ring_size;
    int             rpos, wpos, rlen;
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    // 时间戳：视频按帧率累加（ms），音频按采样率累加（us）
    int64_t v_pts;
    int64_t a_pts_us;

    int     closed;
    int     err;

    // 统计
    unsigned long v_frames, a_frames, v_bytes, a_bytes, drops, io_reads, io_bytes, v_keys;

    // 开 mux 的时机：SDP 到手 + 第一个关键帧（它带 SPS/PPS）。
    // 否则 flvmuxer 第一次 video() 看到的是 P 帧、写不出 avcC，整条 FLV 都没有序列头。
    int     have_key;

    // 首个关键帧的副本：flvmuxer 的 avcC 只在 header() 里写，而且要有已缓存的
    // SPS/PPS 才写。起 muxer 时先把这帧预喂一遍 video() 抓 SPS/PPS，再调 header()，
    // 否则整条 FLV 没有视频序列头（表现为播放器有声音、没图像）。
    uint8_t *keybuf;
    int      keylen;
    int      priming;  // 1 = 预热中，muxer 的输出全部丢弃、不进 ring

    // 时间戳修正：flvmuxer 写 FLV tag 时间戳有 bug（只保留 pts 的 bit8~15，
    // 即 256ms 粒度），这里在回调里把 tag header 的时间戳改回真实 ms 值。
    // ts_seq 记录本次 video()/audio() 调用里第几个 WRITE_BUF chunk：
    // 0 = 4 字节 prevTagSize，1 = 11 字节 tag header（时间戳就在这个里）。
    int      ts_seq;
    uint32_t tag_pts;
};

/* ---------------- 日志 ----------------
 * 统一走 ffmpeg 的 av_log（级别/输出去向由宿主决定，fanplayer 里是 av_log_set_level +
 * av_log_set_callback）。只打关键事件与异常：打开参数、首帧、muxer 建立、SDP 解析失败、
 * 读超时（断流）、关闭摘要；不要往这里加逐帧/逐包打印。 */

/* ---------------- 环形缓冲 ---------------- */
static int ring_free(AVUDPSRC *s)
{
    return s->ring_size - s->rlen;
}

static int ring_pop(AVUDPSRC *s, uint8_t *buf, int size)
{
    int n = size < s->rlen ? size : s->rlen;
    int first = s->ring_size - s->rpos;

    if (n <= 0) return 0;
    if (first > n) first = n;
    memcpy(buf, s->ring + s->rpos, (size_t)first);
    if (n > first) memcpy(buf + first, s->ring, (size_t)(n - first));
    s->rpos  = (s->rpos + n) % s->ring_size;
    s->rlen -= n;
    return n;
}

// 写者侧（avudp 回调线程）：空间不够就短暂等读者，仍不够则丢弃本次数据
static int ring_push(AVUDPSRC *s, const uint8_t *buf, int len)
{
    int first;

    if (len <= 0 || len > s->ring_size) return -1;
    while (ring_free(s) < len && !s->closed) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (long)RING_WAIT_MS * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
        if (pthread_cond_timedwait(&s->cond, &s->lock, &ts) != 0) break;
    }
    if (ring_free(s) < len) { s->drops++; return -1; }

    first = s->ring_size - s->wpos;
    if (first > len) first = len;
    memcpy(s->ring + s->wpos, buf, (size_t)first);
    if (len > first) memcpy(s->ring, buf + first, (size_t)(len - first));
    s->wpos  = (s->wpos + len) % s->ring_size;
    s->rlen += len;
    return 0;
}

/* ---------------- muxer 输出回调 ---------------- */
static void mux_callback(void *cbctx, int cmd, uint8_t *buf, int len)
{
    AVUDPSRC *s = (AVUDPSRC*)cbctx;
    if (!s || !buf || len <= 0) return;
    if (s->priming) return;  // 预热：只要 muxer 把 SPS/PPS 抓进去，输出不落地

    // flvmuxer 的时间戳有 bug：Timestamp 三字节里 b0 和 b2 都取了 pts>>16，
    // 实际写出去的是 pts & 0xFF00（256ms 粒度）。播放器（ffrender.c）是拿 pts
    // 差值反推帧间隔的，256ms 粒度会把它带成 ~4fps，画面就会一顿一顿。
    // tag header 是紧跟在 4 字节 prevTagSize 后面的那 11 个字节，时间戳在
    // [4..6]（24 位，大端）+ [7]（TimestampExtended），这里覆写成真实 ms。
    if (cmd == AVMUXER_CMD_WRITE_BUF && s->ts_seq++ == 1 && len == 11 && (buf[0] == 8 || buf[0] == 9)) {
        buf[4] = (uint8_t)(s->tag_pts >> 16);
        buf[5] = (uint8_t)(s->tag_pts >>  8);
        buf[6] = (uint8_t)(s->tag_pts      );
        buf[7] = (uint8_t)(s->tag_pts >> 24);
    }

    switch (cmd) {
    case AVMUXER_CMD_CHECK_BUF:  // 没有返回通道，空间问题交给 ring_push 内部等待
        break;
    case AVMUXER_CMD_WRITE_HDR:
    case AVMUXER_CMD_WRITE_BUF:
        pthread_mutex_lock(&s->lock);
        ring_push(s, buf, len);
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);
        break;
    default:
        break;
    }
}

/* ---------------- SDP（meta 流）→ muxer 参数 ---------------- */
// 采样率 → AudioSpecificConfig 的 sampling_frequency_index，-1 = 不支持
static const int aac_rates[13] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025,  8000,  7350
};

static int aac_rate_index(int rate)
{
    int  i;
    for (i = 0; i < 13; i++) if (aac_rates[i] == rate) return i;
    return -1;
}

// 按"采样率 + 声道数"构造 ASC（AOT = 2，AAC-LC）；返回 <0 表示采样率不在表里
static int asc_build(uint8_t *asc, int rate, int ch)
{
    int fidx = aac_rate_index(rate);
    if (fidx < 0) return -1;
    if (ch < 1 || ch > 7) ch = 2;
    asc[0] = (uint8_t)((2 << 3) | ((fidx >> 1) & 0x07));
    asc[1] = (uint8_t)(((fidx & 0x01) << 7) | ((ch & 0x0F) << 3));
    return 0;
}

// SDP 只关心几行：视频 rtpmap（H264/H265）、a=framerate、音频 rtpmap（MPEG4-GENERIC/PCMA 的 rate/ch）
static void sdp_parse(AVUDPSRC *s, const char *sdp, int len)
{
    char  buf[512], *p;
    int   n = len < (int)sizeof(buf) - 1 ? len : (int)sizeof(buf) - 1;

    if (n <= 0) return;
    memcpy(buf, sdp, (size_t)n);
    buf[n] = '\0';

    if ((p = strstr(buf, "a=rtpmap:")) != NULL) {
        if      (strstr(p, "H265") != NULL) s->venc = 1;
        else if (strstr(p, "H264") != NULL) s->venc = 0;
    }
    if ((p = strstr(buf, "a=framerate:")) != NULL) {
        int fps = atoi(p + 12);
        if (fps > 0) s->frate = fps;
    }
    if ((p = strstr(buf, "MPEG4-GENERIC/")) != NULL) {
        int rate = 0, ch = 0;
        s->aenc = 1;
        if (sscanf(p + 14, "%d/%d", &rate, &ch) == 2 && rate > 0 && ch > 0) { s->arate = rate; s->ach = ch; }
    } else if ((p = strstr(buf, "PCMA/")) != NULL) {
        int rate = 0, ch = 0;
        s->aenc = 0;
        if (sscanf(p + 5, "%d/%d", &rate, &ch) == 2 && rate > 0) { s->arate = rate; s->ach = ch > 0 ? ch : 1; }
    }

    if (s->aenc == 1 && asc_build(s->aacinfo, s->arate, s->ach) != 0) {
        av_log(NULL, AV_LOG_WARNING, "avudp: bad sdp aac rate %d ch %d, ignore sdp\n", s->arate, s->ach);
        return;
    }
    s->sdp_ready = 1;
    av_log(NULL, AV_LOG_INFO, "avudp: sdp: %s/%s, %dfps, %dHz x%d\n",
           s->venc ? "h265" : "h264", s->aenc ? "aac" : "alaw", s->frate, s->arate, s->ach);
}

// ADTS 头长度（7 或 9），不是 ADTS 返回 0
static int adts_hdr_len(const uint8_t *buf, int len)
{
    if (len < 7 || !buf) return 0;
    if (buf[0] != 0xFF || (buf[1] & 0xF0) != 0xF0) return 0;
    return (buf[1] & 0x01) ? 7 : 9;
}

/* ---------------- 起 muxer（AAC 要等第一个包拿到 aacinfo） ---------------- */
static int mux_open(AVUDPSRC *s)
{
    if (s->mux_ready) return 0;

    s->muxer = flvmuxer_init((s->aenc == 1) ? 1 : 0,
                             (s->aenc == 1) ? s->aacinfo : NULL,
                             s->venc ? 1 : 0, s->frate, mux_callback, s);
    if (!s->muxer) {
        snprintf(s->msg, sizeof(s->msg), "flvmuxer_init failed");
        s->err = 1;
        return -1;
    }
    // header() 必须在 muxer 已经抓到 SPS/PPS 之后调：avcC（AVC sequence header）
    // 只在这里写，而且 sps/pps 长度为 0 时它会直接返回，AVC 序列头就丢了
    // （libffhttpd.a:flvmuxer.o 反汇编确认）。这里先拿暂存的关键帧预喂一遍
    // video()，输出丢弃；外面这帧随后会正常再喂一次。
    if (s->keybuf && s->keylen > 0) {
        s->priming = 1;
        s->ts_seq  = 0;
        s->muxer->video(s->muxer, s->keybuf, s->keylen, 1, 0);
        s->priming = 0;
    }
    s->ts_seq = 0;
    s->muxer->header(s->muxer, (char*)"flv");  // FLV 头 + AAC seq header + avcC

    if (s->keybuf) { free(s->keybuf); s->keybuf = NULL; }
    s->keylen    = 0;
    s->mux_ready = 1;
    return 0;
}

// mux 打开时机：SDP 到手（编解码/帧率/采样率都有了）+ 第一个关键帧（它带 SPS/PPS，
// flvmuxer 靠 avcC 才能让 avformat 把 FLV 里的视频还原成 Annex-B）。
static int mux_maybe_open(AVUDPSRC *s)
{
    if (s->mux_ready) return 0;
    if (!s->sdp_ready || !s->have_key) return -1;
    if (mux_open(s) != 0) return -1;
    av_log(NULL, AV_LOG_INFO, "avudp: flv muxer opened (%s/%s, %dfps, %dHz x%d)\n",
           s->venc ? "h265" : "h264", s->aenc ? "aac" : "alaw",
           s->frate, s->arate, s->ach);
    return 0;
}

/* ---------------- avudp 收帧回调（lowlevel 线程，不能阻塞） ---------------- */
static long avudp_frame(void *cbctx, const AVUDP_PACKET *ev)
{
    AVUDPSRC *s = (AVUDPSRC*)cbctx;
    uint8_t  *buf;
    int       len, key, hdr;
    int64_t   pts;

    if (!s || !ev || s->closed || !ev->packet_buf || ev->packet_len <= 0) return 0;
    buf = (uint8_t*)ev->packet_buf;
    len = ev->packet_len;

    // 流序号是收发双方的约定：0 音频 / 1 视频 / 2 meta(SDP)
    if (ev->stream == STREAM_META) {
        if (!s->sdp_ready) sdp_parse(s, (const char*)buf, len);
        return 0;
    }

    if (ev->stream == STREAM_VIDEO) {
        key = (ev->packet_type == AVUDP_PKT_KEY);
        if (key && s->v_frames == 0) av_log(NULL, AV_LOG_INFO, "avudp: rx first video key pkt: len=%d mux_ready=%d\n", len, s->mux_ready);
        if (key) s->have_key = 1;
        if (!s->mux_ready) {
            if (!key) return 0;  // mux 还没开，P 帧先丢
            // 先把这帧存一份：mux_open() 要用它预喂 muxer 抓 SPS/PPS
            if (!s->keybuf) {
                s->keybuf = (uint8_t*)malloc((size_t)len);
                if (s->keybuf) { memcpy(s->keybuf, buf, (size_t)len); s->keylen = len; }
            }
            if (mux_maybe_open(s) != 0) return 0;  // 还没收到 SDP，这帧丢，下个 I 帧再来
        }
        // mux 开了但还没喂过视频：第一帧必须是关键帧，flvmuxer 才能拿到 SPS/PPS 写 avcC
        if (s->v_keys == 0 && !key) return 0;
        if (key && s->v_keys == 0) av_log(NULL, AV_LOG_INFO, "avudp: rx first key frame: len=%d\n", len);
        if (key) s->v_keys++;
        // pts 按 SDP 给的帧率走：第 n 帧 = n × 1000/frate（ms）
        pts = s->v_pts;
        s->v_pts += 1000 / (s->frate > 0 ? s->frate : 25);
        s->ts_seq  = 0;
        s->tag_pts = (uint32_t)pts;
        s->muxer->video(s->muxer, buf, len, key, (uint32_t)pts);
        s->v_frames++;
        s->v_bytes += (unsigned long)len;
        return 0;
    }

    if (ev->stream != STREAM_AUDIO) return 0;
    // mux 只由"关键帧"开（见上面）：这样音视频 pts 都从 0 起步，不会出现
    // 音频先跑了半秒、视频才从 0 开始导致的音画不同步
    if (!s->mux_ready) return 0;

    if (s->aenc == 1) {
        hdr  = adts_hdr_len(buf, len);  // ADTS 头在这里剥（muxer 只剥它自己的）
        buf += hdr;
        len -= hdr;
        // AAC 每帧固定 1024 样本；采样率来自 SDP
        s->a_pts_us += (int64_t)1024 * 1000000 / (s->arate > 0 ? s->arate : 16000);
    } else {
        // G711A 8bit 单声道：1 字节 = 1 样本
        s->a_pts_us += (int64_t)len * 1000000 / (s->arate > 0 ? s->arate : 8000);
    }
    if (len <= 0) return 0;

    pts = s->a_pts_us / 1000;
    s->ts_seq  = 0;
    s->tag_pts = (uint32_t)pts;
    s->muxer->audio(s->muxer, buf, len, 0, (uint32_t)pts);
    s->a_frames++;
    s->a_bytes += (unsigned long)len;
    return 0;
}

/* ---------------- AVIOContext 读回调 ---------------- */
static int io_read(void *opaque, uint8_t *buf, int size)
{
    AVUDPSRC *s = (AVUDPSRC*)opaque;
    int64_t   deadline = av_gettime_relative() / 1000 + s->timeout_ms;

    for (;;) {
        int n;

        pthread_mutex_lock(&s->lock);
        n = ring_pop(s, buf, size);
        if (n > 0) pthread_cond_broadcast(&s->cond);  // 叫醒可能正等空间的写者
        pthread_mutex_unlock(&s->lock);

        if (n > 0) {
            s->io_reads++;
            s->io_bytes += n;
            return n;
        }
        if (s->closed || s->err) return AVERROR_EOF;
        if (av_gettime_relative() / 1000 > deadline) {
            snprintf(s->msg, sizeof(s->msg), "no data for %d ms", s->timeout_ms);
            av_log(NULL, AV_LOG_WARNING, "avudp: io_read timeout: %s (v=%lu a=%lu drops=%lu io=%lu)\n",
                   s->msg, s->v_frames, s->a_frames, s->drops, s->io_reads);
            return AVERROR_EOF;  // 让 player 走自动重连
        }
        av_usleep(2000);
    }
}

/* ---------------- URL 解析 ---------------- */
static int is_mcast(const char *ip)
{
    int a = atoi(ip);
    return a >= 224 && a <= 239;
}

/* ---------- 本机出口 IP（组播 join 用） ----------
 * URL 里没写 mcast_if 时自动挑一块网卡 join：
 *   1) 有默认网关、状态 up 的网卡
 *   2) 没有默认网关就退化成第一个非回环、非 169.254 的 IPv4
 * 返回 0 = 成功，点分 IP 写进 ip。
 */
static int avudpsrc_ip_usable(uint32_t ip_hostorder)
{
    uint8_t a = (uint8_t)(ip_hostorder >> 24);
    uint8_t b = (uint8_t)(ip_hostorder >> 16);

    if (ip_hostorder == 0   ) return 0;
    if (a == 0 || a == 127  ) return 0;
    if (a == 169 && b == 254) return 0;
    return 1;
}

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

// URL 只给"怎么连"：host:port、timeout、mcast_if。
// 编解码/帧率/采样率/声道全部来自 meta 流的 SDP；环形缓冲大小由 avudpsrc_open() 的参数给。
static int parse_url(const char *url, char *host, int hlen, int *port,
                     int *timeout, char *mcast_if, int mlen)
{
    char  buf[256], *p, *save = NULL, *tok;
    int   host_set = 0;

    snprintf(buf, sizeof(buf), "%s", url);
    p = buf;
    if      (strncmp(p, "avudpc://", 9) == 0) p += 9;
    else if (strncmp(p, "avudps://", 9) == 0) p += 9;
    else if (strncmp(p, "avudp://" , 8) == 0) p += 8;

    host[0] = '\0';
    *port = 0;
    mcast_if[0] = '\0';
    for (tok = p; tok && *tok; tok = save) {
        char *val = NULL;

        save = strchr(tok, ',');
        if (save) *save++ = '\0';
        // 先认关键字 token，再认 <host>:<port>，否则 "mcast_if:1.2.3.4" 会被当成 host
        if (strncmp(tok, "mcast_if:", 9) == 0) {
            snprintf(mcast_if, (size_t)mlen, "%s", tok + 9);
            continue;
        }
        if ((val = strchr(tok, ':')) != NULL && !host_set) {
            *val++ = '\0';
            snprintf(host, (size_t)hlen, "%s", tok);
            *port = atoi(val);
            host_set = 1;
            continue;
        }
        if (strncmp(tok, "timeout:",    8) == 0) { *timeout = atoi(tok + 8); continue; }
    }
    if (*port <= 0 || *port > 65535) return -1;
    if (*timeout <= 0) *timeout = 10000;
    return 0;
}

/* ---------------- open / close ---------------- */
AVUDPSRC* avudpsrc_open(const char *url, int bufsize)
{
    AVUDPSRC *s;
    char      host[64], params[256];
    int       port = 0;

    if (!url) return NULL;
    s = (AVUDPSRC*)calloc(1, sizeof(AVUDPSRC));
    if (!s) return NULL;

    // 编解码/帧率/采样率/声道等 SDP 到了才有真实值，这里只是让字段有初值
    s->aenc       = 1;
    s->venc       = 0;
    s->frate      = 25;
    s->arate      = 16000;
    s->ach        = 1;
    s->timeout_ms = 10000;
    s->ring_size  = bufsize;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);

    if (parse_url(url, host, sizeof(host), &port,
                  &s->timeout_ms, s->mcast_if, sizeof(s->mcast_if)) != 0) {
        snprintf(s->msg, sizeof(s->msg), "bad url: %s", url);
        goto fail;
    }
    if (s->ring_size <= 0) s->ring_size = RING_SIZE_DEF;   // 没给 / 给了 0：用默认 2MB
    if (s->ring_size < RING_SIZE_MIN) s->ring_size = RING_SIZE_MIN;
    s->ring_size = (s->ring_size + 255) & ~255;   // 按 256 对齐，别让 malloc/拷贝吃亏
    s->ring      = (uint8_t*)malloc((size_t)s->ring_size);
    if (!s->ring) {
        snprintf(s->msg, sizeof(s->msg), "malloc ring %d B failed", s->ring_size);
        goto fail;
    }
    // 组播：绑组地址，avudp 的 url_parse 会自动 join；单播：只听端口（绑 0.0.0.0）
    if (host[0] && is_mcast(host)) {
        int off;
        // join 网卡：URL 里没写 mcast_if 就自动挑一块（有默认网关的那块）
        if (!s->mcast_if[0] && avudpsrc_local_ip(s->mcast_if, sizeof(s->mcast_if)) != 0) {
            s->mcast_if[0] = '\0';
        }
        off = snprintf(params, sizeof(params), "avudpc://%s:%d,stream0:aac,stream1:h264,stream2:meta", host, port);
        if (s->mcast_if[0] && off > 0 && off < (int)sizeof(params)) {
            snprintf(params + off, (size_t)(sizeof(params) - (size_t)off), ",mcast_if:%s", s->mcast_if);
            av_log(NULL, AV_LOG_INFO, "avudp: join multicast on if %s\n", s->mcast_if);
        }
    } else {
        snprintf(params, sizeof(params), "avudpc://:%d,stream0:aac,stream1:h264,stream2:meta", port);
    }

    av_log(NULL, AV_LOG_INFO, "avudp: open url: %s\n", url);
    av_log(NULL, AV_LOG_INFO, "avudp: params: %s, ring %d B\n", params, s->ring_size);

    s->avudp = avudp_init(params, avudp_frame, s);
    if (!s->avudp) {
        snprintf(s->msg, sizeof(s->msg), "avudp_init failed: %s", params);
        goto fail;
    }
    // 注意：mux 不在这里开。要等 meta 流的 SDP + 第一个关键帧（见 mux_maybe_open），
    // 否则 flvmuxer 第一次 video() 收到的是 P 帧，写不出 avcC 序列头。

    s->pb = avio_alloc_context((unsigned char*)av_malloc(IO_BUF_SIZE), IO_BUF_SIZE,
                              0, s, io_read, NULL, NULL);
    if (!s->pb) {
        snprintf(s->msg, sizeof(s->msg), "avio_alloc_context failed");
        goto fail;
    }
    return s;

fail:
    av_log(NULL, AV_LOG_ERROR, "avudp: open failed: %s\n", s->msg[0] ? s->msg : "(no message)");
    s->err = 1;
    avudpsrc_close(&s);
    return NULL;
}

void avudpsrc_abort(AVUDPSRC *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->closed = 1;                     // io_read / ring_push 看到就退出
    pthread_cond_broadcast(&s->cond);  // 叫醒正等缓冲空间的 mux 写者
    pthread_mutex_unlock(&s->lock);
}

void avudpsrc_close(AVUDPSRC **psrc)
{
    AVUDPSRC *s = psrc ? *psrc : NULL;

    if (!s) return;

    s->closed = 1;
    if (s->avudp) {  // 先停线程：avudp_exit 会等回调跑完
        avudp_exit(s->avudp);
        s->avudp = NULL;
    }
    av_log(NULL, AV_LOG_INFO, "avudp: closed: v=%lu(%lu B, key=%lu) a=%lu(%lu B) drops=%lu io=%lu(%lu B) mux_ready=%d %s\n",
           s->v_frames, s->v_bytes, s->v_keys, s->a_frames, s->a_bytes,
           s->drops, s->io_reads, s->io_bytes, s->mux_ready,
           s->msg[0] ? s->msg : "");
    if (s->muxer) {
        s->muxer->exit(s->muxer);
        s->muxer = NULL;
    }
    if (s->pb) {  // pb 由我们自己分配/释放（CUSTOM_IO）
        av_freep(&s->pb->buffer);
        avio_context_free(&s->pb);
    }
    if (s->keybuf) free(s->keybuf);
    if (s->ring) free(s->ring);

    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s);
    *psrc = NULL;
}

AVIOContext* avudpsrc_pb(AVUDPSRC *src)
{
    return src ? src->pb : NULL;
}

int avudpsrc_get_framerate(AVUDPSRC *src)
{
    return (src && src->sdp_ready) ? src->frate : 0;  // 0 = 还没收到 SDP
}

void avudpsrc_stats(AVUDPSRC *src, char *str, int len)
{
    if (!src || !str || len <= 0) return;
    snprintf(str, (size_t)len,
             "avudp: v=%lu(%lu B) a=%lu(%lu B) drops=%lu io=%lu(%lu B, %d B queued)%s%s",
             src->v_frames, src->v_bytes, src->a_frames, src->a_bytes,
             src->drops, src->io_reads, src->io_bytes, src->rlen,
             src->err ? " err" : "", src->msg[0] ? src->msg : "");
}
