#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "fanplayer.h"

#ifdef WITH_LIBAVDEV
#include "libavdev/adev.h"
#include "libavdev/vdev.h"
#include "libavdev/idev.h"
#endif

#ifdef WITH_LIBHW
#include "libhw/adev.h"
#include "libhw/vdev.h"
#include "libhw/idev.h"
#endif

#define ADEV_SAMPRATE    48000
#define ADEV_CHANNELS    2
#define ADEV_FRAME_SIZE (ADEV_SAMPRATE / 20)
#define ADEV_FRAME_NUM   8

#ifdef WIN32
#include <windows.h>
// hwnd 用 void* 而不是 HWND：非 Windows 平台上没有 HWND 这个类型（那是 windows.h 里的句柄），
// 而调用点两边共用一段代码，签名必须平台中立 —— HWND 只在 Windows 实现里出现。
static int open_file_dialog(void *hwnd, char *name, int len)
{
    wchar_t file[256] = L"";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize     = sizeof(ofn);
    ofn.hwndOwner       = (HWND)hwnd;
    ofn.lpstrFilter     = L"AVI Files (*.avi)\0*.avi\0FLV Files (*.flv)\0*.flv\0MP3 Files (*.mp3)\0*.mp3\0MP4 Files (*.mp4)\0*.mp4\0All Files (*.*)\0*.*\0\0";
    ofn.nFilterIndex    = 4;
    ofn.lpstrFile       = file;
    ofn.nMaxFile        = sizeof(file) / sizeof(file[0]);
    ofn.lpstrFileTitle  = NULL;
    ofn.lpstrInitialDir = NULL;
    ofn.lpstrTitle      = L"Open File";
    ofn.Flags           = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_LONGNAMES | OFN_PATHMUSTEXIST;
    ofn.lpstrDefExt     = NULL;
    if (!GetOpenFileNameW(&ofn)) return -1;
    WideCharToMultiByte(CP_UTF8, 0, file, -1, name, len, NULL, NULL);
    return 0;
}
#else
// 非 Windows 没有系统文件对话框，'O' 键直接当作"取消"
static int open_file_dialog(void *hwnd, char *name, int len)
{
    (void)hwnd; (void)name; (void)len;
    return -1;
}
#endif

#ifndef VK_CONTROL
#define VK_CONTROL    0x11
#endif
#ifndef VK_UP
#define VK_UP         0x26
#endif
#ifndef VK_DOWN
#define VK_DOWN       0x28
#endif
#ifndef VK_OEM_PLUS
#define VK_OEM_PLUS   0xBB
#endif
#ifndef VK_OEM_COMMA
#define VK_OEM_COMMA  0xBC
#endif
#ifndef VK_OEM_MINUS
#define VK_OEM_MINUS  0xBD
#endif
#ifndef VK_OEM_PERIOD
#define VK_OEM_PERIOD 0xBE
#endif

typedef struct {
    void *adev;
    void *vdev;
    void *idev;
    FILE *fp;
    void *player;
    int   playing;
    int   datarate_show;    // print datarate log every 2s (toggled by Ctrl+I)
    int   surf_w, surf_h;   // surface 0 pixel size (from PLAYER_VDEV_LOCK)
    int   sel_active;       // right button drag selection active
    int   sel_x0, sel_y0, sel_x1, sel_y1; // selection in surface 0 pixel coords
} MYAPP;

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
static char* gen_file_name(char *name, int len, char *ext)
{
    time_t tt = time(NULL);
    struct tm tm;
#ifdef WIN32
    localtime_s(&tm, &tt);  // MSVC/mingw：localtime_s(struct tm*, const time_t*)
#else
    localtime_r(&tt, &tm);  // POSIX：参数顺序相反，且没有 _s 版本
#endif
    snprintf(name, len, "rec-%d-%02d-%02d-%02d%02d%02d.%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ext);
    return name;
}

static void update_surface_layout(MYAPP *app)
{
    int vw  = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH , NULL);
    int vh  = (int)player_get(app->player, PLAYER_KEY_VIDEO_HEIGHT, NULL);
    int max = vw > vh ? vw : vh;
    char str[160];
    if (max <= 0) return;
    snprintf(str, sizeof(str), "sw:%f,sh:%f", vw * 20.0 / max, vh * 20.0 / max);
    vdev_set(app->vdev, VDEV_KEY_SURFACE_PARAMS, str);
    // surface 2 (last surface, alpha blended) is used for right button selection box
    snprintf(str, sizeof(str), "pixfmt:argb,parent:-1,sw:%f,sh:%f,sx:center,sy:center", vw * 20.0 / max, vh * 20.0 / max);
    vdev_set(app->vdev, "s_surface_params2", str);
}

