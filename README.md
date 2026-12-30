# fanplayer

fanplayer 是一个跨平台（Windows / Linux）的轻量级播放器与播放库，基于 FFmpeg 做解复用 / 解码 / 重采样 / 缩放，
界面与音视频输入输出通过回调交给应用层（`libhw`）实现，核心库 `libfanplayer` 可独立嵌入到其他程序中。

- 仓库内置的 `fanplayer.exe`（`testplayer.c`）是功能完整的演示播放器。
- 版本：`v2.0.0`（`FANPLAYER_VERSION`）

## 功能说明

### 播放能力

- 本地文件、HTTP(S)、RTSP、RTMP 播放；硬解（Windows DXVA2，零拷贝渲染，失败自动回退软解）
- 直播流（rtsp / rtmp / ffrdp / avudp）：禁止暂停，默认使用直播同步模式（`i_avts_sync_mode:2`）
- 私有流协议：`avudp://`（组播 / 广播 / 单播 UDP 收流，支持 p2p `avudponffp2p://`）、
  `ffrdp://`（可靠有序流，支持 p2p `ffrdponffp2p://`）
- Windows 采集设备：`dshow://`（摄像头 / 麦克风）、`gdigrab://`（抓屏）
- 变速播放 10% ~ 300%：`swr` 重采样变调 / `libsonic` 变速不变调两种模式
- 反交错（yadif）、旋转、拉伸 / 保持宽高比（letterbox）、软件音量（-30dB ~ +12dB，不改变系统音量）
- 区域放大（Zoom）、逐帧单步（前进 / 后退）、暂停重绘
- 快照（jpg / png）、录制（mp4）、码率统计、音视频同步模式选择、自动重连
- 远程控制（livedesk）：`ffrdp` / `avudp` 视频流可把本端的键鼠事件反向发给远端设备

### 演示播放器（testplayer）

- 自绘 UI：顶栏（状态 / 文件名 / 码率 / 最大化 / 最小化 / 关闭）、进度条、
  底栏（OPEN / 上一段 / 播放暂停 / 下一段 / 速度- / 重置 / 速度+ / 速度模式 / 音量图标与滑条 / ZOOM / RESTORE / 全屏）
- 控件随系统 DPI 缩放；按钮在鼠标**放开时**且落在同一按钮上才触发
- 顶栏空白处按下拖动窗口，双击标题栏 / 顶栏空白切换最大化
- Windows：自动保存最近打开的 5 个 URL / 文件；打开对话框内可直接选择最近记录，或输入 URL / 路径，
  也可点 `Browse...` 调用系统文件选择框
- 左侧画面单击播放 / 暂停；右键拖动框选区域放大、右键单击（不拖动）恢复全图；Esc 取消选区
- 远程控制模式：`Ctrl+L` 进入（仅 `ffrdp` / `avudp` 流可用），`Ctrl+Alt+Q` 退出；
  进入后顶栏显示 `remote control` 提示，画面隐藏底栏，所有键鼠（含滚轮）转发给远端

## 使用方法

### 启动

```
fanplayer [url] [--init_params=...]
```

- 不带参数启动后按 `O` / `Ctrl+O`（或点 OPEN）打开文件 / URL。
- `--init_params=` 可传入初始化参数串（格式同 `player_init`，见 `fanplayer.h`），例如：
  `fanplayer rtsp://192.168.1.10/live --init_params="i_rtsp_transport:2\ni_auto_reconnect:1\n"`

### 支持的 URL 形式

