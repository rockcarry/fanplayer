# fanplayer v2 改进计划

> 状态：规划中（尚未实施）
> 范围：仅 winipc（Windows，mingw 交叉编译）与 lnxipc（Linux x86_64）；不考虑 Android。
> 基准：v2.0.0（`/home/chenk/winipc/fanplayer`，分支 `v2.x.x`）对照 v1.9.5（`/home/chenk/fanplayer`）。

## 1. 背景与现状

v2 与 v1 的架构差异决定了移植方式：

- v1：播放器库内部集成 adev/vdev/veffect/dxva2hwa/ffobjdet/datarate，直接操作 Win32 HWND/HDC/D3D9。
- v2：fanplayer 只负责 demux/decode + swr/sws，通过回调输出：
  - `PLAYER_VDEV_LOCK/UNLOCK`：应用提供 RGB32 `SURFACE`（像素缓冲）供 sws 渲染；
  - `PLAYER_ADEV_WRITE`：应用把 PCM 送去播放；
  - 音频/视频/输入设备由 `apical/libhw` 提供（win32：D3D9 + waveOut + idev；Linux：x11/headless/fbdev + adev-lnxipc + idev）。
- ffmpeg 版本：7.1.4；winipc/lnxipc 各有一份 `ffmpeg/configs/fanplayer_defconfig`（内容相同），当前 `--disable-avdevice`、`--disable-avfilter`。

v1 有而 v2 缺失的功能清单（本次调研结论）：

| 功能 | v1 实现 | v2 现状 |
|---|---|---|
| dxva2 D3D 零拷贝渲染 | `vdev-d3d.c` 直接 StretchRect DXVA2 表面 | 有 hwdec 框架，但 `av_hwframe_transfer_data` 下载到内存再 sws |
| 变速不变调 | `ffrender.c` soundtouch 分支 | 仅 swr 改采样率（变调） |
| dshow / gdigrab / vfwcap | `ffplayer.c` urldevice 解析 + avdevice | 无（ffmpeg 关了 avdevice） |
| waveform / spectrum 视觉效果 | `src/veffect.c`（Win32 GDI） | 无 |
| 右键框选放大 | 源裁剪矩形 + overlay + testplayer 交互 | 无 |
| 软件音量 | `ffrender.c` swvol_scaler | 无 |
| 反交错 / 旋转 filter | avfilter（yadif / rotate / filter_string） | 无（ffmpeg 关了 avfilter） |
| D3D 显示旋转 | `PARAM_VDEV_D3D_ROTATE` | 无（libhw surface rotate 未暴露） |
| overlay / 文字叠加 | RECTOVERLAY + overlay HDC + textout | 无（libhw 有多 surface alpha） |
| 单步前进/后退 | STEPSEEK 标志 + seek | 头文件有注释但未实现 |
| 分辨率变化通知 | `MSG_VIDEO_RESIZED` | 无 |
| 清晰度评估 | `definition_evaluation` | 无 |
| 码率统计 | `datarate.c` | 无 |
| 初始化参数 | thread_count / swscale_type / waveout_device_id / avsync auto | 无 |
| 检测框 / 物体检测 | ffobjdet + bbox overlay | 无（明确不做） |
| avkcp / livedesk 远程控制 | avkcpdemuxer、ffrdp ctrl 发送 | 无（v2 新 ffrdpsrc/avudpsrc 仅拉流） |

已确认 v2 不缺失：快照（jpg/png）、录像、普通 seek、变速（变调）、拉伸/letterbox、硬解（下载后软渲染）、音视频同步、自动重连、流选择（初始化参数）、RTSP/RTMP/HTTP/本地/avudp/ffrdp/ffp2p。

## 2. 分轮计划

### 第一轮（当前范围）

#### 1.1 dshow / gdigrab（不做 vfwcap）

- ffmpeg：
  - `configs/fanplayer_defconfig` 去掉 `--disable-avdevice`，加 `--disable-indevs`；
  - 平台差异放 `ffmpeg/build.sh`（defconfig 不能区分平台）：mingw 分支加 `--enable-indev=dshow,gdigrab`；Linux 分支不加（无 dshow/gdigrab）。
