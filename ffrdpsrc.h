#ifndef _FFRDPSRC_H_
#define _FFRDPSRC_H_

#include <stdint.h>
#include <libavformat/avformat.h>

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#define FFRDP_MIN_BUFF_SIZE (256 * 1024)
#define FFRDP_MIN_AVIO_SIZE (4   * 1024)

/* ── ffrdp 音视频线格式（v1，与 ipcam-app 的 ffrdpsrv.c 同一份约定）────────────
 * ffrdp 是**可靠有序字节流**，所以这里只做最简单的 TLV 分帧，不带分片/NACK/重传：
 *
 *   头 12 字节（大端）：
 *     u8  type   0 = video, 1 = audio, 2 = meta(SDP), 3 = ctrl
 *     u8  key    video: 1 = 关键帧（IDR），其它恒 0
 *     u16 rsv    0（以后给 stream idx / flags 用，先写 0 并忽略）
 *     u32 len    载荷字节数（0 ~ 4 MB）
 *     u32 ts     发送端时间戳 ms（vcap/acap 的 ts；收端 v1 不用，按帧率/采样率自算 pts）
 *
 * 载荷：
 *   video   H.264/H.265 编码帧（与编码器输出一致，SPS/PPS 在 IDR 前面）
 *   audio   AAC 带 ADTS 头 / G711A
 *   meta    SDP 文本（\0 结尾，键值要点见 sdp_parse）
 *   ctrl    payload[0] = 命令：1 = KEYREQ（要一帧 IDR），其余保留给 PTZ 等控制命令
 *
 * 每个 ffrdp_send() 只装**一个** TLV 帧（协议层保证整条送达），所以收端
 * FFRDP_RECVDATA 拿到的就是完整一帧 —— 不需要在流上再拼长度。
 * ──────────────────────────────────────────────────────────────────────────*/
#define FFRDPAV_T_VIDEO 0
#define FFRDPAV_T_AUDIO 1
#define FFRDPAV_T_META  2
#define FFRDPAV_T_CTRL  3

#define FFRDPAV_CTRL_KEYREQ 1   // ctrl 子命令：要 IDR（客户端 → 服务端）
#define FFRDPAV_CTRL_MOUSE  2   // ctrl 子命令：鼠标（payload = [2, int8 dx, int8 dy, u8 btns, int8 wheel]）
#define FFRDPAV_CTRL_KEYBD  3   // ctrl 子命令：键盘（payload = [3, u8 vk, u8 scancode, u8 flags1, u8 flags2]）
#define FFRDPAV_CTRL_MOUSE_LEN 5
#define FFRDPAV_CTRL_KEYBD_LEN 5

#define FFRDPAV_HDR_LEN     12
#define FFRDPAV_MAX_PAYLOAD (4 * 1024 * 1024)

// 流序号约定（与 avudp 一致）：0 = 音频，1 = 视频，2 = meta（SDP）
#define FFRDPSRC_STREAM_AUDIO 0
#define FFRDPSRC_STREAM_VIDEO 1
#define FFRDPSRC_STREAM_META  2

/* ffrdp 拉流源：ffrdp 收 TLV → flv muxer → 字节环形缓冲 → AVIOContext → avformat
 * URL 形式：
 *   ffrdponffp2p://<对端 uuid>@<信令主机>[:端口][,...]  ffrdp on ffp2p 客户端
 *     整条 URL 原样交给 ffrdp_init（它自己认 ffrdponffp2p:// 并透传其余键给 ffp2p），
 *     本文件只补 ",mss:<ffrdp_p2p_mss_limit()>"（没写 mss 时）—— ffp2p 单包上限比
 *     以太网 MTU 小，不钳住就是"链路通了但一个字节都过不去"。
 *     dtoken 不写进 URL：用 ffrdpsrc_open() 的第 3 个参数给（NULL/空 = 没有）。
 *   ffrdp://<ip>:<端口>  ffrdp 直连收流
 *     ffrdpsrc 收端角色固定：进库前把前缀翻成 ffrdpc://（库内写法，不对外）。
 *     不补 mss、不用 dtoken；服务端是 ipcam-app 的 ffrdpd，s_url=ffrdp://0.0.0.0:<端口>。
 *
 * 编解码/帧率/采样率/声道来自服务端在 meta 流里发的 SDP；收到之前先到的视频帧会
 * 从 I 帧开始缓存（pre-cache），SDP 一到按到达顺序补进 muxer，不用干等下一个 I 帧。
 *
 * bufsize：FLV 环形缓冲字节数（不含结构体），必须 >= FFRDP_MIN_BUFF_SIZE。
 */
typedef struct FFRDPSRC FFRDPSRC;

FFRDPSRC* ffrdpsrc_open (const char *url, int bufsize, const char *dtoken);
void      ffrdpsrc_close(FFRDPSRC **psrc);

// 打断：置 closed 并唤醒环形缓冲的等待者，让阻塞中的 io_read 立刻返回 EOF。
// 关播放器时必须先调它再 join 解复用线程（io_read 没有内部超时）。
void ffrdpsrc_abort(FFRDPSRC *src);

int  ffrdpsrc_avio_read_cb(void *opaque, uint8_t *buf, int size);

// 发送一条 ctrl 载荷（payload[0] 为 FFRDPAV_CTRL_* 子命令，len ∈ [1, 64]）。
// 线程安全；返回 0 成功，-1 未连接或发送失败。远程控制（鼠标/键盘）走这里。
int  ffrdpsrc_send_ctrl(FFRDPSRC *src, const void *payload, int len);

// 一行统计（帧数/字节/丢弃/队列积压/首帧各段时刻），给 UI 或日志用
void ffrdpsrc_dump(FFRDPSRC *src, int page, char *str, int len);

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
