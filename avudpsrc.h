#ifndef _AVUDPSRC_H_
#define _AVUDPSRC_H_

#include <stdint.h>
#include <libavformat/avformat.h>

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#define AVUDP_MIN_BUFF_SIZE (256 * 1024)
#define AVUDP_MIN_AVIO_SIZE (4   * 1024)

// avudp 拉流源：avudp 收帧 → flv muxer → 字节环形缓冲 → AVIOContext(read_packet) → avformat
// URL 形式（只描述"怎么连"，编解码信息不从这里来）：
//   avudp://<ip>:<port>[,mcast_if:<本机IP>][,key:<字符串>]   只认 mcast_if: 和 key:
//     不给 ip 只听该端口（收广播）；ip 是 224~239 按组播 join，否则绑 0.0.0.0。
//     mcast_if 不写 = 自动探测（多网卡机器探测错了再显式指定）。
//     key 是载荷加密的预共享密钥，必须和推送端一致（收加密流不给 key ⇒ 一帧都收不到）。
//   avudponffp2p://[<对端 uuid>@]<信令主机>[:端口][,...]     avudp on ffp2p，无 ip:port
//     没有 @ = 本端是发端（server），有 @ = 本端是收端（client，@ 前是要连的摄像机 uuid）。
//     p2p 下整条 URL 原样交给 avudp，本文件只追加 stream0/1/2；其余键透传给 ffp2p。
//     另外默认追加 keyreq_delay:0,keyreq_int:600,keyreq_tries:30（启动期每 600ms 要一次 IDR，
//     最多 18s，拿到关键帧就停）：p2p 的"链路已通"常常早于真实通路，默认那 3 次会瞬间打在空路上。
//     URL 里自己写了 keyreq_* 就以用户的为准。
//     dtoken（设备凭证）不写进 URL：用 avudpsrc_open() 的第 3 个参数给，
//     文件里在 avudp_init 之后 avudp_set("dtoken") + avudp_set("i_state","1") 起链
//     （init 只创建、不建链，这样凭证可以先到）。
//
// 编解码/帧率/采样率/声道全部来自发送端在 stream2（meta，AVUDP_TYPE_META）里随 I 帧
// 重发的 SDP：收到后按里面的信息初始化 flv muxer，并按"帧率/采样率"推算音视频 pts。
// SDP 之前先到的视频帧不再直接丢：先在内部缓存（从 I 帧开始、连续、有字节上限），SDP 一到
// 就按到达顺序补进 muxer，所以首帧不用干等摄像机的下一个 I 帧；缓存放不下时仍退回"等下一个 I 帧"。
typedef struct AVUDPSRC AVUDPSRC;

// bufsize：FLV 环形缓冲的字节数（不含 AVUDPSRC 结构体本身），必须 >= AVUDP_MIN_BUFF_SIZE，
// 否则直接返回 NULL；缓冲随句柄一起 malloc（在结构体尾部），avudpsrc_close() 一并释放，
// 调用方不需要、也不应该自己准备 buffer。不做默认值、不做对齐。
// AVUDP_MIN_AVIO_SIZE 是给 avio_alloc_context() 的读缓冲下限，与上面的环形缓冲互不占用。
// dtoken：p2p 设备凭证（NULL / 空串 = 没有）。只对 avudponffp2p:// 有意义：
//   内部在 avudp_init 之后 set("dtoken") + set("i_state","1")；非 p2p 的 URL 忽略它。
AVUDPSRC* avudpsrc_open (const char *url, int bufsize, const char *dtoken);
void      avudpsrc_close(AVUDPSRC **psrc);

// 打断：置 closed 并唤醒环形缓冲的等待者，让阻塞中的 io_read 立刻返回 EOF。
// 注意 io_read 没有内部超时，会一直阻塞到有数据，所以关播放器时必须先调它再 join 解复用线程。
// 线程安全、可重复调用；调过之后这个 src 只能 close，不能再用。
void avudpsrc_abort(AVUDPSRC *src);

int  avudpsrc_avio_read_cb(void *opaque, uint8_t *buf, int size);

// 发送一条控制载荷（走 meta 流：payload[0] 为命令 1=KEYREQ / 2=MOUSE / 3=KEYBD，len ∈ [1, 64]）。
// 线程安全；返回 0 成功，-1 未就绪或发送失败。仅单播 / p2p 有反向通道。
int  avudpsrc_send_ctrl(AVUDPSRC *src, const void *payload, int len);

// 一行统计（帧数/字节/丢弃/队列积压），给 UI 或日志用
void avudpsrc_dump(AVUDPSRC *src, int page, char *str, int len);

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