- fanplayer：
  - `configure.ac` / `Makefile.am` 增加 libavdevice 依赖（静态链接下注意 Windows 私有库 `-lstrmiids -lole32 -loleaut32 -luuid -lpsapi -lshlwapi`、`-lgdi32`，可用 `pkg-config --libs --static libavdevice` 或 Makefile 显式补）；
  - `fanplayer.c` 调 `avdevice_register_all()`；
  - 打开 URL 前识别 `dshow://` / `gdigrab://`，剥掉前缀并 `av_find_input_format("dshow"/"gdigrab")` 作为 `fmt` 传给 `avformat_open_input`；
  - 尺寸/帧率继续走已有 `video_size`/`framerate` 字典（由 `i_video_vwidth/vheight/frame_rate` 设置）。

#### 1.2 右键框选区域放大（zoom）

- `ffrender.c`：
  - 增加源裁剪矩形（参考 v1 `render_setup_srcrect`），按像素格式偏移 `data/linesize`：yuv420p/yuvj420p、nv12/nv21、yuv422p/yuv444p、argb/rgba/bgr 等；
  - 布局以“裁剪后的有效尺寸”做 letterbox/stretch 计算；
  - 新增 key（拟名 `s_src_rect`）：set 传 `"x,y,w,h"` 字符串，空/NULL/`"0,0,0,0"` 恢复全图；get 通过 `val` 写出 4 个 int；
  - 快照仍取整帧（与 v1 一致）。
- `testplayer.c`：
  - 用 idev 的右键事件（`IDEV_CALLBACK_MOUSE_RBTNDOWN/MOVE/RBTNUP`）完成选区；坐标从 surface 像素映射到当前源视频坐标；松开后宽高 >= 16 生效；
  - 选区框画在 surface 1（ARGB，libhw 最后一个 surface 走 alpha 混合；需确认 lnxipc x11 后端多 surface/alpha 是否支持，不支持则调整）；
  - 增加恢复按键（拟用 `0` 或右键单击重置）。
- 注意事项：裁剪矩形对 YUV420 需偶数对齐并限制在视频范围内；后续零拷贝渲染时 StretchRect 的 rectsrc 需使用同一裁剪矩形。

#### 1.3 单步前进/后退 + 视频尺寸变化通知

- 单步：
  - 新增明确 key（拟名 `i_step`，1 前进 / -1 后退），避免复用 `PLAYER_KEY_MEDIA_POSITION` 的 1/-1（会与 ms seek 冲突）；
  - 前进：暂停态下让视频线程放行一帧并保持暂停（参考 v1 `RENDER_STEPFORWARD` 思路，适配 v2 视频线程的 `PS_R_PAUSE` 循环）；
  - 后退：seek 到上一帧 pts 附近（保持 `PS_R_PAUSE`、`seek_diff` 收紧），seek 完成后显示该帧。
- 分辨率变化：
  - 视频解码线程比较解码帧/`vcodec_context` 宽高与当前记录值，变化时更新 `video_vwidth/vheight/owidth/oheight` 并回调新消息 `PLAYER_VIDEO_RESIZED`；
  - `testplayer` 收到后重新 `vdev_set(VDEV_KEY_SURFACE_PARAMS, ...)` 或提示用户。

#### 1.4 码率统计

- 移植 v1 `datarate.c/.h`（支持总/音频/视频字节率）。
- demux 线程按流喂包；open/seek/reconnect 时 reset；新增 get key（拟名 `i_datarate`，bytes/s）。
- 清晰度评估不做。

#### 1.5 反交错（filter：yadif）

- ffmpeg：去掉 `--disable-avfilter`；建议 `--disable-filters --enable-filter=yadif`（`buffersrc/buffersink` 无条件编译）；`configure.ac` 链接 libavfilter。
- fanplayer：
  - 初始化参数加 `i_video_deinterlace`（0/1）；
  - 移植 v1 `vfilter_graph`（buffer → yadif → buffersink）到 FFmpeg 7.x API，处理 pts、seek/reconnect 时清空、关闭释放；
  - yadif 不支持 NV12/DXVA2 格式：软件解码 yuv420p 直接进图；hwdec 下载得到的 NV12 先用 sws 转 yuv420p 再进滤镜（后续零拷贝路径另行处理）。
- 基于 filter 的旋转不做。

#### 1.6 变速不变调（libsonic）