static void overlay_sel_rect(MYAPP *app, int active)
{
    BMP *bmp = vdev_lock(app->vdev, 2);
    if (!bmp || !bmp->pdata) return;
    int i, j;
    for (i = 0; i < bmp->height; i++) memset((uint8_t*)bmp->pdata + i * bmp->stride, 0, bmp->width * 4);
    if (active) {
        int x0 = app->sel_x0 < app->sel_x1 ? app->sel_x0 : app->sel_x1;
        int y0 = app->sel_y0 < app->sel_y1 ? app->sel_y0 : app->sel_y1;
        int x1 = app->sel_x0 > app->sel_x1 ? app->sel_x0 : app->sel_x1;
        int y1 = app->sel_y0 > app->sel_y1 ? app->sel_y0 : app->sel_y1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > bmp->width  - 1) x1 = bmp->width  - 1;
        if (y1 > bmp->height - 1) y1 = bmp->height - 1;
        if (x1 > x0 && y1 > y0) {
            const uint32_t color = 0xC0FFFF00; // ARGB: semi-transparent yellow border
            for (i = y0; i <= y1; i++) {
                uint32_t *row = (uint32_t*)((uint8_t*)bmp->pdata + i * bmp->stride);
                for (j = x0; j <= x1; j++) {
                    if (i - y0 < 2 || y1 - i < 2 || j - x0 < 2 || x1 - j < 2) row[j] = color;
                }
            }
        }
    }
    vdev_unlock(app->vdev, 2);
}

static int sel_to_src_rect(MYAPP *app, int rect[4])
{
    int r[4] = {0};
    player_get(app->player, PLAYER_KEY_SRC_RECT, r);
    int vw = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH , NULL);
    int vh = (int)player_get(app->player, PLAYER_KEY_VIDEO_HEIGHT, NULL);
    int cx = r[0], cy = r[1], cw = r[2], ch = r[3];
    int sw = app->surf_w, sh = app->surf_h;
    if (vw <= 0 || vh <= 0 || sw <= 0 || sh <= 0) return -1;
    if (cw <= 0 || ch <= 0 || cx < 0 || cy < 0 || cx + cw > vw || cy + ch > vh) { cx = cy = 0; cw = vw; ch = vh; }
    int dx = 0, dy = 0, dw = sw, dh = sh;
    if (!player_get(app->player, PLAYER_KEY_STRETCH, NULL)) {
        if (cw * sh > ch * sw) { dw = sw & ~7; dh = (sw * ch / cw) & ~7; }
        else                   { dh = sh & ~7; dw = (sh * cw / ch) & ~7; }
        dx = (sw - dw) / 2; dy = (sh - dh) / 2;
    }
    if (dw <= 0 || dh <= 0) return -1;
    int x0 = app->sel_x0, y0 = app->sel_y0, x1 = app->sel_x1, y1 = app->sel_y1, t;
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { t = y0; y0 = y1; y1 = t; }
    int vx0 = cx + (x0 - dx) * cw / dw;
    int vy0 = cy + (y0 - dy) * ch / dh;
    int vx1 = cx + (x1 - dx) * cw / dw;
    int vy1 = cy + (y1 - dy) * ch / dh;
    if (vx0 < cx) vx0 = cx;
    if (vy0 < cy) vy0 = cy;
    if (vx1 > cx + cw) vx1 = cx + cw;
    if (vy1 > cy + ch) vy1 = cy + ch;
    if (vx1 - vx0 < 16 || vy1 - vy0 < 16) return -1;
    rect[0] = vx0; rect[1] = vy0; rect[2] = vx1 - vx0; rect[3] = vy1 - vy0;
    return 0;
}