| 形式 | 说明 |
|---|---|
| `rtsp://`、`rtmp://` | 网络流 |
| `http(s)://`、本地路径 | 文件 / 网络文件 |
| `dshow://[auto\|序号\|设备名]` | Windows 采集设备，省略或 `auto` 取第一个视频设备；也支持 `dshow://video=auto:audio=0`、`dshow://video=Integrated Camera` |
| `gdigrab://<参数>` | Windows 抓屏，如 `gdigrab://desktop`、`gdigrab://title=xxx` |
| `avudp://<ip>:<port>[,mcast_if:<IP>][,key:<s>]` | UDP 收流；不写 ip 表示只听该端口（广播）；224~239 按组播 join；编解码/帧率/声道来自发端 SDP |
| `avudponffp2p://[<对端uuid>@]<信令主机>[:端口][,...]` | ffp2p 上的 avudp；无 `@` 为发端，有 `@` 为收端；凭证用 `ffp2p_dtoken` 参数 |
| `ffrdponffp2p://<对端uuid>@<信令主机>[:端口][,...]` | ffp2p 上的 ffrdp 可靠流（收端），凭证同样用 `ffp2p_dtoken` |
| `ffrdp://<ip>:<端口>` | ffrdp 直连收流（对端为 ipcam-app 的 ffrdpd） |

### 快捷键

| 按键 | 功能 |
|---|---|
| `O` / `Ctrl+O` | 打开文件 / URL |
| 空格 | 播放 / 暂停（直播流禁暂停） |
| `S` / `Ctrl+M` | 切换拉伸 / 保持宽高比 |
| `-` / `+`、`Ctrl+↓` / `Ctrl+↑` | 速度 -10% / +10% |
| `Ctrl+T` | 切换变速模式（变调 / 不变调） |
| `Ctrl+X` | 旋转画面 |
| `,` / `.`、`Ctrl+B` / `Ctrl+F` | 单步后退 / 前进（保持暂停） |
| `R` / `Ctrl+C` | 开始 / 停止录像 |
| `P` / `Ctrl+S` | 快照（jpg / png） |
| `0` / `Ctrl+0` | 恢复全图（取消放大） |
| `Ctrl+W` | 窗口适应视频尺寸 |
| `Ctrl+I` | 开关码率显示 |
| `Ctrl+L` | 进入远程控制模式（需 ffrdp / avudp 流） |
| `Ctrl+Alt+Q` | 退出远程控制模式 |
| `Esc` | 取消框选 / 放大选区 |

### 鼠标操作

- 左键点击画面：播放 / 暂停
- 右键拖动：框选区域放大；右键单击（未拖动）：恢复全图
- 点击底栏 / 顶栏按钮：松开时若仍在该按钮上才执行
- 拖动底栏滑条：音量 / 进度；拖动顶栏空白处：移动窗口；双击顶栏空白：最大化 / 还原
- 远程控制模式下：鼠标相对移动、按键、滚轮均转发给远端；顶栏显示 `remote control`，底栏隐藏

### 最近打开记录（Windows）

- 最近打开成功的 5 条 URL / 文件记录保存在 fanplayer.exe 同目录的 `fanplayer_recent.txt`；
  目录不可写时退回 `%LOCALAPPDATA%\fanplayer\recent.txt`（或 `%APPDATA%\fanplayer\recent.txt`）
- 打开对话框显示最近 5 条记录：单击回填输入框、双击直接打开；也可在输入框粘贴任意 URL / 路径
- 窗口与控件按系统 DPI 缩放

## 编译

### 环境

1. Windows 10 / 11 下使用 WSL（Ubuntu）交叉编译；或 Linux 原生编译
2. 安装 autotools（autoconf / automake / libtool）与 pkg-config
3. Windows 交叉编译需安装 `i686-w64-mingw32-gcc` 工具链
4. 设置 `TOOLCHAIN_NAME`、`BUILD_HOST`、`CROSS_COMPILE`、`BUILD_PACKAGE_OUTDIR` 等环境变量（由 `envsetup.sh` 设置）
5. 准备依赖库（放在 `BUILD_PACKAGE_OUTDIR/$TOOLCHAIN_NAME` 下）：
   - FFmpeg：libavutil / libswresample / libswscale / libavcodec / libavformat / libavdevice(>=61) / libavfilter(>=10)
   - `libavdev`（我的 GitHub 上的库）
   - `libavudp`、`libffhttpd`、`libffrdp(>=2.0)`、`libhw(>=2.0)`（apical 公共库）

### 步骤

在项目根目录执行以下命令：

