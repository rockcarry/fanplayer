#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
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
static int open_file_dialog_std(void *hwnd, char *name, int len)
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
    // 允许直接输入网络流地址（rtsp://... 等）：OFN_FILEMUSTEXIST/OFN_PATHMUSTEXIST 会把 URL 当本地路径校验并报错，
    // 改用 OFN_NOVALIDATE 跳过路径校验；本地文件是否存在交给播放器打开时报错。
    ofn.Flags           = OFN_HIDEREADONLY | OFN_LONGNAMES | OFN_NOVALIDATE;
    ofn.lpstrDefExt     = NULL;
    if (!GetOpenFileNameW(&ofn)) return -1;
    if (!file[0]) return -1;
    WideCharToMultiByte(CP_UTF8, 0, file, -1, name, len, NULL, NULL);
    // 输入 URL（rtsp://...）时公共对话框会把相对写法拼上当前目录前缀
    // （如 "C:\\Users\\xxx\\Documents\\rtsp://host/path"），把 scheme 之前的路径前缀剥掉。
    {
        char *p = strstr(name, "://");
        if (p) {
            char *s = p;
            while (s > name) {
                char c = s[-1];
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '+' || c == '-' || c == '.') s--;
                else break;
            }
            if (s < p && ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z')) &&
                (s == name || s[-1] == '\\' || s[-1] == '/')) {
                memmove(name, s, strlen(s) + 1);
            }
        }
    }
    return 0;
}

// ---------- 最近打开的 5 个 URL/文件 ----------
// 保存到 fanplayer.exe 同目录的 fanplayer_recent.txt（UTF-8，一行一条，新的在前）；
// exe 目录不可写时退回 %LOCALAPPDATA%\fanplayer\recent.txt。
#define RECENT_MAX      5
#define RECENT_ITEM_LEN 512

static wchar_t g_recent_path[MAX_PATH + 128];
static int     g_recent_path_ready;
static void   *g_recent_dlg_ctx;

static int recent_get_path_w(wchar_t *path, int cap)
{
    if (!g_recent_path_ready) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        g_recent_path_ready = 1;
        if (n > 0 && n < MAX_PATH) {
            wchar_t *p = wcsrchr(exe, L'\\');
            if (p) {
                *(p + 1) = 0;
                if (wcslen(exe) + 32 < (size_t)(sizeof(g_recent_path) / sizeof(g_recent_path[0]))) {
                    wcscpy(g_recent_path, exe);
                    wcscat(g_recent_path, L"fanplayer_recent.txt");
                }
            }
        }
        if (!g_recent_path[0]) wcscpy(g_recent_path, L"fanplayer_recent.txt");
        // exe 目录可写就直接用；不可写（如 Program Files）退回用户目录
        {
            HANDLE h = CreateFileW(g_recent_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            } else {
                wchar_t la[512];
                DWORD ln = GetEnvironmentVariableW(L"LOCALAPPDATA", la, 512);
                if (!ln || ln >= 512) ln = GetEnvironmentVariableW(L"APPDATA", la, 512);
                if (ln && ln < 512) {
                    wchar_t dir[MAX_PATH + 128];
                    wcscpy(dir, la);
                    if (wcslen(dir) + 32 < (size_t)(sizeof(dir) / sizeof(dir[0]))) {
                        wcscat(dir, L"\\fanplayer");
                        CreateDirectoryW(dir, NULL);
                        wcscpy(g_recent_path, dir);
                        wcscat(g_recent_path, L"\\recent.txt");
                    }
                }
            }
        }
    }
    if (!g_recent_path[0]) return -1;
    if ((int)wcslen(g_recent_path) >= cap) return -1;
    wcscpy(path, g_recent_path);
    return 0;
}

static int recent_load(char items[RECENT_MAX][RECENT_ITEM_LEN])
{
    wchar_t path[MAX_PATH + 128];
    char    raw[RECENT_MAX * RECENT_ITEM_LEN + 8];
    DWORD   got = 0;
    char   *p;
    int     n = 0;

    if (recent_get_path_w(path, MAX_PATH + 128) != 0) return 0;
    {
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return 0;
        ReadFile(h, raw, sizeof(raw) - 1, &got, NULL);
        CloseHandle(h);
    }
    raw[got] = 0;
    p = raw;
    while (*p && n < RECENT_MAX) {
        char *e = strchr(p, '\n');
        int   l  = e ? (int)(e - p) : (int)strlen(p);
        int   s  = 0;
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == '\n' || p[l - 1] == ' ' || p[l - 1] == '\t')) l--;
        while (s < l && (p[s] == ' ' || p[s] == '\t')) s++;
        l -= s;
        if (l > 0) {
            if (l > RECENT_ITEM_LEN - 1) l = RECENT_ITEM_LEN - 1;
            memcpy(items[n], p + s, (size_t)l);
            items[n][l] = 0;
            n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n;
}

static void recent_save(char items[RECENT_MAX][RECENT_ITEM_LEN], int n)
{
    wchar_t path[MAX_PATH + 128];
    char    buf[RECENT_MAX * RECENT_ITEM_LEN + 32];
    int     off = 0;
    int     i;

    if (recent_get_path_w(path, MAX_PATH + 128) != 0) return;
    for (i = 0; i < n && i < RECENT_MAX; i++) {
        int r = snprintf(buf + off, sizeof(buf) - (size_t)off, "%s\n", items[i]);
        if (r <= 0 || off + r >= (int)sizeof(buf)) break;
        off += r;
    }
    {
        DWORD  wr = 0;
        HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return;
        WriteFile(h, buf, (DWORD)off, &wr, NULL);
        CloseHandle(h);
    }
}

static void recent_add(const char *url)
{
    char items[RECENT_MAX][RECENT_ITEM_LEN];
    char cur[RECENT_ITEM_LEN];
    int  n, i, j;

    if (!url || !url[0]) return;
    snprintf(cur, sizeof(cur), "%s", url);
    for (i = 0; cur[i]; i++) if (cur[i] == '\r' || cur[i] == '\n') cur[i] = 0;
    if (!cur[0]) return;

    n = recent_load(items);
    j = -1;
    for (i = 0; i < n; i++) {
        if (_stricmp(items[i], cur) == 0) { j = i; break; }
    }
    if (j < 0) {
        if (n < RECENT_MAX) n++;
        j = n - 1;
    }
    for (i = j; i > 0; i--) memcpy(items[i], items[i - 1], RECENT_ITEM_LEN);
    snprintf(items[0], RECENT_ITEM_LEN, "%s", cur);
    recent_save(items, n);
}

// ---------- Windows 打开对话框：显示最近 5 个文件/URL，可输入 URL 或点 Browse 用系统对话框 ----------
#define RECENT_ID_LIST   1001
#define RECENT_ID_EDIT   1002
#define RECENT_ID_OPEN   1003
#define RECENT_ID_BROWSE 1004
#define RECENT_ID_CANCEL 1005

typedef struct {
    HWND  hwnd, list, edit, open, browse, cancel;
    HFONT font;
    int   dpi;
    int   nitems;
    int   done;      // 0 运行中，1 确定，-1 取消
    char  result[RECENT_ITEM_LEN];
    char  items[RECENT_MAX][RECENT_ITEM_LEN];
} RECENT_DLG;

// 按系统 DPI 把 96dpi 下的设计尺寸换算成像素，避免高 DPI 下文字被控件裁切
static int dlg_px(int dpi, int v)
{
    return MulDiv(v, dpi > 0 ? dpi : 96, 96);
}

static void wide_to_u8(const wchar_t *w, char *s, int scap)
{
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, scap, NULL, NULL);
}

static LRESULT CALLBACK recent_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    RECENT_DLG *d = (RECENT_DLG*)g_recent_dlg_ctx;
    switch (msg) {
    case WM_CREATE: {
        HINSTANCE hi = (HINSTANCE)GetModuleHandleW(NULL);
        int dpi, i;
        if (!d) return -1;
        d->hwnd = hwnd;
        dpi = d->dpi > 0 ? d->dpi : 96;
        d->font = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        {
            HWND st = CreateWindowExW(0, L"STATIC", L"Recent files / URLs:", WS_CHILD | WS_VISIBLE,
                                      dlg_px(dpi, 12), dlg_px(dpi, 8), dlg_px(dpi, 300), dlg_px(dpi, 22),
                                      hwnd, NULL, hi, NULL);
            if (d->font && st) SendMessageW(st, WM_SETFONT, (WPARAM)d->font, TRUE);
        }
        d->list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", NULL,
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                  dlg_px(dpi, 12), dlg_px(dpi, 32), dlg_px(dpi, 536), dlg_px(dpi, 160),
                                  hwnd, (HMENU)(INT_PTR)RECENT_ID_LIST, hi, NULL);
        if (d->font && d->list) SendMessageW(d->list, WM_SETFONT, (WPARAM)d->font, TRUE);
        {
            HWND st = CreateWindowExW(0, L"STATIC", L"URL or file path:", WS_CHILD | WS_VISIBLE,
                                      dlg_px(dpi, 12), dlg_px(dpi, 198), dlg_px(dpi, 300), dlg_px(dpi, 22),
                                      hwnd, NULL, hi, NULL);
            if (d->font && st) SendMessageW(st, WM_SETFONT, (WPARAM)d->font, TRUE);
        }
        d->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                  dlg_px(dpi, 12), dlg_px(dpi, 222), dlg_px(dpi, 536), dlg_px(dpi, 26),
                                  hwnd, (HMENU)(INT_PTR)RECENT_ID_EDIT, hi, NULL);
        if (d->font && d->edit) SendMessageW(d->edit, WM_SETFONT, (WPARAM)d->font, TRUE);
        d->open = CreateWindowExW(0, L"BUTTON", L"Open",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                  dlg_px(dpi, 310), dlg_px(dpi, 258), dlg_px(dpi, 70), dlg_px(dpi, 28),
                                  hwnd, (HMENU)(INT_PTR)RECENT_ID_OPEN, hi, NULL);
        d->browse = CreateWindowExW(0, L"BUTTON", L"Browse...",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                    dlg_px(dpi, 386), dlg_px(dpi, 258), dlg_px(dpi, 84), dlg_px(dpi, 28),
                                    hwnd, (HMENU)(INT_PTR)RECENT_ID_BROWSE, hi, NULL);
        d->cancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                    dlg_px(dpi, 476), dlg_px(dpi, 258), dlg_px(dpi, 72), dlg_px(dpi, 28),
                                    hwnd, (HMENU)(INT_PTR)RECENT_ID_CANCEL, hi, NULL);
        if (d->font) {
            if (d->open)   SendMessageW(d->open,   WM_SETFONT, (WPARAM)d->font, TRUE);
            if (d->browse) SendMessageW(d->browse, WM_SETFONT, (WPARAM)d->font, TRUE);
            if (d->cancel) SendMessageW(d->cancel, WM_SETFONT, (WPARAM)d->font, TRUE);
        }
        for (i = 0; i < d->nitems && d->list; i++) {
            wchar_t wbuf[RECENT_ITEM_LEN];
            if (MultiByteToWideChar(CP_UTF8, 0, d->items[i], -1, wbuf, RECENT_ITEM_LEN) > 0)
                SendMessageW(d->list, LB_ADDSTRING, 0, (LPARAM)wbuf);
        }
        if (d->list) SendMessageW(d->list, LB_SETCURSEL, 0, 0);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        int code = HIWORD(wp);
        if (!d) return 0;
        if (id == RECENT_ID_OPEN || id == IDOK) {
            wchar_t wbuf[RECENT_ITEM_LEN];
            wbuf[0] = 0;
            if (d->edit) GetWindowTextW(d->edit, wbuf, RECENT_ITEM_LEN);
            if (wbuf[0]) {
                wide_to_u8(wbuf, d->result, (int)sizeof(d->result));
            } else if (d->list) {
                int sel = (int)SendMessageW(d->list, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && sel < d->nitems)
                    snprintf(d->result, sizeof(d->result), "%s", d->items[sel]);
            }
            if (d->result[0]) d->done = 1;
        } else if (id == RECENT_ID_BROWSE) {
            char buf[RECENT_ITEM_LEN];
            if (open_file_dialog_std(hwnd, buf, sizeof(buf)) == 0 && buf[0]) {
                snprintf(d->result, sizeof(d->result), "%s", buf);
                d->done = 1;
            }
        } else if (id == RECENT_ID_CANCEL || id == IDCANCEL) {
            d->done = -1;
        } else if (id == RECENT_ID_LIST && code == LBN_SELCHANGE) {
            int sel = (int)SendMessageW(d->list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < d->nitems && d->edit) {
                wchar_t wbuf[RECENT_ITEM_LEN];
                if (MultiByteToWideChar(CP_UTF8, 0, d->items[sel], -1, wbuf, RECENT_ITEM_LEN) > 0)
                    SetWindowTextW(d->edit, wbuf);
            }
        } else if (id == RECENT_ID_LIST && code == LBN_DBLCLK) {
            int sel = (int)SendMessageW(d->list, LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < d->nitems) {
                snprintf(d->result, sizeof(d->result), "%s", d->items[sel]);
                d->done = 1;
            }
        }
        return 0;
    }
    case WM_CLOSE:
        if (d) d->done = -1;
        return 0;
    case WM_DESTROY:
        if (d && d->font) { DeleteObject(d->font); d->font = NULL; }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int open_file_dialog(void *owner, char *name, int len)
{
    static int    cls_ready;
    RECENT_DLG    dlg;
    DWORD         style   = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    DWORD         exstyle = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
    RECT          rc;
    int           w, h, x, y;

    memset(&dlg, 0, sizeof(dlg));
    dlg.nitems = recent_load(dlg.items);
    {
        HDC sdc = GetDC(NULL);
        dlg.dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
        if (sdc) ReleaseDC(NULL, sdc);
        if (dlg.dpi <= 0) dlg.dpi = 96;
    }
    if (!cls_ready) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = recent_dlg_proc;
        wc.hInstance     = GetModuleHandleW(NULL);
        wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"FanplayerOpenDlg";
        if (!RegisterClassExW(&wc)) return open_file_dialog_std(owner, name, len);
        cls_ready = 1;
    }
    rc.left = 0; rc.top = 0;
    rc.right  = dlg_px(dlg.dpi, 560);
    rc.bottom = dlg_px(dlg.dpi, 298);
    AdjustWindowRectEx(&rc, style, FALSE, exstyle);
    w = rc.right - rc.left;
    h = rc.bottom - rc.top;
    if (owner && IsWindow((HWND)owner)) {
        RECT orc;
        GetWindowRect((HWND)owner, &orc);
        x = orc.left + ((orc.right - orc.left) - w) / 2;
        y = orc.top + ((orc.bottom - orc.top) - h) / 2;
    } else {
        x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
        y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    g_recent_dlg_ctx = &dlg;
    dlg.hwnd = CreateWindowExW(exstyle, L"FanplayerOpenDlg", L"Open File", style,
                               x, y, w, h, (HWND)owner, NULL, GetModuleHandleW(NULL), NULL);
    if (!dlg.hwnd) {
        g_recent_dlg_ctx = NULL;
        return open_file_dialog_std(owner, name, len);
    }
    if (owner) EnableWindow((HWND)owner, FALSE);
    ShowWindow(dlg.hwnd, SW_SHOW);
    UpdateWindow(dlg.hwnd);
    SetForegroundWindow(dlg.hwnd);
    SetFocus(dlg.edit ? dlg.edit : dlg.hwnd);

    while (!dlg.done) {
        MSG  msg;
        BOOL r = GetMessageW(&msg, NULL, 0, 0);
        if (r <= 0) {
            if (r == 0) PostQuitMessage((int)msg.wParam);
            dlg.done = -1;
            break;
        }
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) { dlg.done = -1; continue; }
            if (msg.wParam == VK_RETURN) {
                SendMessageW(dlg.hwnd, WM_COMMAND, MAKEWPARAM(RECENT_ID_OPEN, BN_CLICKED), 0);
                continue;
            }
        }
        if (!IsDialogMessageW(dlg.hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    DestroyWindow(dlg.hwnd);
    g_recent_dlg_ctx = NULL;
    if (owner) {
        EnableWindow((HWND)owner, TRUE);
        SetForegroundWindow((HWND)owner);
    }
    if (dlg.done == 1 && dlg.result[0]) {
        snprintf(name, (size_t)len, "%s", dlg.result);
        return 0;
    }
    return -1;
}

static int ui_now_ms(void)
{
    return (int)GetTickCount();
}
#else
// 非 Windows 没有系统文件对话框，'O' 键直接当作"取消"
static int open_file_dialog(void *hwnd, char *name, int len)
{
    (void)hwnd; (void)name; (void)len;
    return -1;
}

static int ui_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}
#endif