- 库：libsonic（Apache-2.0，ANSI C 单文件 `sonic.c/.h`，无依赖，整数运算；适合低 CPU/语声；注意其音质优化目标为语音，音乐不如 WSOLA/相位声码器，作此取舍）。
- 集成：
  - 源码放入 fanplayer 内（如 `third_party/sonic/` 或 `src/sonic.c/.h`），随附上游 `LICENSE`（Apache-2.0）；
  - `Makefile.am` 加入 `sonic.c`。
- 使用：
  - `ffrender.c` 音频路径增加 sonic 分支：swr 输出交错 S16 后喂 `sonicWriteShortToStream`，用 `sonicReadShortFromStream` 取回，保持 pitch 不变只改 speed（`sonicSetSpeed`）；
  - 新增 key（拟名 `i_speed_type`，0=swr 变调 / 1=sonic 不变调；默认保持现有行为以兼容）；
  - 变速时 PTS/avsync 计算、seek/切速/关闭时清空 sonic 状态；范围沿用 [10, 300]%。
- 备选（未采用）：SoundTouch（LGPL-2.1，v1 已验证）、Signalsmith Stretch（MIT，音质最好但需 C++）。选 libsonic 的理由：单文件、Apache-2.0 许可友好、零外部依赖、无 C++ 运行时。

#### 1.7 软件音量（新增）

- 需求：需要独立控制本播放器音量，不能改 Windows 系统音量/设备混音器。
- 结论：`waveOutSetVolume` 控制的是 waveOut 设备（系统混音器 Wave 级别）音量，同设备所有实例共享，且部分驱动不支持，不满足“只控本播放器”，因此采用软件增益。
- 实现：
  - 放在 `fanplayer/ffrender.c` 音频输出路径（参考 v1 `swvol_scaler`，Q14 定点增益 + 饱和限幅，范围 -30dB ~ +12dB，S16 交错），跨平台（winipc/lnxipc）一致；
  - 新增音量 key（拟名 `i_volume`，set/get，单位 dB 或 0~100 映射，实施时定并写入 `fanplayer.h` 文档）；
  - 不放在 `libhw/adev-win32.c`：adev 被 ipcam 双向语音等共用，且 Linux 端 `adev-lnxipc.c` 需另做一份；如应用层需要也可在 `PLAYER_ADEV_WRITE` 回调里自行处理。
- 排期：作为后续补充项（第一轮实施时顺带完成或紧随其后，工作量小）。

#### 1.8 本轮不做 / 推迟

- 清晰度评估：不做。
- 目标检测/检测框（ffobjdet/yolo）：明确不做。
- 视觉效果（waveform/spectrum）：推迟到第三轮与 UI 一起做。
- filter 旋转：不做。
- vfwcap：接口过老，不做。
- 第一轮基本不动 `apical/libhw`（testplayer 使用现有多 surface + idev 能力即可）。

### 第二轮：DXVA2 D3D 零拷贝渲染

目标：硬解解码表面不经内存下载，由渲染端直接呈现。

- 现状：v2 有 ffmpeg hwdec 框架（`s_hwdec_name` → `AV_HWDEVICE_TYPE_DXVA2/D3D11VA/...`），但一律 `av_hwframe_transfer_data` 到内存后 sws。
- FFmpeg 7.1 注意点：
  - `av_hwdevice_ctx_create(AV_HWDEVICE_TYPE_DXVA2, device, ...)` 的 `device` 现在只按适配器序号 `atoi()` 解析，v1 传 `IDirect3DDevice9*` 的写法失效，v1 `dxva2hwa.c` 不能直接搬；
  - **不需要修改 ffmpeg 源码**：用公开 API 自建共享设备上下文：
    1. `av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_DXVA2)`；
    2. 取 `AVHWDeviceContext->hwctx`（`AVDXVA2DeviceContext`），填入在 libhw 的 D3D9 设备上创建的 `IDirect3DDeviceManager9`（`DXVA2CreateDirect3DDeviceManager9` + `ResetDevice(d3dDev, token)`）；
    3. `av_hwdevice_ctx_init()`（DXVA2 无 `device_init`，为空操作）；
    4. 赋给 `vcodec_context->hw_device_ctx`。
  - `devmgr`/D3D9 设备由自己持有和释放（ffmpeg 不会释放填入的 devmgr）。