static void player_toggle_pause(MYAPP *app)
{
    int playing = (int)player_get(app->player, PLAYER_KEY_STATE, NULL) == 1;
    // PLAYER_KEY_* 的值一律按 intptr_t 传指针（32 位/64 位都对），不能直接 (void*)整数
    player_set(app->player, PLAYER_KEY_STATE, (void*)(intptr_t)(playing ? 2 : 1));
}

static void player_toggle_record(MYAPP *app)
{
    char file[256];
    if (player_get(app->player, PLAYER_KEY_RECORDING, NULL)) {
        player_set(app->player, PLAYER_KEY_RECFILE, NULL);
        printf("recording stopped\n");
    } else {
        gen_file_name(file, sizeof(file), "avi");
        player_set(app->player, PLAYER_KEY_RECFILE, file);
        printf("recording started: %s\n", file);
    }
    fflush(stdout);
}

static void player_take_snapshot(MYAPP *app)
{
    char file[256];
    gen_file_name(file, sizeof(file), "png");
    player_set(app->player, PLAYER_KEY_SNAPSHOT, file);
    printf("snapshot: %s\n", file);
    fflush(stdout);
}

static void player_adjust_speed(MYAPP *app, int delta)
{
    int speed = (int)player_get(app->player, PLAYER_KEY_SPEED, NULL) + delta;
    if (speed < 10)  speed = 10;
    if (speed > 300) speed = 300;
    player_set(app->player, PLAYER_KEY_SPEED, (void*)(intptr_t)speed);
    printf("speed value: %d%%\n", speed);
    fflush(stdout);
}

static void player_toggle_speed_type(MYAPP *app)
{
    int type = !player_get(app->player, PLAYER_KEY_SPEED_TYPE, NULL);
    player_set(app->player, PLAYER_KEY_SPEED_TYPE, (void*)(intptr_t)type);
    printf("speed type: %s\n", type ? "sonic" : "swresample");
    fflush(stdout);
}

static void player_step(MYAPP *app, int dir)
{
    player_set(app->player, PLAYER_KEY_STEP, (void*)(intptr_t)dir);
    printf("step %s\n", dir > 0 ? "forward" : "backward");
    fflush(stdout);
}

static void player_open_dialog(MYAPP *app)
{
    char file[256];
    // vdev_get 返回 long（句柄/整数一律 long 传），要经 intptr_t 才能转指针
    if (0 == open_file_dialog((void*)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL), file, sizeof(file))) {
        player_set(app->player, PLAYER_KEY_URL, file);
        player_set(app->player, PLAYER_KEY_STATE, (void*)4);
    }
}

