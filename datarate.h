#ifndef __FANPLAYER_DATARATE_H__
#define __FANPLAYER_DATARATE_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "libavcodec/packet.h"

// 码率统计：demux 线程按流喂包，约 0.5s 衰减（参考 v1 datarate.c）
void* datarate_create (void);
void  datarate_destroy(void *ctxt);
void  datarate_reset  (void *ctxt);
void  datarate_result (void *ctxt, int *arate, int *vrate, int *drate);
void  datarate_audio_packet(void *ctxt, const AVPacket *pkt);
void  datarate_video_packet(void *ctxt, const AVPacket *pkt);

#ifdef __cplusplus
}
#endif

#endif