- 解码输出：`AVFrame->data[3]` 为 `IDirect3DSurface9`（NV12/P010），与渲染端同设备。
- 改动面：
  - `apical/libhw/vdev-win32.c`：暴露 D3D9 设备（新 get key/回调）；增加“投递外部 D3D 表面”渲染路径（StretchRect 到 render target/纹理，叠加现有 overlay 流程，支持裁剪 rect 以配合 zoom，处理 `D3DERR_DEVICELOST`）；
  - fanplayer：新增回调协议（从应用取 D3D 设备指针、把硬解表面交回应用渲染）；hwdec 分支跳过下载；失败回退现有软件路径；deinterlace 与 HW 路径的兼容策略；
  - `testplayer.c`：桥接 libhw 新接口。
- 备选路线：D3D11VA（`AVD3D11VADeviceContext.device` 支持用户预设：alloc + 填 device + init），但需要渲染端改 D3D11 或 D3D9Ex 共享纹理，改动更大；先用 DXVA2/D3D9。
- Windows only。

### 第三轮：UI 改进

- 视觉效果 waveform / spectrum：移植 v1 `veffect.c` 的 FFT 与绘制，改为绘制到 `PLAYER_VDEV_LOCK` 的 RGB surface（跨平台），新增效果类型/区域 key；无视频流时自动进入音频可视化。
- testplayer / 应用层：热键、进度条、右键框选交互体验、overlay 文本、恢复/适配窗口等。
- 与 livedesk UI 一起设计。
- 其他可选：overlay 文字接口、D3D 显示旋转（libhw 已具备部分能力）。
- 目标检测/检测框：明确不做。

### 远程控制（livedesk，ffrdp / avudp）

v1 参考：`ffrdpdemuxer` 的 ctrl 通道，测试程序 `ctrl+L` 进入 livedesk，通过 `PARAM_FFRDP_SENDDATA` 发鼠标（dx/dy/btns/wheel）与键盘（key/scancode/flags）事件。

v2 现状（已实现）：

- 传输/API：`ffrdpsrc_send_ctrl()`、`avudpsrc_send_ctrl()`（avudp 走 `STREAM_META`）统一由 `player_set(PLAYER_KEY_REMOTE_CTRL, &PLAYER_REMOTE_CTRL)` 分发。载荷：`[2, int8 dx, int8 dy, u8 btns, int8 wheel]` 鼠标（btns: bit0 左 / bit1 右 / bit2 中，wheel 以 ±120 为 1 格）、`[3, u8 vk, u8 scancode, u8 flags1, u8 flags2]` 键盘（flags1: bit0 扩展键 / bit7 抬起）。服务端 ipcam-app 由 `srvinput.c` 注入本地输入（`i_input` 开关）。
- 交互（testplayer）：仅 `ffrdp://`/`ffrdponffp2p://`/`avudp://`/`avudponffp2p://` 流可用。本地 `Ctrl+L` 进入：隐藏本地光标（`VDEV_KEY_CURSOR_HIDE`）并钉在窗口客户区中心，主循环每 20ms 取相对位移（2/3 灵敏度，单次夹 ±127）发送鼠标移动；键盘（含抬起）、左右中键、滚轮全部转发远端。进入期间 overlay 只显示顶部一条小写“remote control”模式提示条（不区分 ffrdp/avudp，紧凑绘制），底栏、状态点、信息文本、窗口按钮全部隐藏；整个窗口的鼠标/滚轮都转发远端。
- 退出机制：远程模式内使用本地专有组合键 `Ctrl+Alt+Q` 退出（Q 不转发；已转发给远端的 Ctrl/Alt 先释放），退出后恢复本地光标与完整 UI。`Ctrl+L` 在远程模式内原样转发给远端，不再作为退出键（避免与远端浏览器地址栏 / 远程 Linux 锁屏冲突）。窗口失去焦点时自动释放修饰键与鼠标键、停止光标轮询，重获焦点后恢复；播放结束、切换到非远程流、关闭窗口也会自动退出。进入时的 `Ctrl`/`L` 按下不转发给远端，对应抬起也不同步。当前没有服务端→客户端“请求退出/踢出”协议，退出完全由本地热键或焦点/播放生命周期触发。

规划（后续可增强）：

1. 协议/传输：
   - ffrdp/avudp 控制通路已具备基础收发；后续可补心跳/状态、重连后的按键状态恢复。
