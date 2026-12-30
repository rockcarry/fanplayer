#ifndef __FANPLAYER_FFRENDER_H__
#define __FANPLAYER_FFRENDER_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "fanplayer.h"
#include "libavcodec/avcodec.h"

void*render_init (void *type, PFN_PLAYER_CB callback, void *cbctx, int queue_num);
void render_exit (void *ctx);
void render_audio(void *ctx, struct AVFrame *audio, int npkt);
int  render_video(void *ctx, struct AVFrame *video, int npkt, int hw); // hw=1: try external surface zero-copy; return 1 rendered, 0 not rendered (hw failed/invalid)
long render_set  (void *ctx, char *key, void *val);
long render_get  (void *ctx, char *key, void *val);
void render_dump (void *ctx, char *str, int len, int page);

#ifdef __cplusplus
}
#endif

#endif