#ifndef VK_CONTROL
#define VK_CONTROL    0x11
#endif
#ifndef VK_SHIFT
#define VK_SHIFT      0x10
#endif
#ifndef VK_MENU
#define VK_MENU       0x12
#endif
#ifndef VK_LMENU
#define VK_LMENU      0xA4
#define VK_RMENU      0xA5
#define VK_LCONTROL   0xA2
#define VK_RCONTROL   0xA3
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
#ifndef VK_ESCAPE
#define VK_ESCAPE     0x1B
#endif
#ifndef VDEV_KEY_RESIZE
#define VDEV_KEY_RESIZE "s_resize"
#endif

#define UI_TOP_BASE      40
#define UI_BOTTOM_BASE   78
#define UI_AUTOHIDE_MS   3000

#define COL_BAR_BG       0x990E1116u
#define COL_BAR_LINE     0xCC2A2F38u
#define COL_TEXT         0xFFF2F2F2u
#define COL_TEXT_DIM     0xFFB8C0CAu
#define COL_DISABLED     0xFF6A727Eu
#define COL_ACCENT       0xFFFF9F1Cu
#define COL_TRACK        0xB03A3F47u
#define COL_BTN_BG       0xC81A1F26u
#define COL_BTN_BG_HOVER 0xE63C4858u
#define COL_BTN_BG_DIS   0x80151A20u
#define COL_WHITE        0xFFFFFFFFu
#define COL_GREEN        0xFF35D07Fu
#define COL_AMBER        0xFFFFC107u
#define COL_GRAY         0xFF9AA3AFu

enum {
    BTN_NONE = 0,
    BTN_OPEN,
    BTN_PREV,
    BTN_PLAY,
    BTN_NEXT,
    BTN_SPEED_DEC,
    BTN_SPEED_RESET,
    BTN_SPEED_INC,
    BTN_SPEED_MODE,
    BTN_VOL_ICON,
    BTN_VOL_SLIDER,
    BTN_ZOOM,
    BTN_RESTORE,
    BTN_FULLSCREEN,
    BTN_CLOSE,
    BTN_MINIMIZE,
    BTN_MAXIMIZE,
    BTN_PROGRESS,
};

typedef struct {
    int id, x, y, w, h;
} HITRECT;

typedef struct {
    int compact;
    int top_h, bottom_h;
    int margin, row1_h, row2_y, row2_h;
    int progress_x, progress_y, progress_w, progress_h;
    int time_x, time_w;
    int vol_icon_x, vol_icon_w;
    int vol_x, vol_w;
    int vol_db_x, vol_db_w;
    int close_x, close_y, close_w, close_h;
    int min_x, min_y, min_w, min_h;
    int max_x, max_y, max_w, max_h;
    HITRECT hits[16];
    int nhits;
} UILAYOUT;

typedef struct {
    void *adev;
    void *vdev;
    void *idev;
    FILE *fp;
    void *player;
    char  url[512];
    char  base_name[128];
    int   datarate_show;
    int   datarate_audio, datarate_video, datarate_total;
    int   surf_w, surf_h;   // surface 0 pixel size (from PLAYER_VDEV_LOCK)
    int   play_completed;

    // UI scaling / window metrics
    float ui_scale;
    int   win_w, win_h, dpi;
    int   layout_dirty;
    int   bars_shown;       // 1: top overlay surface allocated & visible
    int   bottom_shown;     // 1: bottom overlay surface allocated & visible (hidden in remote mode)
    int   sel_shown;        // 1: full window selection mask surface allocated & visible
    int   dirty_top, dirty_bottom, dirty_sel;
    int   need_redraw;      // vdev surface resized/paint -> redraw last video frame
    volatile int suppress_render; // main loop updating surfaces: defer video-thread presents
    volatile int render_pending;  // a deferred present is pending
    pthread_mutex_t ui_lock;      // serializes main-loop surface update/render vs video thread present
    int   last_active_ms;
    int   hover_id;
    UILAYOUT L;

    // mouse / interaction state
    int   mouse_x, mouse_y;
    int   mouse_valid;
    int   pending_left;     // left button held on video area, not yet drag/click
    int   ldown_x, ldown_y;
    int   drag_mode;        // 0 none, 1 progress drag, 2 volume drag, 3 zoom selection drag
    int   drag_x;
    int   swallow_up;
    int   pressed_btn;      // LBTNDOWN 命中的按钮 id（BTN_NONE = 无）；放开时仍在同一按钮上才执行
    int   zoom_armed;       // zoom selection mode active (from ZOOM button or drag)
    int   zoom_active;      // source crop rect currently applied
    int   rotate;           // surface 0 rotation in degrees: 0 / 90 / 180 / 270
    int   sel_x0, sel_y0, sel_x1, sel_y1; // selection in window coords
    int   right_cancel;
    int   vol_saved_db;
    int   top_click_ms, top_click_x, top_click_y; // 标题栏双击检测（最大化/还原）

    // live stream / remote control (livedesk)
    int   live;                 // 1 = 直播流（rtsp/rtmp/ffrdp/avudp），不支持暂停
    int   remote_mode;          // 1 = 远程控制模式（本地 Ctrl+L 进入，本地 Ctrl+Alt+Q 退出）
    int   remote_kind;          // 0 无 / 1 ffrdp / 2 avudp
    int   remote_btns;          // 已按下的键（协议位图：bit0 左 / bit1 右 / bit2 中）
    int   remote_ctrl_down;     // 本地 Ctrl 状态（退出组合键检测）
    int   remote_alt_down;      // 本地 Alt 状态（退出组合键检测）
    int   remote_ctrl_suppress; // 进入模式时按住的 Ctrl 未转发：抬起时也不同步给远端
    int   remote_l_suppress;    // 进入模式时正按住 L：先等 L 抬起，避免把抬起/连发发给远端
    int   remote_timer_ms;      // 上次 20ms 鼠标轮询时刻
    int   remote_cursor_hidden; // 已隐藏光标
    int   remote_inactive;      // 远程模式中窗口失焦（已发释放）
    int   remote_last_mx, remote_last_my; // 非 Windows 光标回退用
} MYAPP;

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)

#include "uifont_sdf.h"

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int scl(float s, int v)
{
    int r = (int)(v * s + 0.5f);
    if (r == 0 && v > 0) r = 1;
    return r;
}

// Integer pixel scale for the SDF font: 10 px em per scale unit (12 px cell height,
// 6 px advance at scale >= 2); scale 1 uses a slightly larger em for legibility.
// Rendered with bilinear SDF sampling for smooth edges.
static int font_scale(float fs)
{
    int sc = (int)(fs + 0.5f);
    if (sc < 1) sc = 1;
    return sc;
}

static int font_em_px(float fs)
{
    int sc = font_scale(fs);
    return sc == 1 ? 12 : sc * 10;
}

static int font_cw(float fs)
{
    int cw = (int)(font_em_px(fs) * UI_SDF_CELL_W + 0.5f);
    return cw < 1 ? 1 : cw;
}

static int font_ch(float fs)
{
    int ch = (int)(font_em_px(fs) * UI_SDF_CELL_H + 0.5f);
    return ch < 1 ? 1 : ch;
}

static int text_w(const char *text, float fs)
{
    return (int)strlen(text) * font_cw(fs);
}

static int text_h(float fs)
{
    return font_ch(fs);
}

static void fill_rect(BMP *b, int x, int y, int w, int h, uint32_t c)
{
    if (!b || !b->pdata || w <= 0 || h <= 0) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > b->width ) w = b->width  - x;
    if (y + h > b->height) h = b->height - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        uint32_t *row = (uint32_t*)((uint8_t*)b->pdata + (size_t)(y + j) * b->stride) + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void fill_circle(BMP *b, int cx, int cy, int r, uint32_t c)
{
    if (!b || !b->pdata || r <= 0) return;
    int r2 = r * r;
    for (int y = -r; y <= r; y++) {
        int py = cy + y;
        if (py < 0 || py >= b->height) continue;
        int span = 0;
        while ((span + 1) * (span + 1) + y * y <= r2) span++;
        int x0 = cx - span, x1 = cx + span;
        if (x1 < 0 || x0 >= b->width) continue;
        uint32_t *row = (uint32_t*)((uint8_t*)b->pdata + (size_t)py * b->stride);
        if (x0 < 0) x0 = 0;
        if (x1 >= b->width) x1 = b->width - 1;
        for (int x = x0; x <= x1; x++) row[x] = c;
    }
}

static void draw_ring(BMP *b, int cx, int cy, int r, int th, uint32_t c)
{
    if (!b || !b->pdata || r <= 0) return;
    int r2 = r * r, ri = r - th;
    if (ri < 0) ri = 0;
    int ri2 = ri * ri;
    for (int y = -r; y <= r; y++) {
        int py = cy + y;
        if (py < 0 || py >= b->height) continue;
        uint32_t *row = (uint32_t*)((uint8_t*)b->pdata + (size_t)py * b->stride);
        for (int x = -r; x <= r; x++) {
            int d = x * x + y * y;
            if (d > r2 || d < ri2) continue;
            int px = cx + x;
            if (px >= 0 && px < b->width) row[px] = c;
        }
    }
}

static void draw_line(BMP *b, int x0, int y0, int x1, int y1, int th, uint32_t c)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    if (th < 1) th = 1;
    for (;;) {
        fill_rect(b, x0 - th / 2, y0 - th / 2, th, th, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static int8_t UI_SDF[95][UI_SDF_GH][UI_SDF_GW];

static void ui_sdf_init(void)
{
    static int ready = 0;
    if (ready) return;
    const char *h = UI_SDF_HEX;
    for (int g = 0; g < 95; g++) {
        for (int y = 0; y < UI_SDF_GH; y++) {
            for (int x = 0; x < UI_SDF_GW; x++, h += 2) {
                int h0 = h[0], h1 = h[1];
                int hi = (h0 >= 'a') ? h0 - 'a' + 10 : (h0 >= 'A' ? h0 - 'A' + 10 : h0 - '0');
                int lo = (h1 >= 'a') ? h1 - 'a' + 10 : (h1 >= 'A' ? h1 - 'A' + 10 : h1 - '0');
                UI_SDF[g][y][x] = (int8_t)(uint8_t)((hi << 4) | lo);
            }
        }
    }
    ready = 1;
}

static uint32_t blend_pixel(uint32_t dst, uint32_t src, int cov)
{
    if (cov <= 0) return dst;
    int sa = (int)((int)((src >> 24) & 0xFF) * cov / 255);
    if (sa <= 0) return dst;
    if (sa >= 255) return (src & 0x00FFFFFFu) | 0xFF000000u;
    int da = (int)((dst >> 24) & 0xFF);
    int oa = sa + da * (255 - sa) / 255;
    if (oa <= 0) return 0;
    int sr = (int)((src >> 16) & 0xFF), sg = (int)((src >> 8) & 0xFF), sb = (int)(src & 0xFF);
    int dr = (int)((dst >> 16) & 0xFF), dg = (int)((dst >> 8) & 0xFF), db = (int)(dst & 0xFF);
    int k  = da * (255 - sa) / 255;
    int r  = (sr * sa + dr * k) / oa;
    int g  = (sg * sa + dg * k) / oa;
    int b  = (sb * sa + db * k) / oa;
    return ((uint32_t)oa << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void draw_text_limit(BMP *b, int x, int y, float fs, uint32_t color, const char *text, int max_w)
{
    if (!b || !b->pdata || !text || fs <= 0) return;
    ui_sdf_init();
    int em = font_em_px(fs);
    int cw = font_cw(fs);
    int ch = font_ch(fs);
    float gxs = (float)UI_SDF_GW / (float)cw;
    float gys = (float)UI_SDF_GH / (float)ch;
    float scale = UI_SDF_R_EM * (float)em / 127.0f;
    int used = 0;
    for (; *text; text++) {
        if (max_w >= 0 && used + cw > max_w) break;
        unsigned char c = (unsigned char)*text;
        if (c < 0x20 || c > 0x7E) c = '?';
        const int8_t *g = &UI_SDF[c - 0x20][0][0];
        int cx = x + used;
        for (int py = 0; py < ch; py++) {
            int dy = y + py;
            if (dy < 0 || dy >= b->height) continue;
            uint32_t *row = (uint32_t*)((uint8_t*)b->pdata + (size_t)dy * b->stride);
            float gy = (py + 0.5f) * gys - 0.5f;
            if (gy < 0.0f) gy = 0.0f;
            if (gy > (float)(UI_SDF_GH - 1)) gy = (float)(UI_SDF_GH - 1);
            int y0 = (int)gy; float fy = gy - (float)y0;
            int y1 = y0 + 1 < UI_SDF_GH ? y0 + 1 : y0;
            const int8_t *r0 = g + y0 * UI_SDF_GW;
            const int8_t *r1 = g + y1 * UI_SDF_GW;
            for (int px = 0; px < cw; px++) {
                int dx = cx + px;
                if (dx < 0 || dx >= b->width) continue;
                float gx = (px + 0.5f) * gxs - 0.5f;
                if (gx < 0.0f) gx = 0.0f;
                if (gx > (float)(UI_SDF_GW - 1)) gx = (float)(UI_SDF_GW - 1);
                int x0 = (int)gx; float fx = gx - (float)x0;
                int x1 = x0 + 1 < UI_SDF_GW ? x0 + 1 : x0;
                float v0 = (float)r0[x0] * (1.0f - fx) + (float)r0[x1] * fx;
                float v1 = (float)r1[x0] * (1.0f - fx) + (float)r1[x1] * fx;
                float v  = v0 * (1.0f - fy) + v1 * fy;
                float a  = v * scale + 0.5f + 0.12f;
                if (a <= 0.0f) continue;
                if (a > 1.0f) a = 1.0f;
                int cov = (int)(a * 255.0f + 0.5f);
                if (cov <= 0) continue;
                row[dx] = blend_pixel(row[dx], color, cov);
            }
        }
        used += cw;
    }
}

static void draw_text(BMP *b, int x, int y, float fs, uint32_t color, const char *text)
{
    draw_text_limit(b, x, y, fs, color, text, -1);
}

static void draw_text_center(BMP *b, int x, int y, int w, int h, float fs, uint32_t color, const char *text)
{
    int tw = text_w(text, fs);
    int th = text_h(fs);
    int tx = x + (w - tw) / 2;
    int ty = y + (h - th) / 2;
    draw_text_limit(b, tx, ty, fs, color, text, w + 4);
}

static void icon_play(BMP *b, int x, int y, int sz, uint32_t c)
{
    int w = sz * 3 / 4; if (w < 1) w = 1;
    int ox = x + (sz - w) / 2;
    for (int i = 0; i < w; i++) {
        int off = (sz / 2) * i / w;
        fill_rect(b, ox + i, y + off, 1, sz - 2 * off, c);
    }
}

static void icon_pause(BMP *b, int x, int y, int sz, uint32_t c)
{
    int bw = sz / 3; if (bw < 1) bw = 1;
    int gap = sz / 4; if (gap < 1) gap = 1;
    int ox = x + (sz - (bw * 2 + gap)) / 2;
    fill_rect(b, ox, y, bw, sz, c);
    fill_rect(b, ox + bw + gap, y, bw, sz, c);
}

static void icon_prev(BMP *b, int x, int y, int sz, uint32_t c)
{
    // 单步后退：◁|（竖条在三角形右侧，高度与三角形底边一致）
    int bw = sz / 5; if (bw < 2) bw = 2;
    int gap = sz / 10; if (gap < 1) gap = 1;
    int triw = sz - bw - gap; if (triw < 1) triw = 1;
    for (int i = 0; i < triw; i++) {
        int off = (sz / 2) * (triw - 1 - i) / triw;
        fill_rect(b, x + i, y + off, 1, sz - 2 * off, c);
    }
    fill_rect(b, x + triw + gap, y, bw, sz, c);
}

static void icon_next(BMP *b, int x, int y, int sz, uint32_t c)
{
    // 单步前进：|▷（竖条在三角形左侧，高度与三角形底边一致）
    int bw = sz / 5; if (bw < 2) bw = 2;
    int gap = sz / 10; if (gap < 1) gap = 1;
    int triw = sz - bw - gap; if (triw < 1) triw = 1;
    fill_rect(b, x, y, bw, sz, c);
    int ox = x + bw + gap;
    for (int i = 0; i < triw; i++) {
        int off = (sz / 2) * i / triw;
        fill_rect(b, ox + i, y + off, 1, sz - 2 * off, c);
    }
}

static void icon_minus(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 6; if (th < 2) th = 2;
    int w = sz * 3 / 4;
    int ox = x + (sz - w) / 2;
    fill_rect(b, ox, y + (sz - th) / 2, w, th, c);
}

static void icon_plus(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 6; if (th < 2) th = 2;
    int w = sz * 3 / 4;
    int ox = x + (sz - w) / 2;
    int oy = y + (sz - w) / 2;
    fill_rect(b, ox, y + (sz - th) / 2, w, th, c);
    fill_rect(b, x + (sz - th) / 2, oy, th, w, c);
}

static void icon_folder(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 1) th = 1;
    fill_rect(b, x, y + sz / 6, sz * 2 / 5, th + 1, c);
    fill_rect(b, x, y + sz / 4, sz, sz * 5 / 8, c);
}

static void icon_zoom(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 1) th = 1;
    int r = sz * 3 / 8; if (r < 2) r = 2;
    int cx = x + sz * 4 / 10, cy = y + sz * 4 / 10;
    draw_ring(b, cx, cy, r, th, c);
    draw_line(b, cx + r * 7 / 10, cy + r * 7 / 10, x + sz - 1, y + sz - 1, th, c);
}

static void icon_fit(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 1) th = 1;
    int len = sz / 3; if (len < th) len = th;
    fill_rect(b, x, y, len, th, c);
    fill_rect(b, x, y, th, len, c);
    fill_rect(b, x + sz - len, y, len, th, c);
    fill_rect(b, x + sz - th, y, th, len, c);
    fill_rect(b, x, y + sz - th, len, th, c);
    fill_rect(b, x, y + sz - len, th, len, c);
    fill_rect(b, x + sz - len, y + sz - th, len, th, c);
    fill_rect(b, x + sz - th, y + sz - len, th, len, c);
}

static void icon_speaker(BMP *b, int x, int y, int sz, uint32_t c, int muted)
{
    // trapezoid speaker body (box + expanding cone, connected) + volume bars
    int th = sz / 12; if (th < 1) th = 1;
    int box_x = x + sz / 8;
    int box_w = sz / 8; if (box_w < 2) box_w = 2;
    int box_h = sz / 4; if (box_h < 3) box_h = 3;
    fill_rect(b, box_x, y + (sz - box_h) / 2, box_w, box_h, c);

    int cone_x = box_x + box_w;
    int cone_w = sz / 4; if (cone_w < 2) cone_w = 2;
    int cone_h = sz * 3 / 4; if (cone_h < 5) cone_h = 5;
    int tx0 = cone_x;                   // narrow end (box height)
    int tx1 = cone_x + cone_w - 1;      // wide end (cone height)
    for (int i = 0; i <= tx1 - tx0; i++) {
        int hh = box_h + (cone_h - box_h) * (i + 1) / (tx1 - tx0 + 1);
        fill_rect(b, tx0 + i, y + (sz - hh) / 2, 1, hh, c);
    }

    if (muted) {
        int cx = tx1 + sz / 8, cy = y + sz / 2;
        int e = sz / 8; if (e < 2) e = 2;
        draw_line(b, cx, cy - e, cx + e * 2, cy + e, th, c);
        draw_line(b, cx + e * 2, cy - e, cx, cy + e, th, c);
    } else {
        // 3 vertical volume bars growing rightwards
        int bw = sz / 12; if (bw < 1) bw = 1;
        int gap = sz / 12; if (gap < 1) gap = 1;
        int bx = tx1 + 1 + gap;
        int hs[3] = { sz / 4, sz / 2, sz * 3 / 4 };
        for (int i = 0; i < 3; i++) {
            if (hs[i] < 2) hs[i] = 2;
            int px = bx + i * (bw + gap);
            if (px + bw > x + sz) break;
            fill_rect(b, px, y + (sz - hs[i]) / 2, bw, hs[i], c);
        }
    }
}

static void icon_close(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 2) th = 2;
    int m = sz / 4;
    draw_line(b, x + m, y + m, x + sz - m - 1, y + sz - m - 1, th, c);
    draw_line(b, x + sz - m - 1, y + m, x + m, y + sz - m - 1, th, c);
}

