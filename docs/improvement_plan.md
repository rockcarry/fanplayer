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

v2 现状：`ffrdpsrc` 的 TLV 已定义 `type=3 ctrl`（目前仅 `FFRDPAV_CTRL_KEYREQ=1` 客户端→服务端请求 IDR）；`avudpsrc` 仅收流；无对外控制发送接口，无 livedesk 交互模式。

规划：

1. 协议/传输：
   - ffrdp：在 ctrl TLV 上扩展输入事件命令（鼠标移动/按键/滚轮、键盘按下/抬起、心跳/状态等），保持单 TLV 帧；`ffrdpsrc` 增加发送 ctrl 帧接口（如 `ffrdpsrc_send_ctrl()`）；注意连接状态与重连后的恢复。
   - avudp：需设计控制通路（UDP 无连接/不可靠，需考虑反向通道、序号/去重/重传或改为可靠承载）；确定后同步协议定义。
2. fanplayer 公共 API：
   - 新增控制发送接口（key 或独立函数，如 `PLAYER_KEY_SEND_CTRL` / `player_send_ctrl(ctx, cmd, data, len)`），由应用（testplayer）在 livedesk 模式下调用；
   - 服务端（ipcam-app：ffrdpsrv/avudp 等）需要配套实现控制命令到设备输入/PTZ 等动作的落地，属跨仓库配套工作。
3. UI（第三轮）：livedesk 模式（隐藏本地光标、采集鼠标相对移动/按键/滚轮与键盘事件、退出按键、状态提示）。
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