2. fanplayer 公共 API：控制发送接口已通过 `PLAYER_KEY_REMOTE_CTRL` 落地；服务端输入注入已落地，PTZ 等动作可按同样通路扩展。
3. UI：当前模式提示条可扩展为可配置热键/灵敏度；如需服务端感知“客户端已退出”，要新增控制命令（如 ctrl TLV 的 RELEASE/LEAVE）并在服务端释放已注入的按键状态。
4. 安全：鉴权（dtoken）、输入合法性、防误触/权限控制。

## 3. 第三方代码与许可（libsonic）

- fanplayer 本身为 LGPL-3.0（v1 仓库 LICENSE）；ffmpeg 构建已带 `--enable-gpl --enable-version3 --enable-nonfree`。
- libsonic 为 Apache-2.0，与 LGPLv3 兼容（Apache-2.0 与 GPLv3/LGPLv3 可组合；不可与 GPLv2-only 组合，需确认后续没有 GPLv2-only 依赖）。把 `sonic.c/.h` 直接放入 fanplayer 源码树是合规的，前提：
  1. 保留源文件中的版权与许可证声明（不要删除/改写 Bill Cox / Apache 2.0 声明；若修改过文件，加修改说明）；
  2. 在仓库内附带 Apache-2.0 许可证全文（上游 `LICENSE` 文件，如 `third_party/sonic/LICENSE`），并在文档/发行说明中注明使用了 Sonic（Copyright 2010, 2011 Bill Cox，Apache-2.0）；
  3. 发布二进制/固件/SDK 包时随附许可证文本与 NOTICE（若有）；
  4. 不将 “Sonic” 商标/作者名用于暗示背书；
  5. 如采用社区维护 fork（带溢出/量化修复）同样需核对其许可为 Apache-2.0，并保留其版权与修改记录。
- 集成时保留 source header，不改写原许可文本即可满足 Apache-2.0 主要义务。

## 4. 工程与构建注意

- winipc 与 lnxipc 下的 `fanplayer` 实际是同一个 git 仓库（同一 submodule gitdir，winipc 工作区在 `v2.x.x` 分支；lnxipc 是另一工作区/detached HEAD，仅用于验证）；ffmpeg 配置也是同一份 `configs/fanplayer_defconfig`。
- 改动只在 winipc 工作区进行（`/home/chenk/winipc/fanplayer` 与 `/home/chenk/winipc/ffmpeg`）；winipc 做完后，公共功能改进到 lnxipc 工作区（同步/检出对应提交）做本机 Linux 验证。
- ffmpeg 配置改动后需 `./build.sh distclean` 重新 `configure`。
- 涉及 Windows 专有路径（avdevice dshow/gdigrab、DXVA2 零拷贝）在 Linux 端只需保证编译不回归。
- 提交遵循仓库节奏：只提交已确认的内容，推送/合并由作者决定。

## 5. 已知问题：全屏播放卡顿（渲染同步阻塞解码线程）

> 状态：已修复（2026-12-30）；见 5.4 修复记录。

### 5.1 现象与结论

- 现象：视频窗口铺满屏幕（全屏/最大化）播放时画面卡顿不流畅，小窗口正常。
- 结论：**确认为架构改动后 vdev 渲染阻塞视频解码线程导致**。v1 的 vdev 有帧队列（3 个 surface 的 ring buffer）+ 独立渲染线程，解码线程只负责 `sws_scale` 写入并投递，画面呈现与 `Present` 在渲染线程异步完成；v2 改为在视频解码线程内同步完成“取 surface → sws_scale → 解锁 → `vdev_render`（上传纹理 + Draw + Present）”，没有任何队列或双缓冲。全屏时每帧像素量放大到屏幕分辨率，单帧渲染耗时直接叠加在解码线程的关键路径上，超过帧间隔即卡顿。

### 5.2 代码依据

v2 链路（全同步、无队列）：