static void icon_minimize(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 2) th = 2;
    int w = sz * 3 / 4;
    int ox = x + (sz - w) / 2;
    fill_rect(b, ox, y + (sz - th) / 2, w, th, c);
}

static void icon_rect_outline(BMP *b, int x, int y, int w, int h, int th, uint32_t c)
{
    if (w <= 0 || h <= 0) return;
    if (th > w) th = w;
    if (th > h) th = h;
    fill_rect(b, x, y, w, th, c);
    fill_rect(b, x, y + h - th, w, th, c);
    fill_rect(b, x, y, th, h, c);
    fill_rect(b, x + w - th, y, th, h, c);
}

static void icon_maximize(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 2) th = 2;
    int m = sz / 5;
    icon_rect_outline(b, x + m, y + m, sz - 2 * m, sz - 2 * m, th, c);
}

// 还原图标：两个重叠的方框
static void icon_restore(BMP *b, int x, int y, int sz, uint32_t c)
{
    int th = sz / 8; if (th < 2) th = 2;
    int w = sz * 3 / 5; if (w < th * 2 + 1) w = th * 2 + 1;
    icon_rect_outline(b, x + sz - w, y, w, w, th, c);
    icon_rect_outline(b, x, y + sz - w, w, w, th, c);
}

static void icon_fullscreen(BMP *b, int x, int y, int sz, uint32_t c, int exit_fs)
{
    int th = sz / 8; if (th < 2) th = 2;
    int cx = x + sz / 2, cy = y + sz / 2;
    int out = sz / 2 - 1;
    int in  = sz / 5;
    int head = sz / 4; if (head < 3) head = 3;
    for (int sy = -1; sy <= 1; sy += 2) {
        for (int sx = -1; sx <= 1; sx += 2) {
            int ox = cx + sx * out, oy = cy + sy * out;
            int ix = cx + sx * in,  iy = cy + sy * in;
            if (exit_fs) {
                // arrows pointing inward toward center
                draw_line(b, ox, oy, ix, iy, th, c);
                draw_line(b, ix, iy, ix + sx * head, iy, th, c);
                draw_line(b, ix, iy, ix, iy + sy * head, th, c);
            } else {
                // arrows pointing outward toward corners
                draw_line(b, ix, iy, ox, oy, th, c);
                draw_line(b, ox, oy, ox - sx * head, oy, th, c);
                draw_line(b, ox, oy, ox, oy - sy * head, th, c);
            }
        }
    }
}

static void fmt_time(char *buf, int len, int ms)
{
    if (ms < 0) ms = 0;
    int sec = ms / 1000;
    int h = sec / 3600, m = (sec / 60) % 60, s = sec % 60;
    if (h > 0) snprintf(buf, len, "%d:%02d:%02d", h, m, s);
    else       snprintf(buf, len, "%02d:%02d", m, s);
}

static void format_speed(char *buf, int len, int speed)
{
    int tenths = (speed + 5) / 10;
    snprintf(buf, len, "%d.%dx", tenths / 10, tenths % 10);
}

static int label_btn_w(float s, int compact, const char *label)
{
    int bw = scl(s, 34);
    if (compact) return bw;
    int w = scl(s, 10) + scl(s, 16) + scl(s, 6) + text_w(label, s) + scl(s, 10);
    return w > bw ? w : bw;
}

static int layout_build(MYAPP *app, UILAYOUT *L, int compact)
{
    float s = app->ui_scale;
    int w = app->win_w;
    memset(L, 0, sizeof(*L));
    L->compact  = compact;
    L->top_h    = scl(s, UI_TOP_BASE);
    L->bottom_h = scl(s, UI_BOTTOM_BASE);
    L->margin   = scl(s, 10);
    L->row1_h   = scl(s, 28);
    L->row2_y   = L->row1_h;
    L->row2_h   = L->bottom_h - L->row2_y;
    if (L->row2_h < 1) L->row2_h = 1;

    // progress row (row 1)
    L->time_w = text_w("00:00 / 00:00", s);
    L->progress_x = L->margin;
    L->progress_w = w - L->margin * 2 - L->time_w - scl(s, 12);
    if (L->progress_w < scl(s, 20)) L->progress_w = scl(s, 20);
    L->progress_h = scl(s, 5);
    L->progress_y = (L->row1_h - L->progress_h) / 2 + scl(s, 2);
    L->time_x = w - L->margin - L->time_w;

    // control row (row 2)
    int gap       = scl(s, 6);
    int small_gap = scl(s, 2);
    int icon_btn_w= scl(s, 34);
    int open_w    = label_btn_w(s, compact, "OPEN");
    int zoom_w    = label_btn_w(s, compact, "ZOOM");
    int restore_w = label_btn_w(s, compact, "RESTORE");
    int speed_dec_w = scl(s, 25);
    int speed_inc_w = scl(s, 25);
    int speed_reset_w = scl(s, 44);
    {
        int tw = text_w("3.0x", s) + scl(s, 10);
        if (tw > speed_reset_w) speed_reset_w = tw;
    }
    const char *mode_max = "MODE 2";
    int mode_w = text_w(mode_max, s) + scl(s, 18);
    if (mode_w < icon_btn_w) mode_w = icon_btn_w;

    int vol_icon_w = scl(s, 26);
    int vol_gap    = scl(s, 5);
    int vol_db_w   = text_w("+12dB", s) + scl(s, 4);
    int vol_slider_w = compact ? scl(s, 64) : scl(s, 110);
    int min_slider = scl(s, 30), max_slider = scl(s, 220);
    if (vol_slider_w < min_slider) vol_slider_w = min_slider;
    int full_w     = icon_btn_w;

    int left_total = open_w + gap + icon_btn_w * 3 + small_gap * 2 + gap
                   + speed_dec_w + speed_reset_w + speed_inc_w + gap + mode_w;
    int right_total = vol_icon_w + vol_gap + vol_slider_w + vol_gap + vol_db_w
                    + gap + zoom_w + gap + restore_w + gap + full_w;
    int avail = w - L->margin * 2;
    if (left_total + right_total + gap * 2 > avail) return 0;

    int extra = avail - left_total - right_total - gap * 2;
    if (extra > 0) {
        int add = extra;
        if (vol_slider_w + add > max_slider) add = max_slider - vol_slider_w;
        if (add > 0) { vol_slider_w += add; right_total += add; }
    }

    int bh = L->row2_h - scl(s, 8); if (bh < scl(s, 16)) bh = L->row2_h;
    int by = L->row2_y + (L->row2_h - bh) / 2;

    #define ADD_HIT(id_, gx_, gw_) do { \
        if (L->nhits < (int)(sizeof(L->hits) / sizeof(L->hits[0]))) { \
            HITRECT *hh_ = &L->hits[L->nhits++]; \
            hh_->id = (id_); hh_->x = (gx_); hh_->w = (gw_); \
            hh_->y = by; hh_->h = bh; \
        } \
    } while (0)

    int x = L->margin;
    ADD_HIT(BTN_OPEN,        x, open_w);       x += open_w + gap;
    ADD_HIT(BTN_PREV,        x, icon_btn_w);   x += icon_btn_w + small_gap;
    ADD_HIT(BTN_PLAY,        x, icon_btn_w);   x += icon_btn_w + small_gap;
    ADD_HIT(BTN_NEXT,        x, icon_btn_w);   x += icon_btn_w + gap;
    ADD_HIT(BTN_SPEED_DEC,   x, speed_dec_w);  x += speed_dec_w;
    ADD_HIT(BTN_SPEED_RESET, x, speed_reset_w);x += speed_reset_w;
    ADD_HIT(BTN_SPEED_INC,   x, speed_inc_w);  x += speed_inc_w + gap;
    ADD_HIT(BTN_SPEED_MODE,  x, mode_w);

    int rx = w - L->margin - right_total;
    int full_x    = rx + right_total - full_w;
    int restore_x = full_x - gap - restore_w;
    int zoom_x    = restore_x - gap - zoom_w;
    L->vol_icon_x = rx;
    L->vol_icon_w = vol_icon_w;
    L->vol_x = rx + vol_icon_w + vol_gap;
    L->vol_w = vol_slider_w;
    L->vol_db_x = L->vol_x + vol_slider_w + vol_gap;
    L->vol_db_w = vol_db_w;
    ADD_HIT(BTN_VOL_ICON, L->vol_icon_x, vol_icon_w);
    if (L->nhits < (int)(sizeof(L->hits) / sizeof(L->hits[0]))) {
        HITRECT *hh = &L->hits[L->nhits++];
        hh->id = BTN_VOL_SLIDER; hh->x = L->vol_x; hh->y = L->row2_y;
        hh->w = L->vol_w; hh->h = L->row2_h;
    }
    ADD_HIT(BTN_ZOOM,    zoom_x, zoom_w);
    ADD_HIT(BTN_RESTORE, restore_x, restore_w);
    ADD_HIT(BTN_FULLSCREEN, full_x, full_w);
    if (L->nhits < (int)(sizeof(L->hits) / sizeof(L->hits[0]))) {
        HITRECT *hh = &L->hits[L->nhits++];
        hh->id = BTN_PROGRESS; hh->x = L->progress_x; hh->y = 0;
        hh->w = L->progress_w; hh->h = L->row1_h;
    }

    // top bar close/minimize buttons (frameless window)
    L->close_w = scl(s, 24);
    L->close_h = scl(s, 24);
    L->close_x = w - L->margin - L->close_w;
    L->close_y = (L->top_h - L->close_h) / 2;
    L->min_w = L->close_w;
    L->min_h = L->close_h;
    L->min_x = L->close_x - scl(s, 4) - L->min_w;
    L->min_y = L->close_y;
    L->max_w = L->close_w;
    L->max_h = L->close_h;
    L->max_x = L->min_x - scl(s, 4) - L->max_w;
    L->max_y = L->close_y;
    #undef ADD_HIT
    return 1;
}

