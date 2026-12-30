#ifndef __FANPLAYER_H__
#define __FANPLAYER_H__

#include <stdint.h>

#if defined(__cplusplus) || defined(c_plusplus)
extern "C" {
#endif

#define FANPLAYER_VERSION "v2.0.0"

// note: if ffmepg version changed, this constant may change
enum { // constant from ffmpeg 4.3.6
    SURFACE_FMT_YUYV422 = 1,  // AV_PIX_FMT_YUYV422
    SURFACE_FMT_UYVY422 = 15, // AV_PIX_FMT_UYVY422
    SURFACE_FMT_BGR32   = 26, // AV_PIX_FMT_BGR32
    SURFACE_FMT_RGB32   = 28, // AV_PIX_FMT_RGB32
    SURFACE_FMT_RGB565  = 37, // AV_PIX_FMT_RGB565LE
    SURFACE_FMT_BGR565  = 41, // AV_PIX_FMT_BGB565LE
};

typedef struct {
    int   w, h, stride, format, cdepth;
    void *data;
} SURFACE;

// PLAYER_VDEV_POST_SURFACE buf: 外部解码表面直接提交渲染（零拷贝，DXVA2 等）
typedef struct {
    void *surface;           // external surface handle (Windows/DXVA2: IDirect3DSurface9*)
                             // NULL: 仅更新已提交外部帧的裁剪/填充参数（暂停时 zoom/stretch），不重新上传
    int   width, height;     // video display width/height (source pixel coordinates origin 0,0)
    int   src_x, src_y;      // source crop rect in video pixels (zoom)
    int   src_w, src_h;
    int   stretch;           // 0 - aspect fit (letterbox), 1 - stretch to fill
} EXTERNAL_SURFACE;

enum {
    PLAYER_ADEV_SAMPRATE,
    PLAYER_ADEV_CHANNELS,
    PLAYER_ADEV_WRITE,
    PLAYER_VDEV_LOCK,
    PLAYER_VDEV_UNLOCK,
    PLAYER_AVSYNC_DELTA,

    PLAYER_AVIO_READ,
    PLAYER_AVIO_SEEK,

    PLAYER_VDEV_GET_D3D_DEVMGR, // Windows: buf = void**, write IDirect3DDeviceManager9* on success, return 1
                                // (used by dxva2 zero-copy: share rendering device with hw decoder)
    PLAYER_VDEV_POST_SURFACE,   // buf = EXTERNAL_SURFACE*, render external surface directly, return non-zero on success

    PLAYER_OPEN_SUCCESS = 0x10000,
    PLAYER_OPEN_FAILED,
    PLAYER_PLAY_COMPLETED,
    PLAYER_STREAM_CONNECTED,
    PLAYER_STREAM_DISCONNECT,
    PLAYER_VIDEO_RESIZED,
};
typedef long (*PFN_PLAYER_CB)(void *cbctx, int msg, void *buf, int len);

enum {
    PLAYER_AVSYNC_MODE_AUTO,  // auto
    PLAYER_AVSYNC_MODE_FILE,  // file mode
    PLAYER_AVSYNC_MODE_LIVE_SYNC0, // live mode, without avts sync
    PLAYER_AVSYNC_MODE_LIVE_SYNC1, // live mode, with avts sync
};

// init params: if NULL return NULL.
// "i_use_avio          : ?\n"   using avio and indicate the avio buffer size. and you must implement PLAYER_AVIO_READ & PLAYER_AVIO_SEEK callback
// "i_video_vwidth      : ?\n"   setup video width
// "i_video_vheight     : ?\n"   setup video height
// "i_video_frame_rate  : ?\n"   setup video frame rate, if open camera or other video devices, we can set the resolution and frame rate
// "i_video_stream_cur  : ?\n"   setup video stream number, some video contain multi-stream audio and video, we can select which to playback
// "i_audio_stream_cur  : ?\n"   setup audio stream number
// "i_init_timeout      : ?\n"   when playing live stream, to avoid blocked when init url, we can set this, in ms unit
// "i_open_autoplay     : ?\n"   if you want auto play after set s_url, set this to 1
// "i_auto_reconnect    : ?\n"   if playing live stream suggest to set this to 1, to enable auto reconnect
// "i_rtsp_transport    : ?\n"   0 - auto, 1 - udp, 2 - tcp
// "i_video_deinterlace : ?\n"   0 - disable, 1 - enable yadif deinterlace
// "i_speed_type        : ?\n"   0 - speed by resample (pitch changes), 1 - sonic speed without pitch change
// "i_volume            : ?\n"   software volume in dB, range [-30, +12], default 0
// "i_render_queue      : ?\n"   video frame queue depth inside ffrender, range [1, 8], default 3
// "i_remote_mouse_speed: ?\n"   remote control mouse speed in percent, range [10, 500], default 65
// "s_hwdec_name        : ???\n" if you want to use hw decoding, please set this hwdec name, example: dxva2
// "s_url               : ???\n" the url to play, note: url should be using utf-8 encoding
// "ffp2p_dtoken        : ???\n" p2p 设备凭证（只对 avudponffp2p:// 有意义；也接受 s_dtoken:）
//
// s_url 支持的形式：
//   rtsp://、rtmp://、
//   dshow://[auto|<设备序号>|<设备名>]（仅 Windows，按 media type 自动选设备或按 0 起始序号选设备；
//       省略或 auto = 第一个视频设备；也可写 dshow://video=auto:audio=0、dshow://video=Integrated Camera；
//       输入设备名可在 ffmpeg 日志中查看，序号按支持 video/audio 的设备顺序从 0 开始）、
//   gdigrab://<gdigrab 参数>（仅 Windows，如 gdigrab://desktop 或 gdigrab://title=xxx）、
//   http(s)://、本地文件
//   avudp://<ip>:<port>[,mcast_if:<IP>][,key:<s>] avudp 收流，只认 mcast_if: 和 key:
//       端口前不给 ip = 只听该端口（收广播）；224~239 按组播 join。
//       编解码/帧率/声道来自发端 meta 流的 SDP，不用在这里配；key 必须与发端一致。
//   avudponffp2p://[<对端 uuid>@]<信令主机>[:端口][,...]   avudp on ffp2p（无 ip:port）
//       没有 @ = 发端（server），有 @ = 收端（client，@ 前是要连的摄像机 uuid）；
//       凭证用 init_params 的 ffp2p_dtoken: 给（不进 URL）；p2p 是 1:1，不支持组播。
//   ffrdponffp2p://<对端 uuid>@<信令主机>[:端口][,...]   ffrdp 可靠流 on ffp2p（只会是收端）
//       @ 前是要连的摄像机 uuid；帧格式（TLV）/SDP 规则见 ffrdpsrc.h。凭证同上（ffp2p_dtoken:）。
//       连上立刻发 KEYREQ 要 IDR（服务端收到就转 vcap_request_idr），不用等下一个自然 I 帧。
//   ffrdp://<ip>:<端口>   ffrdp 直连收流（收端角色固定，进库前由 ffrdpsrc 翻成 ffrdpc://）。
//       服务端是 ipcam-app 的 ffrdpd，s_url=ffrdp://0.0.0.0:<端口>；不补 mss、不用凭证。
// 注意：走 avudp / p2p / ffrdp 时环形缓冲固定为 256KB（i_use_avio 只用来调大它，不用设也照样能播）。
void* player_init(void *params, PFN_PLAYER_CB callback, void *cbctx);
void  player_exit(void *ctx);

// 应用回调对接 helper：把 fanplayer 的 dxva2 零拷贝请求转给渲染端（libhw vdev），在 PFN_PLAYER_CB 中
// 直接转发这两个消息即可：
//   case PLAYER_VDEV_GET_D3D_DEVMGR:
//   case PLAYER_VDEV_POST_SURFACE:
//       return player_vdev_handle_dxva2_hwaccel(app->vdev, msg, buf, len);
// 返回 1 成功 / 0 失败（失败时 fanplayer 自动回退软件下载渲染）。
long  player_vdev_handle_dxva2_hwaccel(void *vdev, int msg, void *buf, int len);

long  player_set (void *ctx, char *key, void *val);
long  player_get (void *ctx, char *key, void *val);
void  player_dump(void *ctx, char *str, int len, int page);

#define PLAYER_KEY_MEDIA_DURATION ((char*)1)   // get only, get the media duration
#define PLAYER_KEY_MEDIA_POSITION ((char*)2)   // set/get, get current play position, set: 1 - step forward, -1 - step backward, other - seek position in ms unit
#define PLAYER_KEY_VIDEO_WIDTH    ((char*)3)   // get only, get video width
#define PLAYER_KEY_VIDEO_HEIGHT   ((char*)4)   // get only, get video height
#define PLAYER_KEY_VERSION        "s_version"  // get only, get fanplayer version string
#define PLAYER_KEY_URL            "s_url"      // set/get, url to play, note: url should be using utf-8 encoding, supported forms see "s_url 支持的形式" above
#define PLAYER_KEY_STATE          "i_state"    // set/get, set: 0 - stop, 1 - start, 2 - pause, 4 - restart, get: 0 - stopped, 1 - running, 2 - paused; pause ignored for live stream
#define PLAYER_KEY_RECFILE        "s_recfile"  // set/get, recording file name, set NULL to stop
#define PLAYER_KEY_RECORDING      "i_recording"// get only, get is recording or not
#define PLAYER_KEY_SPEED          "i_speed"    // set/get, playback speed [10, 300] %
#define PLAYER_KEY_STRETCH        "i_stretch"  // set/get, video display stretch or letterbox
#define PLAYER_KEY_SNAPSHOT       "s_snapshot" // set only, to take a snapshot, .jpg & .png file supported
#define PLAYER_KEY_AVSYNC_MODE    "i_avts_sync_mode" // set/get, audio & video sync mode, 0 - auto, 1 - file mode, 2 - live mode without avts sync, 3 - live mode with avts sync; live stream default = 2 when not set
#define PLAYER_KEY_AUDIO_NPKT     "i_audio_buf_npkt" // set/get, audio packet buffer size
#define PLAYER_KEY_VIDEO_NPKT     "i_video_buf_npkt" // set/get, video packet buffer size
#define PLAYER_KEY_STEP           "i_step"           // set only, 1 - step forward one frame, -1 - step backward one frame (keeps paused)
#define PLAYER_KEY_VOLUME         "i_volume"         // set/get, software volume in dB, range [-30, +12], 0 = 0dB
#define PLAYER_KEY_SPEED_TYPE     "i_speed_type"     // set/get, 0 - speed by resample (pitch changes), 1 - sonic (pitch unchanged)
#define PLAYER_KEY_SRC_RECT       "s_src_rect"       // set/get, source crop rect "x,y,w,h" in pixels, NULL/""/"0,0,0,0" restore full picture; get writes int[4]
#define PLAYER_KEY_DATARATE       "i_datarate"       // get only, data rate in bytes/s; if val != NULL writes int[3] = {audio, video, total}, return total
#define PLAYER_KEY_VIDEO_CODEC    "s_video_codec"    // get only, get video codec name string, e.g. "h264"
#define PLAYER_KEY_VIDEO_FPS      "i_video_fps"      // get only, get video frame rate (may be 0 if unknown)
#define PLAYER_KEY_HWDEC          "s_hwdec"          // get only, get active hardware decoder name (empty string if software decoding)
#define PLAYER_KEY_REDRAW         "i_redraw"         // set only, redraw last video frame (e.g. after window resize while paused)
#define PLAYER_KEY_REMOTE_CTRL    "p_remote_ctrl"    // set only, send remote control payload (ffrdp/avudp ctrl): val = PLAYER_REMOTE_CTRL*
#define PLAYER_KEY_LIVE           "i_live"           // get only, 1 = live stream (rtsp/rtmp/ffrdp/avudp), pause disabled, default avts sync mode 2

#define PLAYER_REMOTE_MOUSE_SPEED_DEFAULT 65
#define PLAYER_REMOTE_MOUSE_SPEED_MIN     10
#define PLAYER_REMOTE_MOUSE_SPEED_MAX    500
#define PLAYER_KEY_REMOTE_MOUSE_SPEED  "i_remote_mouse_speed" // set/get, remote control mouse speed in percent, range [10, 500], default 65

// PLAYER_KEY_REMOTE_CTRL 的取值：data 指向控制载荷（payload[0] = 2 鼠标 / 3 键盘），len ∈ [1, 64]。
typedef struct {
    void *data;
    int   len;
} PLAYER_REMOTE_CTRL;

#if defined(__cplusplus) || defined(c_plusplus)
}
#endif

#endif