static long my_idev_cb(void *cbctx, int type, void *buf, int len)
{
    MYAPP *app  = cbctx;
    IDEV  *idev = buf;
    switch (type) {
    case IDEV_CALLBACK_KEY_EVENT:
        if (buf) {
            int ctrl = app->idev ? idev_getkey(app->idev, VK_CONTROL) : 0;
            if (ctrl) {
                // 与 v1.9 testplayer（player.rc 的 accelerator）保持一致：全部为 Ctrl 组合键
                // v1.9 的 Ctrl+A/V(切流)、Ctrl+D(清晰度)、Ctrl+E(效果)、Ctrl+L(livedesk)、
                // Ctrl+M(视频模式)、Ctrl+R(渲染类型)、Ctrl+W(窗口适配)、Ctrl+X(旋转)、Ctrl+Y(目标检测)
                // 在 v2 中暂无对应能力，不处理。
                switch (len) {
                case 'O':     player_open_dialog(app);       break;
                case VK_DOWN: player_adjust_speed(app, -10); break;
                case VK_UP:   player_adjust_speed(app, +10); break;
                case 'T':     player_toggle_speed_type(app); break;
                case 'C':     player_toggle_record(app);     break;
                case 'I':
                    app->datarate_show = !app->datarate_show;
                    printf("datarate: %s\n", app->datarate_show ? "on" : "off");
                    fflush(stdout);
                    break;
                case 'B':     player_step(app, -1);      break;
                case 'F':     player_step(app, +1);      break;
                case 'S':     player_take_snapshot(app); break;
                case '0':     player_set(app->player, PLAYER_KEY_SRC_RECT, NULL); break; // reset zoom
                }
            } else {
                // 无修饰键的快捷操作（空格播放/暂停、, . 单步等）
                switch (len) {
                case ' ':
                    player_toggle_pause(app);
                    break;
                case 'S': player_set(app->player, PLAYER_KEY_STRETCH, (void*)(intptr_t)(!player_get(app->player, PLAYER_KEY_STRETCH, NULL))); break;
                case VK_OEM_MINUS: player_adjust_speed(app, -10); break;
                case VK_OEM_PLUS:  player_adjust_speed(app, +10); break;
                case 'R': player_toggle_record(app); break;
                case 'P': player_take_snapshot(app); break;
                case 'O': player_open_dialog(app);   break;
                case '0': player_set(app->player, PLAYER_KEY_SRC_RECT, NULL); break; // reset zoom
                // 注意：Windows 下 , . 的 wParam 是 VK_OEM_COMMA(0xBC) / VK_OEM_PERIOD(0xBE)，不是 ASCII ',' '.'
                case VK_OEM_COMMA:  player_step(app, -1); break;
                case VK_OEM_PERIOD: player_step(app, +1); break;
                }
            }
        }
        break;
    case IDEV_CALLBACK_MOUSE_MOVE:
        if (idev && app->sel_active && (idev->curr_mouse_btns & 4)) {
            app->sel_x1 = idev->curr_mouse_x;
            app->sel_y1 = idev->curr_mouse_y;
            overlay_sel_rect(app, 1);
        }
        if (idev && idev->curr_mouse_y > vdev_get(app->vdev, VDEV_KEY_HEIGHT, NULL) - 16 && (idev->curr_mouse_btns & 1)) {
            uint32_t duration = (intptr_t)player_get(app->player, PLAYER_KEY_MEDIA_DURATION, NULL);
            player_set(app->player, PLAYER_KEY_MEDIA_POSITION, (void*)(duration * idev->curr_mouse_x / (intptr_t)vdev_get(app->vdev, VDEV_KEY_WIDTH, NULL)));
        }
        break;
    case IDEV_CALLBACK_MOUSE_LBTNDOWN:
        if (idev && idev->curr_mouse_y > vdev_get(app->vdev, VDEV_KEY_HEIGHT, NULL) - 16 && (idev->curr_mouse_btns & 1)) {
            uint32_t duration = (intptr_t)player_get(app->player, PLAYER_KEY_MEDIA_DURATION, NULL);
            player_set(app->player, PLAYER_KEY_MEDIA_POSITION, (void*)(duration * idev->curr_mouse_x / (intptr_t)vdev_get(app->vdev, VDEV_KEY_WIDTH, NULL)));
        } else if (idev && (idev->curr_mouse_btns & 1)) {
            // 与 v1.9 一致：单击画面切换播放/暂停
            player_toggle_pause(app);
        }
        break;
    case IDEV_CALLBACK_MOUSE_RBTNDOWN:
        if (idev) {
            app->sel_active = 1;
            app->sel_x0 = app->sel_x1 = idev->curr_mouse_x;
            app->sel_y0 = app->sel_y1 = idev->curr_mouse_y;
            overlay_sel_rect(app, 1);
        }
        break;
    case IDEV_CALLBACK_MOUSE_RBTNUP:
        if (app->sel_active) {
            int rect[4];
            app->sel_active = 0;
            if (idev) { app->sel_x1 = idev->curr_mouse_x; app->sel_y1 = idev->curr_mouse_y; }
            overlay_sel_rect(app, 0);
            if (sel_to_src_rect(app, rect) == 0) {
                char str[64];
                snprintf(str, sizeof(str), "%d,%d,%d,%d", rect[0], rect[1], rect[2], rect[3]);
                player_set(app->player, PLAYER_KEY_SRC_RECT, str);
            } else {
                player_set(app->player, PLAYER_KEY_SRC_RECT, NULL); // right click without drag: restore full picture
            }
        }
        break;
    }
    return 0;
}