// Very small window: only keep the progress row (no blank second row)
static void layout_build_progress(MYAPP *app, UILAYOUT *L)
{
    float s = app->ui_scale;
    int w = app->win_w;
    memset(L, 0, sizeof(*L));
    L->compact  = 2;
    L->top_h    = scl(s, UI_TOP_BASE);
    L->margin   = scl(s, 10);
    L->row1_h   = scl(s, 28);
    L->bottom_h = L->row1_h;
    L->row2_y   = L->row1_h;
    L->row2_h   = 0;

    L->time_w = text_w("00:00 / 00:00", s);
    L->progress_x = L->margin;
    L->progress_w = w - L->margin * 2 - L->time_w - scl(s, 12);
    if (L->progress_w < scl(s, 20)) L->progress_w = scl(s, 20);
    L->progress_h = scl(s, 5);
    L->progress_y = (L->row1_h - L->progress_h) / 2;
    L->time_x = w - L->margin - L->time_w;

    L->hits[0].id = BTN_PROGRESS;
    L->hits[0].x = L->progress_x;
    L->hits[0].y = 0;
    L->hits[0].w = L->progress_w;
    L->hits[0].h = L->row1_h;
    L->nhits = 1;

    L->close_w = scl(s, 24);
    L->close_h = scl(s, 24);
    L->close_x = w - L->margin - L->close_w;
    L->close_y = (L->top_h - L->close_h) / 2;
    L->min_w = L->close_w;
    L->min_h = L->close_h;
    L->min_x = L->close_x - scl(s, 4) - L->min_w;
    L->min_y = L->close_y;
    L->max_w = L->close_w;
    L->max_h = L->close_h;
    L->max_x = L->min_x - scl(s, 4) - L->max_w;
    L->max_y = L->close_y;
}

static void layout_update(MYAPP *app)
{
    if (!layout_build(app, &app->L, 0) && !layout_build(app, &app->L, 1))
        layout_build_progress(app, &app->L);
}

static HITRECT* find_hit(MYAPP *app, int id)
{
    for (int i = 0; i < app->L.nhits; i++)
        if (app->L.hits[i].id == id) return &app->L.hits[i];
    return NULL;
}

static int ui_hit_bottom(MYAPP *app, int x, int y)
{
    int yl = y - (app->win_h - app->L.bottom_h);
    if (yl < 0 || yl >= app->L.bottom_h) return -1;
    for (int i = 0; i < app->L.nhits; i++) {
        HITRECT *h = &app->L.hits[i];
        if (x >= h->x && x < h->x + h->w && yl >= h->y && yl < h->y + h->h) return i;
    }
    return -1;
}

static int ui_hit_top_close(MYAPP *app, int x, int y)
{
    UILAYOUT *L = &app->L;
    return x >= L->close_x && x < L->close_x + L->close_w &&
           y >= L->close_y && y < L->close_y + L->close_h;
}

static int ui_hit_top_minimize(MYAPP *app, int x, int y)
{
    UILAYOUT *L = &app->L;
    return x >= L->min_x && x < L->min_x + L->min_w &&
           y >= L->min_y && y < L->min_y + L->min_h;
}

static int ui_hit_top_maximize(MYAPP *app, int x, int y)
{
    UILAYOUT *L = &app->L;
    return x >= L->max_x && x < L->max_x + L->max_w &&
           y >= L->max_y && y < L->max_y + L->max_h;
}

static int window_is_maximized(MYAPP *app)
{
#ifdef WIN32
    HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
    return hwnd && IsZoomed(hwnd) ? 1 : 0;
#else
    (void)app;
    return 0;
#endif
}

static void toggle_window_maximize(MYAPP *app)
{
#ifdef WIN32
    HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
    if (hwnd) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    app->dirty_top = 1;
#else
    (void)app;
#endif
}

// 顶部标题栏双击检测：Windows 用系统双击时间/距离，其它平台用 500ms/4px
static int top_click_is_double(MYAPP *app, int x, int y)
{
    int now = ui_now_ms();
#ifdef WIN32
    int within_ms = (int)GetDoubleClickTime();
    int tol_x = GetSystemMetrics(SM_CXDOUBLECLK) / 2;
    int tol_y = GetSystemMetrics(SM_CYDOUBLECLK) / 2;
#else
    int within_ms = 500;
    int tol_x = 4;
    int tol_y = 4;
#endif
    int dx = x - app->top_click_x, dy = y - app->top_click_y;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    if (app->top_click_ms != 0 && now - app->top_click_ms <= within_ms &&
        dx <= tol_x && dy <= tol_y) {
        app->top_click_ms = 0; // 一次双击后重新计时，三连击不会来回切换
        return 1;
    }
    app->top_click_ms = now;
    app->top_click_x = x;
    app->top_click_y = y;
    return 0;
}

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
    // surface 0 covers the whole window; video letterbox/stretch is handled inside ffrender/vdev
    // win32 软件渲染优先用打包 YUYV（2B/px）：vdev 探测 D3DFMT_YUY2/UYVY 并自动回退，
    // 实际格式通过 PLAYER_VDEV_LOCK 回调里的 i_surface_pixfmt 协商给 ffrender；
    // lnxipc 合成器目前仅支持 ARGB surface。
#ifdef WIN32
    const char *pixfmt = "yuyv";
#else
    const char *pixfmt = "argb";
#endif
    char val[160];
    snprintf(val, sizeof(val), "pixfmt:%s,parent:-1,sw:1,sh:1,sx:0,sy:0,letterbox:0,rotate:%d", pixfmt, app->rotate);
    vdev_set(app->vdev, VDEV_KEY_SURFACE_PARAMS, val);
}

static void set_surface_hidden(MYAPP *app, int idx)
{
    char key[32];
    snprintf(key, sizeof(key), "s_surface_params%d", idx);
    vdev_set(app->vdev, key, "pixfmt:argb,parent:-1,sw:0,sh:0,sx:0,sy:0,letterbox:0");
}

static void apply_top_surface(MYAPP *app, int show)
{
    char key[] = "s_surface_params1";
    if (show) {
        char val[192];
        // 远程控制模式：顶栏只显示一个小的模式提示条，高度压缩
        int h = app->remote_mode ? scl(app->ui_scale, 22) : app->L.top_h;
        snprintf(val, sizeof(val), "pixfmt:argb,parent:-1,sw:%d,sh:%d,sx:0,sy:0,letterbox:1,blend:1",
                 app->win_w, h);
        vdev_set(app->vdev, key, val);
        app->bars_shown = 1;
        app->dirty_top = 1;
    } else {
        set_surface_hidden(app, 1);
        app->bars_shown = 0;
        app->dirty_top = 0;
    }
}

static void apply_bottom_surface(MYAPP *app, int show)
{
    char key[] = "s_surface_params2";
    UILAYOUT *L = &app->L;
    if (show) {
        char val[192];
        snprintf(val, sizeof(val), "pixfmt:argb,parent:-1,sw:%d,sh:%d,sx:0,sy:-0.0000000000001,letterbox:1,blend:1",
                 app->win_w, L->bottom_h);
        vdev_set(app->vdev, key, val);
        app->bottom_shown = 1;
        app->dirty_bottom = 1;
    } else {
        set_surface_hidden(app, 2);
        app->bottom_shown = 0;
        app->dirty_bottom = 0;
        app->hover_id = BTN_NONE;
    }
}

static void apply_sel_surface(MYAPP *app, int show)
{
    char key[] = "s_surface_params3";
    if (show) {
        char val[192];
        snprintf(val, sizeof(val), "pixfmt:argb,parent:-1,sw:%d,sh:%d,sx:0,sy:0,letterbox:0,blend:1",
                 app->win_w, app->win_h);
        vdev_set(app->vdev, key, val);
        app->sel_shown = 1;
        app->dirty_sel = 1;
    } else {
        set_surface_hidden(app, 3);
        app->sel_shown = 0;
        app->dirty_sel = 0;
    }
}

static void update_base_name(MYAPP *app, const char *file)
{
    const char *base = file;
    for (const char *p = file; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    // 内置 SDF 字库只含 ASCII 0x20~0x7E，非 ASCII 文件名不显示（否则全是 '?'）
    for (const unsigned char *p = (const unsigned char *)base; *p; p++) {
        if (*p >= 0x80) {
            app->base_name[0] = '\0';
            return;
        }
    }
    snprintf(app->base_name, sizeof(app->base_name), "%.*s", (int)sizeof(app->base_name) - 1, base);
}

static int sel_to_src_rect(MYAPP *app, int x0, int y0, int x1, int y1, int rect[4])
{
    int r[4] = {0};
    player_get(app->player, PLAYER_KEY_SRC_RECT, r);
    int vw = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH , NULL);
    int vh = (int)player_get(app->player, PLAYER_KEY_VIDEO_HEIGHT, NULL);
    int cx = r[0], cy = r[1], cw = r[2], ch = r[3];
    int sw = app->win_w, sh = app->win_h;
    if (vw <= 0 || vh <= 0 || sw <= 0 || sh <= 0) return -1;
    if (cw <= 0 || ch <= 0 || cx < 0 || cy < 0 || cx + cw > vw || cy + ch > vh) { cx = cy = 0; cw = vw; ch = vh; }
    int dx = 0, dy = 0, dw = sw, dh = sh;
    if (!player_get(app->player, PLAYER_KEY_STRETCH, NULL)) {
        if (cw * sh > ch * sw) { dw = sw & ~7; dh = (sw * ch / cw) & ~7; }
        else                   { dh = sh & ~7; dw = (sh * cw / ch) & ~7; }
        dx = (sw - dw) / 2; dy = (sh - dh) / 2;
    }
    if (dw <= 0 || dh <= 0) return -1;
    int t;
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { t = y0; y0 = y1; y1 = t; }
    if (x0 < dx) x0 = dx;
    if (y0 < dy) y0 = dy;
    if (x1 > dx + dw) x1 = dx + dw;
    if (y1 > dy + dh) y1 = dy + dh;
    if (x1 <= x0 || y1 <= y0) return -1;
    int vx0 = cx + (int)((int64_t)(x0 - dx) * cw / dw);
    int vy0 = cy + (int)((int64_t)(y0 - dy) * ch / dh);
    int vx1 = cx + (int)((int64_t)(x1 - dx) * cw / dw);
    int vy1 = cy + (int)((int64_t)(y1 - dy) * ch / dh);
    if (vx0 < cx) vx0 = cx;
    if (vy0 < cy) vy0 = cy;
    if (vx1 > cx + cw) vx1 = cx + cw;
    if (vy1 > cy + ch) vy1 = cy + ch;
    int ax = vx0 & ~1, ay = vy0 & ~1;
    int aw = (vx1 - ax) & ~1, ah = (vy1 - ay) & ~1;
    if (ax < 0) { aw += ax; ax = 0; }
    if (ay < 0) { ah += ay; ay = 0; }
    if (ax + aw > vw) aw = (vw - ax) & ~1;
    if (ay + ah > vh) ah = (vh - ay) & ~1;
    if (aw < 16 || ah < 16) return -1;
    rect[0] = ax; rect[1] = ay; rect[2] = aw; rect[3] = ah;
    return 0;
}