1. `fanplayer.c` `video_decode_thread_proc` → `video_render_frame(player, out, npkt)` → `ffrender.c` `render_video()`（同步调用，未投递队列）。
2. `ffrender.c:306` 回调 `PLAYER_VDEV_LOCK` → `testplayer.c:395` `vdev_lock(app->vdev, 0)`：`vdev-win32.c:496` 对全局 `vdev->lock` 加锁并 `LockRect` 到 system-memory surface；随后解码线程在持锁状态下执行 `sws_scale` 输出到该 ARGB32 surface（`ffrender.c:350`）。
3. `ffrender.c:352` 回调 `PLAYER_VDEV_UNLOCK` → `testplayer.c:408` `vdev_unlock` 后**在解码线程里直接调用 `vdev_render`**（`vdev-win32.c:545`）：再次加锁，对**全部** surface 执行 `copy_surface_to_texture`（`IDirect3DDevice9_UpdateSurface` 上传整幅 surface 到 default-pool texture），再 `Clear` + `DrawPrimitive` + 同步 `IDirect3DDevice9_Present`（`vdev-win32.c:589`）。
4. `render_video` 返回后解码线程才继续下一帧；`tick_cur` 在渲染之后才采样做 avsync 节拍，渲染耗时本身还会扰动节拍。

全屏为什么明显放大代价：

- `testplayer.c` `update_surface_layout()` 用 `sw/sh = vw*20/max, vh*20/max`（>1 且 <=20，走 `vdev_reinit_surfaces` 的等比例适配分支）把 surface 0 的像素尺寸适配到父 surface 即窗口尺寸；全屏时 surface 0 ≈ 屏幕分辨率（如 1920×1080 ARGB32 = 8 MB），而小窗口只有约 1 MB 级。
- 每帧成本 = CPU `sws_scale`（YUV→整屏 RGB32）+ LockRect/UnlockRect 写 8 MB + `UpdateSurface` 8 MB 上传 + `Present`（D3D9 窗口模式经 DWM 合成器通常会被节流到一次刷新，最长约 16ms）。
- testplayer 没有显式 `fullscreen` 初始化参数，靠 `resize` 窗口最大化/拖满屏幕触发 `WM_SIZE`（`vdev-win32.c:351` 更新 `window_width/height` 并置 `FLAG_REINITSURF` 重建 surface）。

加重因素：

- **UI 线程每 100ms 也调用 `vdev_render`**（`testplayer.c:453-464` 主循环：`vdev_lock(1)` 画进度条 → `vdev_unlock(1)` → `vdev_render`）。`vdev_render` 无条件对所有 surface（包括全屏 surface 0）做 `UpdateSurface` 并 `Present`，与视频线程抢同一把 `vdev->lock`；视频线程准备渲染时可能被 UI 线程的同步 `Present` 堵住，同时把已显示的同一帧重复上传、重复呈现。
- `vdev` 只有一把全局 mutex，不区分 surface：视频线程 `vdev_lock(0)` 全程持锁做 `sws_scale`，UI 线程画进度条、`WM_SIZE` 重建 surface 都要等这把锁；`vdev_render` 的 `Present` 也在锁内。
- 对比 v1：`src/vdev-d3d.c` 有 `DEF_VDEV_BUF_NUM 3` 的 ring buffer（`vdev_d3d_lock/unlock` 只 `LockRect` 填充缓冲并投递 pts，队列满才阻塞）和独立 `video_render_thread_proc`（`StretchRect` + `Present` + `vdev_avsync_and_complete`）；且 v1 用 GPU `StretchRect` 做缩放（目的格式 YUY2/UYVY 2 字节/像素，v2 是 CPU sws 到 RGB32 4 字节/像素），全屏放大成本落在 GPU 而非解码线程。

### 5.3 建议修复方向（本次仅记录，未实施）

1. **恢复“渲染队列 + 独立渲染线程”**：`ffrender` 或应用层引入带时间戳的帧队列（2~3 个缓冲 surface 轮转），视频解码线程只做 sws 写入并入队，不阻塞在纹理上传/Present；`vdev_render`、avsync 节拍（参考 v1 `vdev_avsync_and_complete`）、`Present` 放到独立渲染线程。队列满时再阻塞（或按 LIVE_SYNC 丢帧），把解码/渲染解耦。
2. **降低全屏单帧渲染成本**：vdev 支持 YUYV/NV12 等 2B/px surface 并用 GPU 缩放/StretchRect 呈现（配合第二轮 DXVA2 零拷贝更佳），避免每帧 CPU 全屏 RGB32 转换 + 整幅上传。
3. **消除 UI 线程的无条件全帧重绘**：`testplayer` 主循环仅在进度条需要更新时标记脏 surface；`vdev_render` 支持脏标记/只上传变化的 surface，或进度条/overlay 并入渲染线程同一帧呈现，避免每 100ms 重复上传整幅视频帧并与视频线程争锁、重复 Present。
4. **降低锁粒度**：`vdev_lock` 的 surface 写锁与 `vdev_render` 呈现锁分离（或每 surface 独立锁），`sws_scale` 期间不要长期持有全局锁，`Present` 不在持锁状态执行。
5. 修复后用 Windows 真机复测：小窗 vs 全屏下的解码线程单帧耗时（`vdev_lock`+`sws_scale`+`vdev_unlock`+`vdev_render` 分段计时、`Present` 耗时、解码线程帧间隔与丢帧数）。