```sh
source envsetup.sh
./build_ffmpeg.sh
./build_libavdev.sh
./build_fanplayer.sh
```

`_install` 目录下得到构建产物（`fanplayer.exe` / `libfanplayer`）。

也可以直接使用 `build.sh`（由 `TOOLCHAIN_NAME` 和 `BUILD_PACKAGE_OUTDIR` 决定安装前缀）：

```sh
./build.sh          # 自动执行 autogen.sh + configure + make + make install
./build.sh clean
./build.sh distclean
```

典型编译命令：

```sh
cd fanplayer
./autogen.sh
./configure --prefix=~/winipc/_install --host=$BUILD_HOST --enable-static --disable-shared --with-libavdev
make -j8 && make install
```

注意：切换构建目标（Windows / Linux）前请先 `make clean`，避免不同目标格式的目标文件混链。

## 作为库使用

`libfanplayer` 提供 C 接口（`fanplayer.h`）：

- `player_init(params, callback, cbctx)` / `player_exit(ctx)`
- `player_set(ctx, key, val)` / `player_get(ctx, key, val)` / `player_dump(...)`
- 初始化参数（`params`，`key:value\n` 形式）：`i_use_avio`、`i_video_vwidth/vheight/frame_rate`、
  `i_video_stream_cur`、`i_audio_stream_cur`、`i_init_timeout`、`i_open_autoplay`、`i_auto_reconnect`、
  `i_rtsp_transport`、`i_video_deinterlace`、`i_speed_type`、`i_volume`、`i_render_queue`、
  `s_hwdec_name`、`s_url`、`ffp2p_dtoken`
- 运行时 key（`PLAYER_KEY_*`）：播放控制（`i_state`、`i_speed`、`i_stretch`、`s_recfile`、`s_snapshot`、
  `i_step`、`i_volume`、`i_speed_type`、`s_src_rect`、`p_remote_ctrl`）、状态查询（`i_datarate`、
  `s_video_codec`、`i_video_fps`、`s_hwdec`、`i_live`、`i_recording`）等
- 回调消息：`PLAYER_VDEV_LOCK/UNLOCK`、`PLAYER_ADEV_WRITE`、`PLAYER_AVIO_READ/SEEK`、
  `PLAYER_OPEN_SUCCESS/FAILED`、`PLAYER_PLAY_COMPLETED`、`PLAYER_STREAM_CONNECTED/DISCONNECT`、
  `PLAYER_VIDEO_RESIZED`、`PLAYER_VDEV_GET_D3D_DEVMGR`、`PLAYER_VDEV_POST_SURFACE`
- DXVA2 零拷贝：在回调中把 `PLAYER_VDEV_GET_D3D_DEVMGR`、`PLAYER_VDEV_POST_SURFACE` 直接转发给
  `player_vdev_handle_dxva2_hwaccel(...)` 即可

## 目录结构

```
fanplayer.h / fanplayer.c   库接口与核心播放逻辑
ffrender.c                  解码后渲染 / 音频输出（sws、swr、sonic、音量、反交错、DXVA2）
avudpsrc.c / ffrdpsrc.c     avudp / ffrdp 私有协议收流源
recorder.c / snapshot.c     录像 / 快照
datarate.c / pktqueue.c     码率统计 / 包队列
testplayer.c                演示播放器（UI、快捷键、远程控制、打开对话框）
third_party/sonic/          变速不变调音频库（Apache-2.0）
res/ fanplayer.rc           程序图标资源
tools/                      资源生成脚本
docs/                       设计文档（improvement_plan.md 等）
```

## 已知限制

- 直播流（rtsp / rtmp / ffrdp / avudp）不允许暂停
- Windows 采集（dshow / gdigrab）与 DXVA2 硬解仅 Windows 可用；Linux 上 `dshow://` / `gdigrab://` 不可用
- 远程控制仅支持 `ffrdp` / `avudp` 流
- 更多设计与后续计划见 `docs/improvement_plan.md`

---

rockcarry
2026-5-5（2026-12 更新）
