#ifndef _AVUDPSRC_H_
#define _AVUDPSRC_H_

#include <stdint.h>
#include <libavformat/avformat.h>

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#define AVUDP_DEF_BUFF_SIZE (256 * 1024)
#define AVUDP_MIN_BUFF_SIZE (128 * 1024)
#define AVUDP_DEF_AVIO_SIZE (64  * 1024)

// avudp 拉流源：avudp 收帧 → flv muxer → 字节环形缓冲 → AVIOContext(read_packet) → avformat
// URL 形式（只描述"怎么连"，编解码信息不从这里来）：
//   avudp://<ip>:<port>[,timeout:10000][,mcast_if:<本机IP>][,key:<字符串>]
//   ip 是组播地址时按组播 join，否则只听该端口（绑 0.0.0.0）。
//   mcast_if 不写 = 自动挑"有默认网关"的网卡（多网卡机器不用手配，探测错了再显式指定）。
//   key 是载荷加密的预共享密钥：必须和推送端一致，不写 = 不加密（收加密流会一片都收不到）。
//
// 编解码/帧率/采样率/声道全部来自发送端在 stream2（meta，AVUDP_TYPE_META）里随 I 帧
// 重发的 SDP：收到后按里面的信息初始化 flv muxer，并按"帧率/采样率"推算音视频 pts。
typedef struct AVUDPSRC AVUDPSRC;

// bufsize：FLV 环形缓冲字节数，<= 0 用默认 2MB，太小按 64KB 兜底（内部按 256 对齐）
AVUDPSRC* avudpsrc_open (const char *url, void *buffer, int bufsize);
void      avudpsrc_close(AVUDPSRC **psrc);

// 打断：置 closed 并唤醒环形缓冲的等待者，让阻塞中的 io_read 立刻返回 EOF，
// 不必等到 timeout（默认 10s）。关播放器时先调它再 join demux 线程。
// 线程安全、可重复调用；调过之后这个 src 只能 close，不能再用。
void avudpsrc_abort(AVUDPSRC *src);

int  avudpsrc_avio_read_cb(void *opaque, uint8_t *buf, int size);

// 一行统计（帧数/字节/丢弃/队列积压），给 UI 或日志用
void avudpsrc_dump(AVUDPSRC *src, int page, char *str, int len);

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
