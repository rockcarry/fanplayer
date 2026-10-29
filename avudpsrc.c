#include <stdlib.h>
#include <stdio.h>
#include <string.h>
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
    int64_t  a_frames, a_bytes, v_frames, v_bytes, drops, io_reads, io_bytes;
};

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

/* ---------------- avudp 收帧回调（lowlevel 线程，不能阻塞） ---------------- */
static long avudp_frame(void *cbctx, int type, const void *evp)
{
    AVUDPSRC     *s  = (AVUDPSRC*)cbctx;
    AVUDP_PACKET *ev = (AVUDP_PACKET*)evp;

    if (type != AVUDP_CALLBACK_PACKET) return 0;
    if (!s || !ev || !ev->packet_buf || ev->packet_len <= 0) return 0;

    uint8_t *buf = (uint8_t*)ev->packet_buf;
    int      len = ev->packet_len;

    if (ev->stream == STREAM_META) {
        if (!(s->flags & FLAG_SDPRDY)) {
            s->flags |= FLAG_SDPRDY;
            sdp_parse(s, (const char*)buf, len);
            if (!s->muxer) s->muxer = flvmuxer_init(s->aenc, s->aac_info, s->venc, s->frate, muxer_callback, s);
        }
    } else if (ev->stream == STREAM_AUDIO && s->muxer) {
        s->a_frames++; s->a_bytes += len;
        if (s->aenc) s->a_pts = 1000 * s->a_frames * 1024 / s->arate;
        else         s->a_pts = 1000 * s->a_bytes / (sizeof(int16_t) * s->chnum) / s->arate;
        s->muxer->audio(s->muxer, buf, len, 0, s->a_pts);
    } else if (ev->stream == STREAM_VIDEO && s->muxer) {
        int key = (ev->packet_type == AVUDP_PKT_KEY);
        s->v_frames++; s->v_bytes += len;
        s->v_pts = 1000 * s->v_frames / s->frate;
        if (!(s->flags & FLAG_HDRRDY)) {
            if (!key) return 0;  // 没有 IDR 之前不建头，P 帧留着也没用
            s->muxer->video (s->muxer, buf, len, key, s->v_pts);  // 预喂：只为抓 SPS/PPS
            s->muxer->header(s->muxer, "all");
            s->flags |= FLAG_HDRRDY;
        }
        s->muxer->video(s->muxer, buf, len, key, s->v_pts);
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

// p2p（avudp on ffp2p）：URL 里没有 ip:port，整条交给 avudp（local/remote/server 由调用方给），
// 本文件只补流参数。地址是 ffp2p 打洞成功后注入的，mcast_if / bind 都不适用。
static int is_p2p_url(const char *url)
{
    if (!url) return 0;
    return strncmp(url, "avudpsonffp2p://", 16) == 0 || strncmp(url, "avudpconffp2p://", 16) == 0;
}

// 把 URL 里切出来的 token 拷进目标缓冲。token 最长 255 B，而目标有 32 / 64 字节的
// （mcast_if / dec_key / host），snprintf("%s") 会被 -Wformat-truncation 判死 ——
// 用 "%.*s" 显式给出上界，语义也正是"按目标长度截断"。
static void copy_token(char *dst, int dlen, const char *src)
{
    if (!dst || dlen <= 0) return;
    snprintf(dst, (size_t)dlen, "%.*s", dlen - 1, src ? src : "");
}

// URL 只给"怎么连"：host:port、timeout、mcast_if。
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
AVUDPSRC* avudpsrc_open(const char *url, void *buffer, int bufsize)
{
    AVUDPSRC *s;
    char      host[64], params[256];
    int       port = 0, off;
    if (!url || !buffer || bufsize < AVUDP_MIN_BUFF_SIZE - AVUDP_DEF_AVIO_SIZE) return NULL;
    s = (AVUDPSRC*)calloc(1, sizeof(AVUDPSRC));
    if (!s) return NULL;

    // 编解码/帧率/采样率/声道等 SDP 到了才有真实值，这里只是让字段有初值
    s->aenc      = 1;
    s->venc      = 0;
    s->frate     = 25;
    s->arate     = 16000;
    s->chnum     = 1;
    s->ring_buff = buffer;
    s->ring_size = bufsize;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init (&s->cond, NULL);

    if (is_p2p_url(url)) {
        // p2p：整条 URL 原样交给 avudp（它是 avudp 的参数串，不是 ip:port）
        int n = snprintf(params, sizeof(params), "%s,stream0:aac,stream1:h264,stream2:meta", url);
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
    av_log(NULL, AV_LOG_INFO, "avudp: open url: %s\n", url);
    av_log(NULL, AV_LOG_INFO, "avudp: params: %s, ring %d B\n", params, s->ring_size);

    s->avudp = avudp_init(params, avudp_frame, s);
    if (!s->avudp) {
        av_log(NULL, AV_LOG_ERROR, "avudp_init failed: %s", params);
        goto fail;
    }
    // 注意：mux 不在这里开。要等 meta 流的 SDP + 第一个关键帧（见 mux_maybe_open），
    // 否则 flvmuxer 第一次 video() 收到的是 P 帧，写不出 avcC 序列头。
    return s;

fail:
    av_log(NULL, AV_LOG_ERROR, "avudpsrc_open failed !\n");
    avudpsrc_close(&s);
    return NULL;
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
    free(s); *psrc = NULL;
}

void avudpsrc_dump(AVUDPSRC *src, int page, char *str, int len)
{
    if (!src || !str || len <= 0) return;
    snprintf(str, (size_t)len,
             "avudp: a=%lld(%lld B) v=%lld(%lld B) drops=%lld io=%lld(%lld B)\n",
             (long long)src->a_frames, (long long)src->a_bytes,
             (long long)src->v_frames, (long long)src->v_bytes,
             (long long)src->drops, (long long)src->io_reads, (long long)src->io_bytes);
}