static void bar(BMP *bmp, int x, int y, int w, int h, int c)
{
    uint32_t *p = (uint32_t*)bmp->pdata + y * bmp->width + x;
    int  i, j;
    for (i = 0; i < h; i++) {
        for (j = 0; j < w; j++) *p++ = c;
        p += bmp->width - w;
    }
}
#endif

static long my_player_cb(void *cbctx, int msg, void *buf, int len)
{
    MYAPP *app = cbctx;
    switch (msg) {
    case PLAYER_OPEN_SUCCESS: {
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
            update_surface_layout(app);
#endif
            player_set(app->player, PLAYER_KEY_STATE, (void*)1);
        }
        break;
    case PLAYER_VIDEO_RESIZED:
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
        update_surface_layout(app);
#endif
        break;
    case PLAYER_PLAY_COMPLETED:
        printf("play completed !\n");
        break;
    case PLAYER_AVIO_READ:
        return app->fp ? fread(buf, 1, len, app->fp) : 0;
    case PLAYER_AVIO_SEEK:
        if (!app->fp) break;
        if (len == 0x10000) { // get file size
            size_t cur = ftell(app->fp);
            fseek(app->fp, 0  , SEEK_END);
            *(int64_t*)buf = ftell(app->fp);
            fseek(app->fp, cur, SEEK_SET);
        } else {
            fseek(app->fp, *(int64_t*)buf, len);
        }
        break;
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    case PLAYER_ADEV_SAMPRATE:
        return ADEV_SAMPRATE;
    case PLAYER_ADEV_CHANNELS:
        return ADEV_CHANNELS;
    case PLAYER_AVSYNC_DELTA:
        return 1000 * ADEV_FRAME_SIZE * ADEV_FRAME_NUM / ADEV_SAMPRATE;
    case PLAYER_ADEV_WRITE:
        adev_play(app->adev, buf, len, 100);
        break;
    case PLAYER_VDEV_LOCK: {
            BMP     *bmp  = vdev_lock(app->vdev, 0);
            SURFACE *surf = buf;
            surf->w       = bmp ? bmp->width  : 0;
            surf->h       = bmp ? bmp->height : 0;
            surf->data    = bmp ? bmp->pdata  : NULL;
            surf->stride  = bmp ? bmp->stride : 0;
            surf->format  = SURFACE_FMT_RGB32;
            surf->cdepth  = bmp ? bmp->cdepth : 32;
            app->surf_w   = surf->w;
            app->surf_h   = surf->h;
        }
        break;
    case PLAYER_VDEV_UNLOCK:
        vdev_unlock(app->vdev, 0);
        vdev_render(app->vdev);
        break;
    case PLAYER_VDEV_GET_D3D_DEVMGR: {
#ifdef WIN32
            // dxva2 零拷贝：把 libhw vdev 的 D3D9 设备上创建的 IDirect3DDeviceManager9 交给 fanplayer
            if (!app->vdev || !buf || len < (int)sizeof(void*)) return 0;
            void *devmgr = NULL;
            if (vdev_get(app->vdev, VDEV_KEY_D3D_DEVMGR, &devmgr) == 0 && devmgr) {
                *(void**)buf = devmgr;
                return 1;
            }
#endif
        }
        break;
    case PLAYER_VDEV_POST_SURFACE: {
#ifdef WIN32
            // dxva2 零拷贝：外部解码表面（IDirect3DSurface9*）直接提交 vdev GPU 呈现
            EXTERNAL_SURFACE *ext = buf;
            if (!app->vdev || !ext || !ext->surface) return 0;
            if (vdev_post_surface(app->vdev, 0, ext->surface, ext->width, ext->height,
                                  ext->src_x, ext->src_y, ext->src_w, ext->src_h, ext->stretch) != 0) {
                return 0; // fallback to fanplayer software download path
            }
            vdev_render(app->vdev);
            {
                static int zc_logged = 0;
                if (!zc_logged) {
                    zc_logged = 1;
                    printf("dxva2 zero-copy: external surface %dx%d (crop %dx%d) rendered by vdev\n",
                        ext->width, ext->height, ext->src_w, ext->src_h);
                    fflush(stdout);
                }
            }
            return 1;
#endif
        }
        break;
#endif
    }
    return 0;
}