### 5.4 修复记录（2026-12-30）

- 最终方案：**把渲染队列 + 独立渲染线程放在 ffrender 内部**（vdev 保持同步渲染，不再有 renderasync），音视频同步 sleep 在渲染线程里、在显示时刻之前完成，然后同步绘制并呈现：
  - `fanplayer/ffrender.c`：`RENDER` 增加帧队列（默认 3 槽 `AVFrame` 引用，与 v1.9 的 3 缓冲一致；槽数由 `render_init(..., queue_num)` 动态分配，缺省 3、范围夹在 [1, 8]，`fanplayer.c` 由 init params `i_render_queue` 传入，嵌入式可用 `i_render_queue:1/2` 省内存）与渲染线程 `render_thread_proc`。`render_video()` 在解码线程只对帧 `av_frame_ref` 入队（队列满才阻塞）后立即返回；渲染线程出队后 `render_process_frame()`：在 `render->lock` 内调用 `render_video_clock()` 计算本帧显示时刻与 `wait_ms`，**锁外**按 10ms 分片 `av_usleep`（分片间检查 `qstop`/`qgen` 以响应 seek/关闭），等待结束再持 `render->lock` 绘制：硬解走 `render_draw_hw_locked`（`PLAYER_VDEV_POST_SURFACE` 提交外部表面，失败或抓拍时 `av_hwframe_transfer_data` 下载回退软绘），软解走 `render_keep_last_frame` + `render_video_draw_sw`（内部回调 `PLAYER_VDEV_LOCK`/`PLAYER_VDEV_UNLOCK`，UNLOCK 回调里同步 `vdev_render` 完成上传+合成+Present）。`i_reset` 在 `render->lock` + `qlock` 下 `qgen++`、清空队列并重置 `vpts/frame_count/tick_start/tick_adjust`（及 `apts`、sonic）；`render_exit` 先停线程 join 再释放；线程创建失败时同步兜底。
  - `apical/libhw/vdev-win32.c`：移除上一版 renderasync 尝试（渲染线程、`render_locked`/`present` 拆分等），`vdev_render` 恢复为在 `vdev->lock` 内完成重新协商、脏 surface 上传、后缓冲合成与 Present 的同步函数；`dirty` 标记仍保留，未变化的 surface 不重复上传。
- 软解颜色转换方案 B（探测 YUYV/UYVY + 回调格式协商）：
  - `apical/libhw/vdev-win32.c`：`SURFACE` 增加 `pixfmt_cur`（实际格式）/`pixfmt_built`/`rotate_built`，`VDEV` 增加 `pixfmt_probe[8]` 缓存。`vdev_reinit_surfaces` 重建条件加入请求格式与旋转变化；请求 `yuyv`/`uyvy` 时：旋转非 0 直接回退 ARGB；否则 `vdev_probe_yuv_pixfmt()` 探测（systemmem surface → `UpdateSurface` 到 default 纹理 → `StretchRect` 到 A8R8G8B8 RT 整条链路；不以下游驱动的 `IDirect3D9_CheckDeviceFormat` 为门控，实测本机驱动对其返回 `D3DERR_NOTAVAILABLE` 但链路实际可用），失败再试另一种打包格式，仍失败或创建失败回退 ARGB；`vdev_lock` 按 `pixfmt_cur` 给出 `cdepth`（16/32）；`vdev_set` 解析 `pixfmt:` 只改请求值，不改写 `pixfmt_cur`（避免 surface 已按回退格式创建后被上层误报成 YUYV）。
  - `apical/libhw/vdev-win32.c` / `vdev-lnxipc.c` / `vdev.h`：`vdev_get` 新增 `VDEV_KEY_SURFACE_PIXFMT "i_surface_pixfmt"` + 索引后缀查询实际格式（`VDEV_PIXFMT_*`）。
  - `apical/libhw/vdev-win32.c`：D3D9 固定管线直接采样 YUY2 纹理不会做 YUV→RGB（实测颜色错乱），`vdev_render` 改为：检测 `has_yuv` 后先 `Clear` 后缓冲，在 `BeginScene/EndScene` 外对每个 YUYV/UYVY surface 用 `StretchRect(纹理表面 → 后缓冲, D3DTEXF_POINT)` 做 GPU 硬件转换按 `dx/dy/dw/dh` 绘制；场景内跳过打包 YUV surface，ARGB overlay（UI/进度条/zoom 框）仍按纹理混合绘制。
  - `fanplayer/fanplayer.h`：`SURFACE_FMT_YUYV422 = 1`、`SURFACE_FMT_UYVY422 = 15`。
  - `fanplayer/ffrender.c`：`render_video_draw_sw` 对 YUYV/UYVY 目标在 `dstx` 为奇数时左移对齐 4:2:2 宏像素；新增 `render_clear_surface` 对打包 YUV 清成 limited-range 黑色（`0x80108010`/`0x10801080`），避免 letterbox 暗绿。
  - `fanplayer/testplayer.c`：WIN32 surface 0 请求 `pixfmt:yuyv`；`PLAYER_VDEV_LOCK` 回调里 `vdev_get(..., "i_surface_pixfmt0", NULL)` 查询实际格式并设置 `surf->format`（YUYV422/UYVY422/RGB32）告知 ffrender；`vdev_init` 参数去掉 `renderasync`。