static void reset_zoom(MYAPP *app)
{
    int was = app->zoom_active;
    player_set(app->player, PLAYER_KEY_SRC_RECT, NULL);
    app->zoom_active = 0;
    app->play_completed = 0;
    if (was) { printf("zoom: reset\n"); fflush(stdout); }
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void cancel_selection(MYAPP *app)
{
    app->zoom_armed = 0;
    if (app->drag_mode == 3) app->drag_mode = 0;
    app->pending_left = 0;
    app->swallow_up = 0;
    app->last_active_ms = ui_now_ms();
}

static void finish_selection(MYAPP *app, int x, int y)
{
    app->sel_x1 = x;
    app->sel_y1 = y;
    int sx = abs(x - app->sel_x0), sy = abs(y - app->sel_y0);
    int min_screen = scl(app->ui_scale, 16);
    if (sx >= min_screen && sy >= min_screen) {
        int rect[4];
        if (sel_to_src_rect(app, app->sel_x0, app->sel_y0, app->sel_x1, app->sel_y1, rect) == 0) {
            char str[64];
            snprintf(str, sizeof(str), "%d,%d,%d,%d", rect[0], rect[1], rect[2], rect[3]);
            player_set(app->player, PLAYER_KEY_SRC_RECT, str);
            app->zoom_active = 1;
            app->play_completed = 0;
            printf("zoom: src_rect %s\n", str);
            fflush(stdout);
        }
    }
    app->zoom_armed = 0;
    app->drag_mode = 0;
    app->last_active_ms = ui_now_ms();
    app->dirty_top = 1;
    app->dirty_bottom = 1;
}

static void player_toggle_pause(MYAPP *app)
{
    if (app->live) return; // 直播流不支持暂停
    int playing = (int)player_get(app->player, PLAYER_KEY_STATE, NULL) == 1;
    // PLAYER_KEY_* 的值一律按 intptr_t 传指针（32/64 位都对），不能直接 (void*)整数
    player_set(app->player, PLAYER_KEY_STATE, (void*)(intptr_t)(playing ? 2 : 1));
    app->play_completed = 0;
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

/* ---------------- 远程控制（livedesk） ----------------
 * 只在 ffrdp / avudp（含 p2p）播放时可用：
 *   Ctrl+L 进入（本地热键，不发给远端）：隐藏本地光标、把光标钉在窗口客户区中心，
 *          按相对位移（2/3 灵敏度）发鼠标移动；键盘（含抬起）、左右中键、滚轮全部转发给远端；
 *   Ctrl+Alt+Q 退出（本地专有组合键，Q 不发给远端）：先把仍按住的修饰键/鼠标键释放，
 *          再恢复本地光标与 overlay UI；Ctrl+L 在远程模式内原样转发给远端。
 *   overlay 仅保留顶部一条模式提示条，底栏与所有按钮隐藏，整个窗口的鼠标/滚轮都转发远端。
 * 窗口失焦时自动停止轮询并释放修饰键/鼠标键，重获焦点后恢复；
 * 播放结束/切换到非远程流/关闭窗口也会自动退出。 */
static int remote_stream_kind(const char *url)
{
    if (!url) return 0;
    if (strncmp(url, "ffrdp://"        , 8 ) == 0 ||
        strncmp(url, "ffrdponffp2p://", 15) == 0) return 1;
    if (strncmp(url, "avudp://"        , 8 ) == 0 ||
        strncmp(url, "avudponffp2p://", 15) == 0) return 2;
    return 0;
}

static void remote_send_packet(MYAPP *app, const uint8_t *payload, int len)
{
    PLAYER_REMOTE_CTRL ctrl;
    ctrl.data = (void*)payload;
    ctrl.len  = len;
    player_set(app->player, PLAYER_KEY_REMOTE_CTRL, &ctrl);
}

// payload: [2, int8 dx, int8 dy, u8 btns, int8 wheel]
static void remote_send_mouse(MYAPP *app, int dx, int dy, int btns, int wheel)
{
    uint8_t p[5];
    dx    = clamp_int(dx   , -127, 127);
    dy    = clamp_int(dy   , -127, 127);
    wheel = clamp_int(wheel, -127, 127);
    p[0] = 2;
    p[1] = (uint8_t)(int8_t)dx;
    p[2] = (uint8_t)(int8_t)dy;
    p[3] = (uint8_t)(btns & 7);
    p[4] = (uint8_t)(int8_t)wheel;
    remote_send_packet(app, p, 5);
}

static int remote_key_scancode(int vk, int *ext)
{
#ifdef WIN32
    UINT sc = MapVirtualKeyA((UINT)vk, 0);
    UINT sx = MapVirtualKeyA((UINT)vk, 4); // MAPVK_VK_TO_VSC_EX
    *ext = (sx > 0xFF) ? 1 : 0;
    return (int)(sc & 0xFF);
#else
    switch (vk) {
    case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x28:
    case 0x2D: case 0x2E: case 0x90: case 0x5B: case 0x5C: case 0xA3: case 0xA5: case 0x6F:
        *ext = 1; break;
    default:
        *ext = 0; break;
    }
    return 0;
#endif
}

// payload: [3, u8 key(VK), u8 scancode, u8 flags1, u8 flags2]；flags1: bit0 扩展键 / bit7 抬起
static void remote_send_key(MYAPP *app, int vk, int press)
{
    uint8_t p[5];
    int ext = 0;
    int sc = remote_key_scancode(vk, &ext);
    p[0] = 3;
    p[1] = (uint8_t)(vk & 0xFF);
    p[2] = (uint8_t)(sc & 0xFF);
    p[3] = (uint8_t)((ext ? 0x01 : 0x00) | (press ? 0x00 : 0x80));
    p[4] = 0;
    remote_send_packet(app, p, 5);
}

#ifdef WIN32
static int remote_win_active(MYAPP *app)
{
    HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
    if (!hwnd) return 1;
    return GetForegroundWindow() == hwnd;
}

static void remote_cursor_center(MYAPP *app, int *cx, int *cy)
{
    HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
    RECT rc;
    if (hwnd && GetClientRect(hwnd, &rc)) {
        POINT pt;
        pt.x = (rc.left + rc.right) / 2;
        pt.y = (rc.top + rc.bottom) / 2;
        ClientToScreen(hwnd, &pt);
        *cx = pt.x;
        *cy = pt.y;
        return;
    }
    *cx = GetSystemMetrics(SM_CXSCREEN) / 2;
    *cy = GetSystemMetrics(SM_CYSCREEN) / 2;
}
#endif

static void remote_release_all(MYAPP *app)
{
    remote_send_key(app, VK_CONTROL, 0);
    remote_send_key(app, VK_SHIFT  , 0);
    remote_send_key(app, VK_MENU   , 0);
    if (app->remote_btns) {
        app->remote_btns = 0;
        remote_send_mouse(app, 0, 0, 0, 0);
    }
    app->remote_ctrl_down = 0;
    app->remote_alt_down  = 0;
}

static void remote_enter(MYAPP *app)
{
    const char *url = (const char*)(intptr_t)player_get(app->player, PLAYER_KEY_URL, NULL);
    int kind = remote_stream_kind(url);
    if (!kind) {
        printf("remote control: only available for ffrdp/avudp streams\n");
        fflush(stdout);
        return;
    }
    app->remote_mode = 1;
    app->remote_kind = kind;
    app->remote_btns = 0;
    app->remote_inactive = 0;
    app->remote_timer_ms = ui_now_ms() - 20;
    // 进入时 Ctrl 仍按住（Ctrl+L）：该 Ctrl 按下没有转发给远端，等它抬起时也不同步。
    // Alt 不沿用 idev 的历史状态（失焦等情况下可能是残留值），按本次进入后真实按键事件跟踪，
    // 避免误触发 Ctrl+Alt+Q 退出。
    app->remote_ctrl_down     = (app->idev && idev_getkey(app->idev, VK_CONTROL)) ? 1 : 0;
    app->remote_alt_down      = 0;
    app->remote_ctrl_suppress = app->remote_ctrl_down;
    app->remote_l_suppress    = 1;
    app->pressed_btn          = BTN_NONE;
    app->zoom_armed = 0;
#ifdef WIN32
    {
        int cx, cy;
        remote_cursor_center(app, &cx, &cy);
        SetCursorPos(cx, cy);
    }
#endif
    if (app->vdev && !app->remote_cursor_hidden) {
        if (vdev_set(app->vdev, VDEV_KEY_CURSOR_HIDE, (void*)(intptr_t)1) == 0)
            app->remote_cursor_hidden = 1;
    }
#if !defined(WIN32)
    // 非 Windows：libhw 抓取并隐藏光标后把相对位移累加进 idev->curr_mouse_x/y，
    // 这里记录初值，remote_poll 按差值把相对位移发给远端
    if (app->idev) {
        IDEV *idev = (IDEV*)app->idev;
        app->remote_last_mx = idev->curr_mouse_x;
        app->remote_last_my = idev->curr_mouse_y;
    }
#endif
    printf("remote control: on (%s)  [Ctrl+Alt+Q to exit]\n", kind == 2 ? "avudp" : "ffrdp");
    fflush(stdout);
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void remote_leave(MYAPP *app)
{
    if (!app->remote_mode) return;
    remote_release_all(app);
    app->remote_mode = 0;
    app->remote_inactive = 0;
    app->remote_ctrl_suppress = 0;
    app->remote_l_suppress = 0;
    app->pressed_btn = BTN_NONE;
    if (app->remote_cursor_hidden) {
        // Windows: 恢复光标；非 Windows: libhw 解除指针抓取、恢复本机光标并把 idev 归位到当前指针位置
        vdev_set(app->vdev, VDEV_KEY_CURSOR_HIDE, (void*)0);
        app->remote_cursor_hidden = 0;
    }
    printf("remote control: off\n");
    fflush(stdout);
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void remote_toggle(MYAPP *app)
{
    if (app->remote_mode) remote_leave(app);
    else remote_enter(app);
}

static int remote_vk_is_ctrl(int vk)
{
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL;
}

static int remote_vk_is_alt(int vk)
{
    return vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

// 远程模式下的本地键盘事件（按下/抬起都要转发；本地退出组合键 Ctrl+Alt+Q 除外）
static void remote_key_event(MYAPP *app, int vk, int press)
{
    if (!app->remote_mode) return;

    if (vk == 'L' && app->remote_l_suppress) {
        // 进入模式那次的 L 仍按着：等它抬起之前不转发连发/抬起
        if (!press) app->remote_l_suppress = 0;
        return;
    }
    if (remote_vk_is_ctrl(vk)) {
        if (app->remote_ctrl_suppress) {
            // 进入模式时按住的 Ctrl 未发给远端，抬起也不同步
            if (!press) {
                app->remote_ctrl_suppress = 0;
                app->remote_ctrl_down = 0;
            }
            return;
        }
        app->remote_ctrl_down = press ? 1 : 0;
    } else if (remote_vk_is_alt(vk)) {
        app->remote_alt_down = press ? 1 : 0;
    }

    // 本地退出组合键：Ctrl+Alt+Q 的 Q 只在按下且两个修饰键都按住时触发，且不发给远端；
    // 已发给远端的 Ctrl/Alt 由 remote_leave -> remote_release_all 补发抬起。
    if (vk == 'Q' && press && app->remote_ctrl_down && app->remote_alt_down) {
        remote_leave(app);
        return;
    }
    remote_send_key(app, vk, press);
}

// 主循环按 ~20ms 调一次：光标钉回中心，按相对位移转发鼠标移动；处理窗口失焦/恢复
static void remote_poll(MYAPP *app)
{
    int now = ui_now_ms();
    if (!app->remote_mode) return;
    if ((int)(now - app->remote_timer_ms) < 20) return;
    app->remote_timer_ms = now;

    int active = 1;
#ifdef WIN32
    active = remote_win_active(app);
    if (active) {
        int cx, cy;
        POINT pt;
        remote_cursor_center(app, &cx, &cy);
        GetCursorPos(&pt);
        int dx = (pt.x - cx) * 2 / 3;
        int dy = (pt.y - cy) * 2 / 3;
        dx = clamp_int(dx, -127, 127);
        dy = clamp_int(dy, -127, 127);
        if (pt.x != cx || pt.y != cy) SetCursorPos(cx, cy);
        if (dx || dy) remote_send_mouse(app, dx, dy, app->remote_btns, 0);
    }
#else
    if (app->idev) {
        IDEV *idev = (IDEV*)app->idev;
        int mx = idev->curr_mouse_x;
        int my = idev->curr_mouse_y;
        int dx = mx - app->remote_last_mx;
        int dy = my - app->remote_last_my;
        app->remote_last_mx = mx;
        app->remote_last_my = my;
        if (dx || dy) remote_send_mouse(app, dx, dy, app->remote_btns, 0);
    }
#endif
    if (!active && !app->remote_inactive) {
        app->remote_inactive = 1;
        remote_release_all(app);
    } else if (active && app->remote_inactive) {
        app->remote_inactive = 0;
#ifdef WIN32
        {
            int cx, cy;
            remote_cursor_center(app, &cx, &cy);
            SetCursorPos(cx, cy);
        }
#endif
    }
}

static void player_toggle_record(MYAPP *app, const char *fixed)
{
    char file[256];
    if (player_get(app->player, PLAYER_KEY_RECORDING, NULL)) {
        player_set(app->player, PLAYER_KEY_RECFILE, NULL);
        printf("recording stopped\n");
    } else {
        if (fixed) snprintf(file, sizeof(file), "%s", fixed);
        else       gen_file_name(file, sizeof(file), "avi");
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

static void player_set_speed(MYAPP *app, int speed)
{
    if (speed < 10)  speed = 10;
    if (speed > 300) speed = 300;
    player_set(app->player, PLAYER_KEY_SPEED, (void*)(intptr_t)speed);
    printf("speed value: %d%%\n", speed);
    fflush(stdout);
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void player_adjust_speed(MYAPP *app, int delta)
{
    int speed = (int)player_get(app->player, PLAYER_KEY_SPEED, NULL);
    player_set_speed(app, speed + delta);
}

static void player_toggle_speed_type(MYAPP *app)
{
    int type = !player_get(app->player, PLAYER_KEY_SPEED_TYPE, NULL);
    player_set(app->player, PLAYER_KEY_SPEED_TYPE, (void*)(intptr_t)type);
    printf("speed type: %s\n", type ? "sonic" : "swresample");
    fflush(stdout);
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void player_step(MYAPP *app, int dir)
{
    if (app->live) return; // 直播流不支持单步
    player_set(app->player, PLAYER_KEY_STEP, (void*)(intptr_t)dir);
    printf("step %s\n", dir > 0 ? "forward" : "backward");
    fflush(stdout);
    app->play_completed = 0;
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void player_toggle_stretch(MYAPP *app)
{
    int v = !player_get(app->player, PLAYER_KEY_STRETCH, NULL);
    player_set(app->player, PLAYER_KEY_STRETCH, (void*)(intptr_t)v);
    printf("stretch: %s\n", v ? "on" : "off");
    fflush(stdout);
    app->need_redraw = 1;
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->last_active_ms = ui_now_ms();
}

static void player_toggle_rotate(MYAPP *app)
{
    if (!app->vdev) return;
    app->rotate = (app->rotate + 90) % 360;
    update_surface_layout(app);
    app->need_redraw = 1;
    app->last_active_ms = ui_now_ms();
    printf("rotate: %d\n", app->rotate);
    fflush(stdout);
}

static void player_resize_to_video(MYAPP *app)
{
    if (!app->vdev) return;
    if ((int)vdev_get(app->vdev, VDEV_KEY_FULLSCREEN, NULL)) {
        printf("resize: ignored in fullscreen\n");
        fflush(stdout);
        return;
    }
    int vw = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH , NULL);
    int vh = (int)player_get(app->player, PLAYER_KEY_VIDEO_HEIGHT, NULL);
    if (vw <= 0 || vh <= 0) return;
    if (app->rotate == 90 || app->rotate == 270) { int t = vw; vw = vh; vh = t; }
    char val[64];
    snprintf(val, sizeof(val), "%d,%d", vw, vh);
    int ret = (int)vdev_set(app->vdev, VDEV_KEY_RESIZE, val);
    printf("resize: %dx%d (%s)\n", vw, vh, ret == 0 ? "ok" : "failed");
    fflush(stdout);
    app->last_active_ms = ui_now_ms();
}

static void apply_volume_db(MYAPP *app, int db)
{
    if (db > 12)  db = 12;
    if (db < -30) db = -30;
    player_set(app->player, PLAYER_KEY_VOLUME, (void*)(intptr_t)db);
    if (db > -30) app->vol_saved_db = db;
    app->last_active_ms = ui_now_ms();
    app->dirty_bottom = 1;
}

static int volume_from_x(MYAPP *app, int x)
{
    UILAYOUT *L = &app->L;
    if (L->vol_w <= 0) return 0;
    int dx = x - L->vol_x;
    if (dx < 0) dx = 0;
    if (dx > L->vol_w) dx = L->vol_w;
    int db = -30 + (int)((int64_t)42 * dx / L->vol_w);
    if (db > 12)  db = 12;
    if (db < -30) db = -30;
    return db;
}

static void player_toggle_mute(MYAPP *app)
{
    int db = (int)(intptr_t)player_get(app->player, PLAYER_KEY_VOLUME, NULL);
    if (db <= -30) {
        int restore = app->vol_saved_db;
        if (restore <= -30) restore = 0;
        apply_volume_db(app, restore);
    } else {
        app->vol_saved_db = db;
        apply_volume_db(app, -30);
    }
}

static int progress_pos_ms_at(MYAPP *app, int x)
{
    int duration = (int)(intptr_t)player_get(app->player, PLAYER_KEY_MEDIA_DURATION, NULL);
    UILAYOUT *L = &app->L;
    if (duration <= 0 || L->progress_w <= 0) return -1;
    int dx = x - L->progress_x;
    if (dx < 0) dx = 0;
    if (dx > L->progress_w) dx = L->progress_w;
    return (int)((int64_t)duration * dx / L->progress_w);
}

static void player_open_dialog(MYAPP *app)
{
    char file[256];
    // vdev_get 返回 long（句柄/整数一律 long 传），要经 intptr_t 才能转指针
    if (0 == open_file_dialog((void*)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL), file, sizeof(file))) {
        reset_zoom(app);
        snprintf(app->url, sizeof(app->url), "%s", file);
        update_base_name(app, file);
        app->play_completed = 0;
        app->dirty_top = 1;
        player_set(app->player, PLAYER_KEY_URL, file);
        player_set(app->player, PLAYER_KEY_STATE, (void*)4);
    }
}

static void draw_btn_bg(BMP *bmp, HITRECT *h, int hover, int enabled, float s)
{
    uint32_t c = COL_BTN_BG;
    if (!enabled) c = COL_BTN_BG_DIS;
    else if (hover) c = COL_BTN_BG_HOVER;
    fill_rect(bmp, h->x, h->y, h->w, h->h, c);
    if (hover && enabled) {
        int th = scl(s, 2);
        fill_rect(bmp, h->x, h->y, h->w, th, COL_ACCENT);
        fill_rect(bmp, h->x, h->y + h->h - th, h->w, th, COL_ACCENT);
        fill_rect(bmp, h->x, h->y, th, h->h, COL_ACCENT);
        fill_rect(bmp, h->x + h->w - th, h->y, th, h->h, COL_ACCENT);
    }
}

static void draw_btn_icon(MYAPP *app, BMP *bmp, int id, int x, int y, int sz, uint32_t c)
{
    switch (id) {
    case BTN_PLAY: {
        int st = (int)player_get(app->player, PLAYER_KEY_STATE, NULL);
        if (st == 1 && !app->play_completed) icon_pause(bmp, x, y, sz, c);
        else icon_play(bmp, x, y, sz, c);
        break;
    }
    case BTN_PREV:      icon_prev(bmp, x, y, sz, c); break;
    case BTN_NEXT:      icon_next(bmp, x, y, sz, c); break;
    case BTN_SPEED_DEC: icon_minus(bmp, x, y, sz, c); break;
    case BTN_SPEED_INC: icon_plus(bmp, x, y, sz, c); break;
    case BTN_OPEN:      icon_folder(bmp, x, y, sz, c); break;
    case BTN_ZOOM:      icon_zoom(bmp, x, y, sz, c); break;
    case BTN_RESTORE:   icon_fit(bmp, x, y, sz, c); break;
    case BTN_FULLSCREEN: {
        int fs = (int)vdev_get(app->vdev, VDEV_KEY_FULLSCREEN, NULL);
        icon_fullscreen(bmp, x, y, sz, c, fs);
        break;
    }
    case BTN_CLOSE:     icon_close(bmp, x, y, sz, c); break;
    case BTN_VOL_ICON: {
        int db = (int)(intptr_t)player_get(app->player, PLAYER_KEY_VOLUME, NULL);
        icon_speaker(bmp, x, y, sz, c, db <= -30);
        break;
    }
    default: break;
    }
}

static void draw_icon_btn(MYAPP *app, BMP *bmp, int id, int enabled)
{
    HITRECT *h = find_hit(app, id);
    if (!h) return;
    draw_btn_bg(bmp, h, app->hover_id == id, enabled, app->ui_scale);
    int sz = scl(app->ui_scale, 16);
    int ix = h->x + (h->w - sz) / 2;
    int iy = h->y + (h->h - sz) / 2;
    draw_btn_icon(app, bmp, id, ix, iy, sz, enabled ? COL_TEXT : COL_DISABLED);
}

static void draw_labeled_btn(MYAPP *app, BMP *bmp, int id, const char *label, int enabled)
{
    HITRECT *h = find_hit(app, id);
    if (!h) return;
    draw_btn_bg(bmp, h, app->hover_id == id, enabled, app->ui_scale);
    float s = app->ui_scale;
    uint32_t c = enabled ? COL_TEXT : COL_DISABLED;
    int sz = scl(s, 16);
    if (app->L.compact) {
        int ix = h->x + (h->w - sz) / 2;
        int iy = h->y + (h->h - sz) / 2;
        draw_btn_icon(app, bmp, id, ix, iy, sz, c);
    } else {
        int tw = text_w(label, s);
        int content_w = sz + scl(s, 6) + tw;
        int x = h->x + (h->w - content_w) / 2;
        int iy = h->y + (h->h - sz) / 2;
        draw_btn_icon(app, bmp, id, x, iy, sz, c);
        int ty = h->y + (h->h - text_h(s)) / 2;
        draw_text(bmp, x + sz + scl(s, 6), ty, s, c, label);
    }
}

static void draw_top(MYAPP *app)
{
    float s = app->ui_scale;
    BMP *bmp = vdev_lock(app->vdev, 1);
    if (!bmp || !bmp->pdata) { if (bmp) vdev_unlock(app->vdev, 1); return; }

    // 远程控制模式：overlay 只保留当前处于远程控制模式的提示条，不画其它按钮/信息
    if (app->remote_mode) {
        int th = text_h(s);
        int bh = bmp->height;
        fill_rect(bmp, 0, 0, bmp->width, bh, 0x00000000u); // 其余区域全透明
        const char *rbuf = "remote control";
        int rw = text_w(rbuf, s);
        int pad_x = scl(s, 6);
        int pw = rw + pad_x * 2;
        int ph = th + scl(s, 2);
        if (ph > bh) ph = bh;
        if (pw > bmp->width) pw = bmp->width;
        int px = (bmp->width - pw) / 2;
        if (px < 0) px = 0;
        int py = 0; // 贴窗口/屏幕最上沿，不留空白
        int tx = (bmp->width - rw) / 2;
        if (tx < 0) tx = 0;
        fill_rect(bmp, px, py, pw, ph, 0xE6FFC107u);
        draw_text(bmp, tx, py + (ph - th) / 2, s, 0xFF14181Fu, rbuf);
        vdev_unlock(app->vdev, 1);
        return;
    }

    fill_rect(bmp, 0, 0, bmp->width, bmp->height, COL_BAR_BG);
    fill_rect(bmp, 0, bmp->height - scl(s, 2), bmp->width, scl(s, 2), COL_BAR_LINE);

    int st = (int)player_get(app->player, PLAYER_KEY_STATE, NULL);
    const char *status = "PLAYING";
    uint32_t sc = COL_GREEN;
    if (st == 2) { status = "PAUSED"; sc = COL_AMBER; }
    else if (app->play_completed) { status = "COMPLETED"; sc = COL_ACCENT; }
    else if (st == 0) { status = "STOPPED"; sc = COL_GRAY; }

    int cy = bmp->height / 2;
    int dot_r = scl(s, 5);
    int dot_x = app->L.margin + dot_r;
    fill_circle(bmp, dot_x, cy, dot_r, sc);

    int tx = dot_x + dot_r + scl(s, 8);
    int ty = (bmp->height - text_h(s)) / 2;
    draw_text(bmp, tx, ty, s, COL_TEXT, status);
    int x_after = tx + text_w(status, s) + scl(s, 14);

    char info[220];
    int vw = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH , NULL);
    int vh = (int)player_get(app->player, PLAYER_KEY_VIDEO_HEIGHT, NULL);
    if (vw > 0 && vh > 0) {
        int fps = (int)player_get(app->player, PLAYER_KEY_VIDEO_FPS, NULL);
        if (fps <= 0) {
            int fms = (int)player_get(app->player, "i_frame_ms", NULL);
            if (fms > 0) fps = 1000 / fms;
        }
        char codec[32] = "";
        const char *cs = (const char*)(intptr_t)player_get(app->player, PLAYER_KEY_VIDEO_CODEC, NULL);
        if (cs) {
            int k = 0;
            for (; cs[k] && k < (int)sizeof(codec) - 1; k++) {
                char ch = cs[k];
                if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                codec[k] = ch;
            }
            codec[k] = 0;
        }
        char hwbuf[40] = "SW";
        const char *hws = (const char*)(intptr_t)player_get(app->player, PLAYER_KEY_HWDEC, NULL);
        if (hws && hws[0]) {
            int k = 0;
            hwbuf[k++] = 'H'; hwbuf[k++] = 'W'; hwbuf[k++] = ':';
            for (int i = 0; hws[i] && k < (int)sizeof(hwbuf) - 1; i++) {
                char ch = hws[i];
                if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                hwbuf[k++] = ch;
            }
            hwbuf[k] = 0;
        }
        int dr = app->datarate_total / 1024;
        if (dr < 0) dr = 0;
        snprintf(info, sizeof(info), "%dx%d  %dFPS  %s  %s  %dKB/s",
                 vw, vh, fps, codec[0] ? codec : "?", hwbuf, dr);
    } else {
        snprintf(info, sizeof(info), "--");
    }
    int info_w = text_w(info, s);
    int right_limit = app->L.max_x - scl(s, 10);
    int ix = right_limit - info_w;
    if (ix < x_after) ix = x_after;
    draw_text_limit(bmp, ix, ty, s, COL_TEXT, info, -1);
    int fn_w = ix - scl(s, 12) - x_after;
    if (fn_w > 0 && app->base_name[0])
        draw_text_limit(bmp, x_after, ty, s, COL_TEXT_DIM, app->base_name, fn_w);

    // maximize/restore button (top right, left of minimize)
    {
        HITRECT xh;
        xh.id = BTN_MAXIMIZE; xh.x = app->L.max_x; xh.y = app->L.max_y;
        xh.w = app->L.max_w; xh.h = app->L.max_h;
        draw_btn_bg(bmp, &xh, app->hover_id == BTN_MAXIMIZE, 1, s);
        int sz = scl(s, 14);
        int x0 = xh.x + (xh.w - sz) / 2;
        int y0 = xh.y + (xh.h - sz) / 2;
        if (window_is_maximized(app)) icon_restore(bmp, x0, y0, sz, COL_TEXT);
        else                          icon_maximize(bmp, x0, y0, sz, COL_TEXT);
    }

    // minimize button (top right, left of close)
    {
        HITRECT mh;
        mh.id = BTN_MINIMIZE; mh.x = app->L.min_x; mh.y = app->L.min_y;
        mh.w = app->L.min_w; mh.h = app->L.min_h;
        draw_btn_bg(bmp, &mh, app->hover_id == BTN_MINIMIZE, 1, s);
        int sz = scl(s, 14);
        int mx = mh.x + (mh.w - sz) / 2;
        int my = mh.y + (mh.h - sz) / 2;
        icon_minimize(bmp, mx, my, sz, COL_TEXT);
    }

    // close button (top right)
    {
        HITRECT ch;
        ch.id = BTN_CLOSE; ch.x = app->L.close_x; ch.y = app->L.close_y;
        ch.w = app->L.close_w; ch.h = app->L.close_h;
        draw_btn_bg(bmp, &ch, app->hover_id == BTN_CLOSE, 1, s);
        int sz = scl(s, 14);
        int cx = ch.x + (ch.w - sz) / 2;
        int cy = ch.y + (ch.h - sz) / 2;
        icon_close(bmp, cx, cy, sz, COL_TEXT);
    }

    vdev_unlock(app->vdev, 1);
}

static void draw_bottom(MYAPP *app)
{
    float s = app->ui_scale;
    UILAYOUT *L = &app->L;
    BMP *bmp = vdev_lock(app->vdev, 2);
    if (!bmp || !bmp->pdata) { if (bmp) vdev_unlock(app->vdev, 2); return; }

    fill_rect(bmp, 0, 0, bmp->width, bmp->height, COL_BAR_BG);
    fill_rect(bmp, 0, 0, bmp->width, scl(s, 2), COL_BAR_LINE);

    // ---- progress row ----
    int duration = (int)(intptr_t)player_get(app->player, PLAYER_KEY_MEDIA_DURATION, NULL);
    int position = (int)(intptr_t)player_get(app->player, PLAYER_KEY_MEDIA_POSITION, NULL);
    if (app->drag_mode == 1) {
        int pos = progress_pos_ms_at(app, app->drag_x);
        if (pos >= 0) position = pos;
    }
    if (duration < 0) duration = 0;
    if (position < 0) position = 0;
    if (duration > 0 && position > duration) position = duration;

    fill_rect(bmp, L->progress_x, L->progress_y, L->progress_w, L->progress_h, COL_TRACK);
    int knob_r = scl(s, 6);
    int kx = L->progress_x;
    if (duration > 0 && L->progress_w > 0)
        kx = L->progress_x + (int)((int64_t)L->progress_w * position / duration);
    if (kx > L->progress_x + L->progress_w) kx = L->progress_x + L->progress_w;
    int fillw = kx - L->progress_x;
    if (fillw > 0) fill_rect(bmp, L->progress_x, L->progress_y, fillw, L->progress_h, COL_ACCENT);
    int kcy = L->progress_y + L->progress_h / 2;
    fill_circle(bmp, kx, kcy, knob_r, COL_WHITE);

    char cur[16], tot[16], tbuf[48];
    fmt_time(cur, sizeof(cur), position);
    fmt_time(tot, sizeof(tot), duration);
    snprintf(tbuf, sizeof(tbuf), "%s / %s", cur, tot);
    int ty = (L->row1_h - text_h(s)) / 2 + (L->compact == 2 ? 0 : scl(s, 2));
    draw_text_limit(bmp, L->time_x, ty, s, COL_TEXT, tbuf, L->time_w + scl(s, 4));

    if (L->compact == 2) {
        vdev_unlock(app->vdev, 2);
        return;
    }

    // ---- control row ----
    draw_labeled_btn(app, bmp, BTN_OPEN, "OPEN", 1);
    draw_icon_btn(app, bmp, BTN_PREV, 1);
    draw_icon_btn(app, bmp, BTN_PLAY, app->live ? 0 : 1); // 直播流不支持暂停
    draw_icon_btn(app, bmp, BTN_NEXT, app->live ? 0 : 1);
    draw_icon_btn(app, bmp, BTN_SPEED_DEC, 1);
    draw_icon_btn(app, bmp, BTN_SPEED_INC, 1);

    // speed readout (click to reset 100%)
    {
        HITRECT *h = find_hit(app, BTN_SPEED_RESET);
        if (h) {
            draw_btn_bg(bmp, h, app->hover_id == BTN_SPEED_RESET, 1, s);
            int speed = (int)player_get(app->player, PLAYER_KEY_SPEED, NULL);
            char sbuf[16];
            format_speed(sbuf, sizeof(sbuf), speed > 0 ? speed : 100);
            draw_text_center(bmp, h->x, h->y, h->w, h->h, s, COL_TEXT, sbuf);
        }
    }
    // speed mode: MODE 1 = swresample (pitch changes), MODE 2 = sonic (keep pitch)
    {
        HITRECT *h = find_hit(app, BTN_SPEED_MODE);
        if (h) {
            draw_btn_bg(bmp, h, app->hover_id == BTN_SPEED_MODE, 1, s);
            int sonic = player_get(app->player, PLAYER_KEY_SPEED_TYPE, NULL) ? 1 : 0;
            const char *label = sonic ? "MODE 2" : "MODE 1";
            draw_text_center(bmp, h->x, h->y, h->w, h->h, s, COL_TEXT, label);
        }
    }
    // volume icon + slider + dB text
    draw_icon_btn(app, bmp, BTN_VOL_ICON, 1);
    {
        int db = (int)(intptr_t)player_get(app->player, PLAYER_KEY_VOLUME, NULL);
        int track_h = scl(s, 5);
        int cy = L->row2_y + L->row2_h / 2;
        int ty0 = cy - track_h / 2;
        fill_rect(bmp, L->vol_x, ty0, L->vol_w, track_h, COL_TRACK);
        int frac = db + 30;
        if (frac < 0) frac = 0;
        if (frac > 42) frac = 42;
        int vx = L->vol_x + L->vol_w * frac / 42;
        if (vx > L->vol_x) fill_rect(bmp, L->vol_x, ty0, vx - L->vol_x, track_h, COL_ACCENT);
        fill_circle(bmp, vx, cy, scl(s, 5), COL_WHITE);
        char dbuf[16];
        if (db > 0) snprintf(dbuf, sizeof(dbuf), "+%ddB", db);
        else        snprintf(dbuf, sizeof(dbuf), "%ddB", db);
        int dty = cy - text_h(s) / 2;
        draw_text_limit(bmp, L->vol_db_x, dty, s, COL_TEXT, dbuf, L->vol_db_w + scl(s, 2));
    }
    draw_labeled_btn(app, bmp, BTN_ZOOM, "ZOOM", 1);
    draw_labeled_btn(app, bmp, BTN_RESTORE, "RESTORE", app->zoom_active ? 1 : 0);
    draw_icon_btn(app, bmp, BTN_FULLSCREEN, 1);

    vdev_unlock(app->vdev, 2);
}

static void draw_selection(MYAPP *app)
{
    float s = app->ui_scale;
    BMP *bmp = vdev_lock(app->vdev, 3);
    if (!bmp || !bmp->pdata) { if (bmp) vdev_unlock(app->vdev, 3); return; }

    int w = bmp->width, h = bmp->height;
    for (int y = 0; y < h; y++) {
        uint32_t *row = (uint32_t*)((uint8_t*)bmp->pdata + (size_t)y * bmp->stride);
        for (int x = 0; x < w; x++) row[x] = 0x80000000u;
    }

    int dragging = (app->drag_mode == 3);
    int x0 = app->sel_x0, y0 = app->sel_y0, x1 = app->sel_x1, y1 = app->sel_y1, t;
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { t = y0; y0 = y1; y1 = t; }
    x0 = clamp_int(x0, 0, w - 1);
    x1 = clamp_int(x1, 0, w - 1);
    y0 = clamp_int(y0, 0, h - 1);
    y1 = clamp_int(y1, 0, h - 1);

    if (dragging && x1 > x0 && y1 > y0) {
        for (int y = y0; y <= y1; y++) {
            uint32_t *row = (uint32_t*)((uint8_t*)bmp->pdata + (size_t)y * bmp->stride);
            memset(row + x0, 0, (size_t)(x1 - x0 + 1) * 4);
        }
        int bw = scl(s, 2);
        fill_rect(bmp, x0, y0, x1 - x0 + 1, bw, COL_ACCENT);
        fill_rect(bmp, x0, y1 - bw + 1, x1 - x0 + 1, bw, COL_ACCENT);
        fill_rect(bmp, x0, y0, bw, y1 - y0 + 1, COL_ACCENT);
        fill_rect(bmp, x1 - bw + 1, y0, bw, y1 - y0 + 1, COL_ACCENT);

        int cm = scl(s, 18);
        int cmh = cm < (x1 - x0) / 2 ? cm : (x1 - x0) / 2;
        int cmv = cm < (y1 - y0) / 2 ? cm : (y1 - y0) / 2;
        int ct = scl(s, 3);
        uint32_t cc = COL_WHITE;
        if (cmh > 0 && cmv > 0) {
            fill_rect(bmp, x0, y0, cmh, ct, cc);
            fill_rect(bmp, x0, y0, ct, cmv, cc);
            fill_rect(bmp, x1 - cmh + 1, y0, cmh, ct, cc);
            fill_rect(bmp, x1 - ct + 1, y0, ct, cmv, cc);
            fill_rect(bmp, x0, y1 - ct + 1, cmh, ct, cc);
            fill_rect(bmp, x0, y1 - cmv + 1, ct, cmv, cc);
            fill_rect(bmp, x1 - cmh + 1, y1 - ct + 1, cmh, ct, cc);
            fill_rect(bmp, x1 - ct + 1, y1 - cmv + 1, ct, cmv, cc);
        }

        int rect[4];
        if (sel_to_src_rect(app, app->sel_x0, app->sel_y0, app->sel_x1, app->sel_y1, rect) == 0) {
            int vw = (int)player_get(app->player, PLAYER_KEY_VIDEO_WIDTH, NULL);
            double zoom = rect[2] > 0 ? (double)vw / rect[2] : 1.0;
            char lbuf[64];
            snprintf(lbuf, sizeof(lbuf), "%dx%d  %.1fx", rect[2], rect[3], zoom);
            int lw = text_w(lbuf, s) + scl(s, 14);
            int lh = text_h(s) + scl(s, 10);
            int lx = x0;
            if (lx + lw > w - app->L.margin) lx = w - app->L.margin - lw;
            if (lx < app->L.margin) lx = app->L.margin;
            int ly = y0 - lh - scl(s, 8);
            if (ly < scl(s, 8)) ly = y0 + scl(s, 8);
            fill_rect(bmp, lx, ly, lw, lh, 0xA0000000u);
            draw_text(bmp, lx + scl(s, 7), ly + scl(s, 5), s, COL_WHITE, lbuf);
        }
    }

    char hint[128];
    if (dragging) snprintf(hint, sizeof(hint), "DRAG TO ZOOM   RELEASE TO APPLY   ESC / RIGHT CLICK TO CANCEL");
    else          snprintf(hint, sizeof(hint), "DRAG ON VIDEO TO SELECT ZOOM AREA   ESC / RIGHT CLICK TO CANCEL");
    if (text_w(hint, s) > w - app->L.margin * 2) {
        if (dragging) snprintf(hint, sizeof(hint), "DRAG TO ZOOM   RELEASE: APPLY   ESC: CANCEL");
        else          snprintf(hint, sizeof(hint), "DRAG TO SELECT ZOOM AREA   ESC: CANCEL");
    }
    {
        int hw = text_w(hint, s) + scl(s, 20);
        int hh = text_h(s) + scl(s, 12);
        int hx = (w - hw) / 2;
        int hy = h - scl(s, 18) - hh;
        if (hx < 0) { hx = 0; hw = w; }
        fill_rect(bmp, hx, hy, hw, hh, 0x99000000u);
        draw_text_center(bmp, hx, hy, hw, hh, s, COL_WHITE, hint);
    }
    vdev_unlock(app->vdev, 3);
}

static int refresh_window_metrics(MYAPP *app)
{
    int ww  = (int)vdev_get(app->vdev, VDEV_KEY_WIDTH, NULL);
    int wh  = (int)vdev_get(app->vdev, VDEV_KEY_HEIGHT, NULL);
    int dpi = (int)vdev_get(app->vdev, VDEV_KEY_DPI, NULL);
    if (dpi <= 0) dpi = 96;
    if (ww  <= 0) ww  = 640;
    if (wh  <= 0) wh  = 480;
    if (ww == app->win_w && wh == app->win_h && dpi == app->dpi && app->ui_scale > 0) return 0;

    app->win_w = ww;
    app->win_h = wh;
    app->dpi   = dpi;
    double s_size = ww / 1280.0 < wh / 720.0 ? ww / 1280.0 : wh / 720.0;
    double s_dpi  = dpi / 96.0;
    double s = s_size > s_dpi ? s_size : s_dpi;
    if (s < 1.0) s = 1.0;
    if (s > 4.0) s = 4.0;
    app->ui_scale = (float)s;
    layout_update(app);
    app->layout_dirty = 1;
    app->dirty_top = 1;
    app->dirty_bottom = 1;
    app->dirty_sel = 1;
    return 1;
}
#endif

// 当前坐标命中的可点击 UI 按钮 id（BTN_NONE = 不在任何按钮上）；与 LBTNDOWN 的判定顺序一致
static int ui_btn_hit_id(MYAPP *app, int x, int y)
{
    if (app->bottom_shown == 1 && y >= app->win_h - app->L.bottom_h) {
        int idx = ui_hit_bottom(app, x, y);
        return idx >= 0 ? app->L.hits[idx].id : BTN_NONE;
    }
    if (app->bars_shown == 1 && y < app->L.top_h) {
        if (ui_hit_top_close(app, x, y))    return BTN_CLOSE;
        if (ui_hit_top_minimize(app, x, y)) return BTN_MINIMIZE;
        if (ui_hit_top_maximize(app, x, y)) return BTN_MAXIMIZE;
    }
    return BTN_NONE;
}

// 按钮点击动作：按下时只记录 pressed_btn，鼠标放开且仍落在同一按钮上才调用这里
static void ui_btn_activate(MYAPP *app, int id)
{
    switch (id) {
    case BTN_PLAY:        player_toggle_pause(app); break;
    case BTN_PREV:        player_step(app, -1); break;
    case BTN_NEXT:        player_step(app, +1); break;
    case BTN_OPEN:        player_open_dialog(app); break;
    case BTN_SPEED_DEC:   player_adjust_speed(app, -10); break;
    case BTN_SPEED_INC:   player_adjust_speed(app, +10); break;
    case BTN_SPEED_RESET: player_set_speed(app, 100); break;
    case BTN_SPEED_MODE:  player_toggle_speed_type(app); break;
    case BTN_VOL_ICON:    player_toggle_mute(app); break;
    case BTN_ZOOM:
        app->zoom_armed = 1;
        app->dirty_sel = 1;
        app->last_active_ms = ui_now_ms();
        break;
    case BTN_RESTORE:
        if (app->zoom_active) reset_zoom(app);
        break;
    case BTN_FULLSCREEN: {
        int fs = (int)vdev_get(app->vdev, VDEV_KEY_FULLSCREEN, NULL);
        vdev_set(app->vdev, VDEV_KEY_FULLSCREEN, (void*)(intptr_t)(fs ? 0 : 1));
        app->dirty_top = 1;
        app->dirty_bottom = 1;
        app->last_active_ms = ui_now_ms();
        break;
    }
    case BTN_CLOSE:
        vdev_set(app->vdev, VDEV_KEY_STATE, (void*)0);
        break;
    case BTN_MINIMIZE:
#ifdef WIN32
        {
            HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
            if (hwnd) ShowWindow(hwnd, SW_MINIMIZE);
        }
#endif
        break;
    case BTN_MAXIMIZE:
        toggle_window_maximize(app);
        break;
    default: break;
    }
}

static long my_idev_cb(void *cbctx, int type, void *buf, int len)
{
    MYAPP *app  = cbctx;
    IDEV  *idev = buf;
    switch (type) {
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    case VDEV_CALLBACK_VDEV_INITED:
        app->need_redraw = 1;
        break;
    case VDEV_CALLBACK_VDEV_RESIZE:
        app->need_redraw = 1;
        break;
    case VDEV_CALLBACK_VDEV_PAINT:
        app->need_redraw = 1;
        app->dirty_top = 1;
        app->dirty_bottom = 1;
        app->dirty_sel = 1;
        break;
    case VDEV_CALLBACK_VDEV_CLOSED:
        break;
#endif
    case IDEV_CALLBACK_KEY_EVENT: {
        int press = buf ? 1 : 0;
        if (app->remote_mode) {
            // 远程控制模式：全部按键（含抬起）转发给远端，本地组合键 Ctrl+Alt+Q 退出
            if (len > 0) remote_key_event(app, len, press);
            break;
        }
        if (!press) break;
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
        if (len == VK_ESCAPE) {
            if (app->zoom_armed || app->drag_mode == 3) {
                cancel_selection(app);
                app->right_cancel = 0;
                return 0;
            }
            return 1;
        }
        int ctrl = app->idev ? idev_getkey(app->idev, VK_CONTROL) : 0;
        if (ctrl) {
            // 与 v1.9 testplayer（player.rc 的 accelerator）保持一致：全部为 Ctrl 组合键
            // v1.9 的 Ctrl+A/V(切流)、Ctrl+D(清晰度)、Ctrl+E(效果)、Ctrl+R(渲染类型)、
            // Ctrl+Y(目标检测) 在 v2 中暂无对应能力，不处理；Ctrl+L 进入远程控制（退出用 Ctrl+Alt+Q）。
            switch (len) {
            case 'O':     player_open_dialog(app);       break;
            case 'M':     player_toggle_stretch(app);    break;
            case VK_DOWN: player_adjust_speed(app, -10); break;
            case VK_UP:   player_adjust_speed(app, +10); break;
            case 'T':     player_toggle_speed_type(app); break;
            case 'X':     player_toggle_rotate(app);     break;
            case 'C':     player_toggle_record(app, "record.mp4"); break;
            case 'W':     player_resize_to_video(app);   break;
            case 'L':
                remote_toggle(app);
                break;
            case 'I':
                app->datarate_show = !app->datarate_show;
                printf("datarate: %s\n", app->datarate_show ? "on" : "off");
                fflush(stdout);
                break;
            case 'B':     player_step(app, -1);      break;
            case 'F':     player_step(app, +1);      break;
            case 'S':     player_take_snapshot(app); break;
            case '0':     reset_zoom(app);           break;
            }
        } else {
            // 无修饰键的快捷操作（空格播放/暂停、, . 单步等）
            switch (len) {
            case ' ':
                player_toggle_pause(app);
                break;
            case 'S': player_toggle_stretch(app); break;
            case VK_OEM_MINUS: player_adjust_speed(app, -10); break;
            case VK_OEM_PLUS:  player_adjust_speed(app, +10); break;
            case 'R': player_toggle_record(app, NULL); break;
            case 'P': player_take_snapshot(app); break;
            case 'O': player_open_dialog(app);   break;
            case '0': reset_zoom(app);           break;
            // 注意：Windows 下 , . 的 wParam 是 VK_OEM_COMMA(0xBC) / VK_OEM_PERIOD(0xBE)，不是 ASCII ',' '.'
            case VK_OEM_COMMA:  player_step(app, -1); break;
            case VK_OEM_PERIOD: player_step(app, +1); break;
            }
        }
        app->last_active_ms = ui_now_ms();
        app->dirty_top = 1;
        app->dirty_bottom = 1;
#endif
        break;
    }
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    case IDEV_CALLBACK_MOUSE_MOVE:
        if (!idev) break;
        if (app->remote_mode) break; // 远程模式：相对移动由 remote_poll 轮询光标发送
        app->mouse_x = idev->curr_mouse_x;
        app->mouse_y = idev->curr_mouse_y;
        app->mouse_valid = 1;
        app->last_active_ms = ui_now_ms();
        if (app->drag_mode == 3 && (idev->curr_mouse_btns & 1)) {
            app->sel_x1 = clamp_int(idev->curr_mouse_x, 0, app->win_w - 1);
            app->sel_y1 = clamp_int(idev->curr_mouse_y, 0, app->win_h - 1);
            app->dirty_sel = 1;
        } else if (app->drag_mode == 1 && (idev->curr_mouse_btns & 1)) {
            app->drag_x = idev->curr_mouse_x;
            app->dirty_bottom = 1;
        } else if (app->drag_mode == 2 && (idev->curr_mouse_btns & 1)) {
            apply_volume_db(app, volume_from_x(app, idev->curr_mouse_x));
        } else if (app->pending_left && (idev->curr_mouse_btns & 1)) {
            int dx = idev->curr_mouse_x - app->ldown_x;
            int dy = idev->curr_mouse_y - app->ldown_y;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx + dy >= scl(app->ui_scale, 6)) {
                // drag on video is ignored unless ZOOM mode was armed via the ZOOM button
                app->pending_left = 0;
            }
        }
        break;
    case IDEV_CALLBACK_MOUSE_LBTNDOWN:
        if (!idev) break;
        if (app->remote_mode) {
            app->remote_btns |= 1;
            remote_send_mouse(app, 0, 0, app->remote_btns, 0);
            break;
        }
        app->mouse_x = idev->curr_mouse_x;
        app->mouse_y = idev->curr_mouse_y;
        app->mouse_valid = 1;
        app->last_active_ms = ui_now_ms();
        {
            int mx = idev->curr_mouse_x, my = idev->curr_mouse_y;
            if (app->zoom_armed || app->drag_mode == 3) {
                app->drag_mode = 3;
                app->pending_left = 0;
                app->swallow_up = 0;
                app->sel_x0 = app->sel_x1 = clamp_int(mx, 0, app->win_w - 1);
                app->sel_y0 = app->sel_y1 = clamp_int(my, 0, app->win_h - 1);
                app->dirty_sel = 1;
                break;
            }
            if (app->bottom_shown == 1 && my >= app->win_h - app->L.bottom_h) {
                int idx = ui_hit_bottom(app, mx, my);
                app->swallow_up = 1;
                app->pressed_btn = BTN_NONE;
                if (idx >= 0) {
                    int id = app->L.hits[idx].id;
                    if (id == BTN_PROGRESS) {
                        app->drag_mode = 1;
                        app->drag_x = mx;
                        app->swallow_up = 0;
                        app->dirty_bottom = 1;
                    } else if (id == BTN_VOL_SLIDER) {
                        app->drag_mode = 2;
                        app->swallow_up = 0;
                        apply_volume_db(app, volume_from_x(app, mx));
                    } else {
                        // 按钮：按下只记录，放开时仍在同一按钮上才执行（见 LBTNUP）
                        app->pressed_btn = id;
                    }
                }
                break;
            }
            if (app->bars_shown == 1 && my < app->L.top_h) {
                int topid;
                app->swallow_up = 1;
                app->pressed_btn = BTN_NONE;
                if (ui_hit_top_close(app, mx, my))         topid = BTN_CLOSE;
                else if (ui_hit_top_minimize(app, mx, my)) topid = BTN_MINIMIZE;
                else if (ui_hit_top_maximize(app, mx, my)) topid = BTN_MAXIMIZE;
                else                                       topid = BTN_NONE;
                if (topid != BTN_NONE) {
                    app->pressed_btn = topid;   // 窗口按钮同样放开时在同一按钮上才执行
                } else if (top_click_is_double(app, mx, my)) {
                    // 双击顶部标题栏空白处：切换最大化/还原
                    app->swallow_up = 1;
                    toggle_window_maximize(app);
                } else {
#ifdef WIN32
                    // frameless window: drag by pressing and moving on the top bar
                    HWND hwnd = (HWND)(intptr_t)vdev_get(app->vdev, VDEV_KEY_HWND, NULL);
                    if (hwnd) {
                        ReleaseCapture();
                        PostMessage(hwnd, WM_NCLBUTTONDOWN, (WPARAM)HTCAPTION, 0);
                    }
#endif
                    app->swallow_up = 0;
                }
                break;
            }
            app->pressed_btn = BTN_NONE;
            app->pending_left = 1;
            app->ldown_x = mx;
            app->ldown_y = my;
            app->swallow_up = 0;
            app->drag_mode = 0;
        }
        break;
    case IDEV_CALLBACK_MOUSE_LBTNUP:
        if (!idev) break;
        if (app->remote_mode) {
            app->remote_btns &= ~1;
            remote_send_mouse(app, 0, 0, app->remote_btns, 0);
            break;
        }
        app->mouse_x = idev->curr_mouse_x;
        app->mouse_y = idev->curr_mouse_y;
        app->last_active_ms = ui_now_ms();
        if (app->pressed_btn != BTN_NONE) {
            int id = app->pressed_btn;
            app->pressed_btn = BTN_NONE;
            app->swallow_up = 0;
            if (ui_btn_hit_id(app, app->mouse_x, app->mouse_y) == id)
                ui_btn_activate(app, id);
            break;
        }
        if (app->swallow_up) { app->swallow_up = 0; break; }
        if (app->drag_mode == 1) {
            int pos = progress_pos_ms_at(app, app->drag_x);
            app->drag_mode = 0;
            if (pos >= 0) {
                player_set(app->player, PLAYER_KEY_MEDIA_POSITION, (void*)(intptr_t)pos);
                app->play_completed = 0;
            }
            app->dirty_bottom = 1;
        } else if (app->drag_mode == 2) {
            app->drag_mode = 0;
        } else if (app->drag_mode == 3) {
            int x = clamp_int(idev->curr_mouse_x, 0, app->win_w - 1);
            int y = clamp_int(idev->curr_mouse_y, 0, app->win_h - 1);
            finish_selection(app, x, y);
        } else if (app->pending_left) {
            app->pending_left = 0;
            // 与 v1.9 一致：单击画面切换播放/暂停
            player_toggle_pause(app);
        }
        break;
    case IDEV_CALLBACK_MOUSE_RBTNDOWN:
        if (!idev) break;
        if (app->remote_mode) {
            app->remote_btns |= 2; // 协议位图：bit1 右键
            remote_send_mouse(app, 0, 0, app->remote_btns, 0);
            break;
        }
        app->last_active_ms = ui_now_ms();
        if (app->zoom_armed || app->drag_mode == 3) {
            cancel_selection(app);
            app->right_cancel = 1;
        }
        break;
    case IDEV_CALLBACK_MOUSE_RBTNUP:
        if (!idev) break;
        if (app->remote_mode) {
            app->remote_btns &= ~2;
            remote_send_mouse(app, 0, 0, app->remote_btns, 0);
            break;
        }
        if (app->right_cancel) { app->right_cancel = 0; break; }
        if (!(app->zoom_armed || app->drag_mode == 3)) reset_zoom(app);
        break;
    case IDEV_CALLBACK_MOUSE_MBTNDOWN:
        if (!idev) break;
        if (!app->remote_mode) break;
        app->remote_btns |= 4; // 协议位图：bit2 中键
        remote_send_mouse(app, 0, 0, app->remote_btns, 0);
        break;
    case IDEV_CALLBACK_MOUSE_MBTNUP:
        if (!idev) break;
        if (!app->remote_mode) break;
        app->remote_btns &= ~4;
        remote_send_mouse(app, 0, 0, app->remote_btns, 0);
        break;
    case IDEV_CALLBACK_MOUSE_WHEEL:
        if (!idev || !app->remote_mode) break;
        {
            int delta = len;
            int wheel;
            if (!delta) break;
            wheel = delta / 120;
            if (wheel == 0) wheel = delta > 0 ? 1 : -1;
            remote_send_mouse(app, 0, 0, app->remote_btns, wheel);
        }
        break;
#endif
    }
    return 0;
}

static long my_player_cb(void *cbctx, int msg, void *buf, int len)
{
    MYAPP *app = cbctx;
    switch (msg) {
    case PLAYER_OPEN_SUCCESS: {
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
            update_surface_layout(app);
            app->play_completed = 0;
            app->live = (int)player_get(app->player, PLAYER_KEY_LIVE, NULL);
            if (app->remote_mode &&
                !remote_stream_kind((const char*)(intptr_t)player_get(app->player, PLAYER_KEY_URL, NULL)))
                remote_leave(app);
            app->dirty_top = 1;
            app->dirty_bottom = 1;
            app->last_active_ms = ui_now_ms();
#ifdef WIN32
            recent_add((const char*)(intptr_t)player_get(app->player, PLAYER_KEY_URL, NULL));
#endif
#endif
            player_set(app->player, PLAYER_KEY_STATE, (void*)1);
        }
        break;
    case PLAYER_VIDEO_RESIZED:
#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
        update_surface_layout(app);
        app->play_completed = 0;
        app->dirty_top = 1;
#endif
        break;
    case PLAYER_PLAY_COMPLETED:
        printf("play completed !\n");
        fflush(stdout);
        app->play_completed = 1;
        app->dirty_top = 1;
        app->dirty_bottom = 1;
        app->last_active_ms = ui_now_ms();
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
            pthread_mutex_lock(&app->ui_lock);
            BMP     *bmp  = vdev_lock(app->vdev, 0);
            SURFACE *surf = buf;
            surf->w       = bmp ? bmp->width  : 0;
            surf->h       = bmp ? bmp->height : 0;
            surf->data    = bmp ? bmp->pdata  : NULL;
            surf->stride  = bmp ? bmp->stride : 0;
            // 回调格式协商：按 vdev 实际创建的 surface 像素格式告知 ffrender（YUYV/UYVY/ARGB）
            long pixfmt   = vdev_get(app->vdev, VDEV_KEY_SURFACE_PIXFMT "0", NULL);
            if      (pixfmt == VDEV_PIXFMT_YUYV) surf->format = SURFACE_FMT_YUYV422;
            else if (pixfmt == VDEV_PIXFMT_UYVY) surf->format = SURFACE_FMT_UYVY422;
            else                                 surf->format = SURFACE_FMT_RGB32;
            surf->cdepth  = bmp ? bmp->cdepth : 32;
            app->surf_w   = surf->w;
            app->surf_h   = surf->h;
        }
        break;
    case PLAYER_VDEV_UNLOCK:
        vdev_unlock(app->vdev, 0);
        if (app->suppress_render) app->render_pending = 1;
        else vdev_render(app->vdev);
        pthread_mutex_unlock(&app->ui_lock);
        break;
    case PLAYER_VDEV_GET_D3D_DEVMGR:
    case PLAYER_VDEV_POST_SURFACE: {
        long ret;
        if (msg == PLAYER_VDEV_POST_SURFACE) {
            pthread_mutex_lock(&app->ui_lock);
            ret = player_vdev_handle_dxva2_hwaccel(app->vdev, msg, buf, len);
            pthread_mutex_unlock(&app->ui_lock);
        } else {
            ret = player_vdev_handle_dxva2_hwaccel(app->vdev, msg, buf, len);
        }
        if (ret && msg == PLAYER_VDEV_POST_SURFACE) {
            static int zc_logged = 0;
            if (!zc_logged) {
                EXTERNAL_SURFACE *ext = buf;
                zc_logged = 1;
                printf("dxva2 zero-copy: external surface %dx%d (crop %dx%d) rendered by vdev\n",
                    ext->width, ext->height, ext->src_w, ext->src_h);
                fflush(stdout);
            }
        }
        return ret;
    }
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
    snprintf(str, sizeof(str), "title:fanplayer,surfaces:4,resize,notitle,dpiaware,show");
    myapp.vdev = vdev_init(str, my_idev_cb, &myapp);
    vdev_set(myapp.vdev, "s_surface_params1", "pixfmt:argb,parent:-1,sw:0,sh:0");
    vdev_set(myapp.vdev, "s_surface_params2", "pixfmt:argb,parent:-1,sw:0,sh:0");
    vdev_set(myapp.vdev, "s_surface_params3", "pixfmt:argb,parent:-1,sw:0,sh:0");
    myapp.idev = (void*)(intptr_t)vdev_get(myapp.vdev, VDEV_KEY_IDEV, NULL);
    snprintf(myapp.url, sizeof(myapp.url), "%s", url);
    update_base_name(&myapp, url);
    myapp.bars_shown = 0;
    myapp.sel_shown  = 0;
    myapp.datarate_show = 1;
    myapp.vol_saved_db = 0;
    myapp.last_active_ms = ui_now_ms();
    refresh_window_metrics(&myapp);
    update_surface_layout(&myapp);
#endif

    pthread_mutex_init(&myapp.ui_lock, NULL);
    if (initparams && strstr(initparams, "i_use_avio")) myapp.fp = fopen(url, "rb");
    myapp.player = player_init(initparams, my_player_cb, &myapp);
    player_set(myapp.player, PLAYER_KEY_URL  , url     );
    player_set(myapp.player, PLAYER_KEY_STATE, (void*)1);

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    int last_datarate_ms = ui_now_ms() - 2000;
    int last_progress_ms = 0;
    int last_state = -1;
    int last_remote = 0;
    long last_hw = -1;
    while ((int)vdev_get(myapp.vdev, VDEV_KEY_STATE, NULL) != VDEV_CALLBACK_VDEV_CLOSED) {
        int now = ui_now_ms();
        refresh_window_metrics(&myapp);

        {
            int live = (int)player_get(myapp.player, PLAYER_KEY_LIVE, NULL);
            if (live != myapp.live) {
                myapp.live = live;
                myapp.dirty_top = 1;
                myapp.dirty_bottom = 1;
                if (!live && myapp.remote_mode) remote_leave(&myapp);
            }
        }
        if (myapp.remote_mode) remote_poll(&myapp);

        int st = (int)player_get(myapp.player, PLAYER_KEY_STATE, NULL);
        int in_sel = myapp.zoom_armed || myapp.drag_mode == 3;
        int active_drag = myapp.drag_mode == 1 || myapp.drag_mode == 2;
        int show_always = (st != 1) || myapp.play_completed || myapp.remote_mode;
        int want_bars = !in_sel && (show_always || active_drag || (now - myapp.last_active_ms) < UI_AUTOHIDE_MS);
        // 远程控制模式：顶栏只保留模式提示条，底栏隐藏（整个窗口的鼠标都转发远端）
        int want_top    = want_bars;
        int want_bottom = want_bars && !myapp.remote_mode;
        int want_sel = in_sel;
        int need_render = 0;

        // Window-thread callbacks (WM_SIZE/WM_PAINT) only set dirty flags; all surface
        // updates and presenting happen here so the window never shows a half-updated
        // (empty video / missing overlay) frame while resizing.
        myapp.suppress_render = 1;

        if (myapp.need_redraw && myapp.player) {
            myapp.need_redraw = 0;
            // surface 0 may be recreated empty after resize/device-lost; repaint last frame
            player_set(myapp.player, PLAYER_KEY_REDRAW, NULL);
            need_render = 1;
        }

        pthread_mutex_lock(&myapp.ui_lock);

        if (myapp.remote_mode != last_remote) {
            last_remote = myapp.remote_mode;
            // 远程模式顶栏高度压缩为提示条，退出恢复完整顶栏：重建 top surface 布局
            if (myapp.bars_shown == 1) { apply_top_surface(&myapp, 1); need_render = 1; }
            myapp.dirty_top = 1;
            myapp.dirty_bottom = 1;
        }
        if (myapp.layout_dirty) {
            if (myapp.bars_shown == 1) { apply_top_surface(&myapp, 1); need_render = 1; }
            if (myapp.bottom_shown == 1) { apply_bottom_surface(&myapp, 1); need_render = 1; }
            if (myapp.sel_shown == 1) { apply_sel_surface(&myapp, 1); need_render = 1; }
            myapp.layout_dirty = 0;
        }
        if (want_sel != myapp.sel_shown) {
            apply_sel_surface(&myapp, want_sel);
            need_render = 1;
        }
        if (want_top) {
            if (myapp.bars_shown != 1) { apply_top_surface(&myapp, 1); need_render = 1; }
        } else {
            if (myapp.bars_shown != 0) { apply_top_surface(&myapp, 0); need_render = 1; }
        }
        if (want_bottom) {
            if (myapp.bottom_shown != 1) { apply_bottom_surface(&myapp, 1); need_render = 1; }
        } else {
            if (myapp.bottom_shown != 0) { apply_bottom_surface(&myapp, 0); need_render = 1; }
        }

        if (st != last_state) {
            last_state = st;
            myapp.dirty_top = 1;
            myapp.dirty_bottom = 1;
        }
        {
            // 硬解状态在首帧解码时才会确定（SW -> HW:DXVA2），变化时刷新顶栏信息
            long hw = player_get(myapp.player, PLAYER_KEY_HWDEC, NULL);
            if (hw != last_hw) { last_hw = hw; myapp.dirty_top = 1; }
        }
        if (myapp.bottom_shown == 1 && st == 1 && !myapp.play_completed && now - last_progress_ms >= 100) {
            last_progress_ms = now;
            myapp.dirty_bottom = 1;
        }
        if (now - last_datarate_ms >= 2000) {
            last_datarate_ms = now;
            if (player_get(myapp.player, PLAYER_KEY_STATE, NULL) != 0) {
                int r[3] = {0, 0, 0};
                player_get(myapp.player, PLAYER_KEY_DATARATE, r);
                myapp.datarate_audio = r[0];
                myapp.datarate_video = r[1];
                myapp.datarate_total = r[2];
                if (myapp.datarate_show) {
                    printf("datarate: audio=%d video=%d total=%d B/s (%.1f KB/s)\n", r[0], r[1], r[2], r[2] / 1024.0);
                    fflush(stdout);
                }
                if (myapp.bars_shown == 1 && !myapp.remote_mode) myapp.dirty_top = 1;
            }
        }

        // hover state and keep bars visible while mouse rests on them
        {
            IDEV *idev = myapp.idev;
            int mx = idev ? idev->curr_mouse_x : 0;
            int my = idev ? idev->curr_mouse_y : 0;
            if (!myapp.remote_mode && myapp.bars_shown == 1 && myapp.mouse_valid) {
                int hv = BTN_NONE;
                if (my >= myapp.win_h - myapp.L.bottom_h) {
                    int idx = ui_hit_bottom(&myapp, mx, my);
                    if (idx >= 0) hv = myapp.L.hits[idx].id;
                    myapp.last_active_ms = now;
                } else if (my < myapp.L.top_h) {
                    if (ui_hit_top_close(&myapp, mx, my)) hv = BTN_CLOSE;
                    else if (ui_hit_top_minimize(&myapp, mx, my)) hv = BTN_MINIMIZE;
                    else if (ui_hit_top_maximize(&myapp, mx, my)) hv = BTN_MAXIMIZE;
                    myapp.last_active_ms = now;
                }
                if (hv != myapp.hover_id) {
                    myapp.hover_id = hv;
                    myapp.dirty_bottom = 1;
                    myapp.dirty_top = 1;
                }
            } else if (myapp.hover_id != BTN_NONE) {
                myapp.hover_id = BTN_NONE;
            }
        }

        if (myapp.bars_shown == 1 && myapp.dirty_top) {
            myapp.dirty_top = 0;
            draw_top(&myapp);
            need_render = 1;
        }
        if (myapp.bottom_shown == 1 && myapp.dirty_bottom) {
            myapp.dirty_bottom = 0;
            draw_bottom(&myapp);
            need_render = 1;
        }
        if (myapp.sel_shown == 1 && myapp.dirty_sel) {
            myapp.dirty_sel = 0;
            draw_selection(&myapp);
            need_render = 1;
        }
        if (need_render || myapp.render_pending) {
            myapp.render_pending = 0;
            vdev_render(myapp.vdev);
        }
        myapp.suppress_render = 0;
        pthread_mutex_unlock(&myapp.ui_lock);
        usleep(2 * 1000);
    }
    if (myapp.remote_mode) remote_leave(&myapp);
#endif

    player_exit(myapp.player);
    if (myapp.fp) fclose(myapp.fp);

#if defined(WITH_LIBAVDEV) || defined(WITH_LIBHW)
    vdev_exit(myapp.vdev);
    adev_exit(myapp.adev);
#endif
    return 0;
}