int main(int argc, char *argv[])
{
    MYAPP myapp     = {};
    char  url[256]  = "";
    char *initparams= "";
    int   i;

    for (i = 1; i < argc; i++) {
        if (strstr(argv[i], "--init_params=") == argv[i]) initparams = argv[i] + sizeof("--init_params=") - 1;
        else strncpy(url, argv[i], sizeof(url) - 1);
    }
    if (strlen(url) == 0) {
        if (open_file_dialog(NULL, url, sizeof(url)) != 0) return 0;
    }

    printf("url   : %s\n", url       );
    printf("params: %s\n", initparams);

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    char str[256];
    snprintf(str, sizeof(str), "samprate:%d,chnnum:%d,frmsize:%d,frmnum:%d", ADEV_SAMPRATE, ADEV_CHANNELS, ADEV_FRAME_SIZE, ADEV_FRAME_NUM);
    myapp.adev = adev_init(str, NULL, NULL);
    snprintf(str, sizeof(str), "title:fanplayer,surfaces:3,resize,show");
    myapp.vdev = vdev_init(str, my_idev_cb, &myapp);
    vdev_set(myapp.vdev, "s_surface_params1", "parent:-1,sw:0.999999,sh:3,sx:center,sy:-0.0000000000001");
    myapp.idev = (void*)vdev_get(myapp.vdev, VDEV_KEY_IDEV, NULL);
#endif

    if (initparams && strstr(initparams, "i_use_avio")) myapp.fp = fopen(url, "rb");
    myapp.player = player_init(initparams, my_player_cb, &myapp);
    player_set(myapp.player, PLAYER_KEY_URL  , url     );
    player_set(myapp.player, PLAYER_KEY_STATE, (void*)1);

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    myapp.datarate_show = 1;
    int datarate_tick = 0;
    while (vdev_get(myapp.vdev, VDEV_KEY_STATE, NULL) != VDEV_CALLBACK_VDEV_CLOSED) {
        BMP *bmp = vdev_lock(myapp.vdev, 1);
        if (bmp) {
            uint32_t duration = (intptr_t)player_get(myapp.player, PLAYER_KEY_MEDIA_DURATION, NULL);
            uint32_t position = (intptr_t)player_get(myapp.player, PLAYER_KEY_MEDIA_POSITION, NULL);
            uint32_t w = bmp->width * position / (duration ? duration : 1);
            w = w < bmp->width ? w : bmp->width;
            bar(bmp, 0, 0, w, bmp->height, 0xFF8800);
            bar(bmp, w, 0, bmp->width - w, bmp->height, 0);
            vdev_unlock(myapp.vdev, 1);
            vdev_render(myapp.vdev);
        }
        // 每 2s 打印一次码率统计（与 v1.9 Ctrl+I 的 2000ms 定时器一致），Ctrl+I 开关
        if (++datarate_tick >= 20) {
            datarate_tick = 0;
            if (myapp.datarate_show && player_get(myapp.player, PLAYER_KEY_STATE, NULL) != 0) {
                int r[3] = {0, 0, 0};
                player_get(myapp.player, PLAYER_KEY_DATARATE, r);
                printf("datarate: audio=%d video=%d total=%d B/s (%.1f KB/s)\n", r[0], r[1], r[2], r[2] / 1024.0);
                fflush(stdout);
            }
        }
        usleep(100 * 1000);
    }
#endif

    player_exit(myapp.player);
    if (myapp.fp) fclose(myapp.fp);

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    vdev_exit(myapp.vdev);
    adev_exit(myapp.adev);
#endif
    return 0;
}