- 内存优化（2026-12-30）：
  - 播放中不常驻 `last_frame`：`ffrender.c` `RENDER` 增加 `paused` 标志（`render_set` 新增内部 key `"i_paused"`）；仅在暂停/播放完成（`fanplayer.c` `player_update_status` 检测 `PS_R_PAUSE|PS_COMPLETED` 并通知，状态变化时才调用）时 `render_process_frame`/硬解下载回退才 `render_keep_last_frame`，恢复播放时 `av_frame_unref(last_frame)` 释放全分辨率源帧。暂停时的 zoom/stretch/旋转/resize 重绘仍用 `last_frame`（暂停时渲染线程会把队列中剩余帧渲染完并保留最后一帧，与屏幕显示帧一致）；播放中重绘则靠后续新帧按新参数重绘。
  - `fanplayer/fanplayer.h` 文档新增 init param `i_render_queue`（视频帧队列深度，[1, 8]，缺省 3）。
- 验证（Windows 真机，屏幕 2240×1400，最大化 2240×1328，NVIDIA MX450 + Intel Iris Xe）：
  - 软解 720p20（YUYV 实际生效，`pixfmt_cur=1`）画面颜色正确；硬解 DXVA2 零拷贝画面正确；暂停 Ctrl+X 旋转 90（软解回退 ARGB）画面/颜色正确，转回 0 度恢复 YUYV；
  - 暂停框选 zoom/恢复、进度条 seek（软/硬解）、暂停/恢复、带音频 `fp_test_av.mp4` 播放/seek/暂停恢复均正常，画面内嵌时间码与进度一致（seek 到 00:10 后显示 00:00:09.967）；
  - 最大化 2240×1328 渲染帧率（渲染线程实际呈现帧数）：720p20 软解 19.8~20.6fps、硬解 19~20.8fps；720p60 软解约 50~61fps、硬解约 45~60fps（硬解经 NV12→ARGB render target→后缓冲两次 StretchRect，带宽大于 YUYV 单次转换，普通窗口约 49~60fps）；
  - 关闭耗时：`test_verify4` 12 次（播放中/暂停/播完）全部 ~108~153ms 退出，退出码 0；静默/调试日志无 StretchRect 失败或错误输出；
  - `fanplayer.exe` 仍仅依赖 13 个 Windows 系统 DLL（openssl 静态链接）。
  - 内存优化回归（2026-12-30）：软解暂停 zoom 画面正确（`test_sw_pause_zoom`）、软解暂停旋转 90/恢复 0 度颜色正确（`test_sw_rot`）、软解 seek/暂停/恢复关闭 178ms、硬解暂停 zoom/旋转正常、`test_verify4` 12 次关闭全部 109~308ms 退出码 0；`i_render_queue:1` 与 `i_render_queue:16`（夹到 8）软解播放画面正确、正常退出。
