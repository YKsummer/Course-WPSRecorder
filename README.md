# WPSRecorder

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
![Platform](https://img.shields.io/badge/Platform-Windows%207%20SP1%20~%2011%20x64-0078D6)
![Standard](https://img.shields.io/badge/C%2B%2B-17-orange)
![Qt](https://img.shields.io/badge/Qt-5.15%20LTS%20MSVC%20x64-41CD52)

**WPSRecorder** 是一款面向 Windows 桌面生态（兼容 Windows 7 SP1 x64 ~ Windows 11 x64）的高性能屏幕录制、实时画中画标注、非线性时间轴剪辑与离线 AI 旁白混音工作台。

项目采用核心与界面彻底解耦的双前端架构：底层静态库 `RecorderCore`（纯 C++17 / Win32，**零 Qt 依赖**）与图形端 `wpsrecorder.exe`（Qt 5.15 LTS + 纯 D3D11 预览）、命令行及守护进程端 `wpsrecorder_cli.exe` 共用同一套采集、合成、音视频处理与安全防呆底座。

---

## 核心特性（M1 ~ M3）

### 1. 跨代屏幕与窗口采集
- **多代自适应采集路由**：Win10 2004+ 优先走 WGC（支持遮挡窗口真捕获）与 DXGI Desktop Duplication / 窗口跟随；Windows 7 SP1 x64 自动无黑屏回退 GDI / PrintWindow + DWM。
- **灵活画幅与规格**：虚拟桌面多屏物理像素框选、定窗采集、纯音频录制（`wav`），支持 `360p ~ 4K`、最高 `60 fps` 与自定义视频码率；兼容 HDR FP16 64KB LUT 色调映射与显卡 TDR 自动分段无损续录。

### 2. 低噪音频子系统与双轨封包
- **WASAPI 环回 + 麦克风**：内置静音保活与 `50 ms` 唤醒垫层，基于双时钟 QPC 锁相环与 JitterBuffer 对齐音画时钟。
- **混音 / 独立双音轨**：支持单轨混音（`mix`）以及真双 AAC 独立音轨（系统声 / 麦克风严格零串音）封包与纯音频 `.wav` 导出，支持 `+faststart`（`moov` 前置）。

### 3. 实时合成图层、标注与隐身悬浮球
- **文字 / 图片水印与历史库**：基于无锁 `SrwImmutableSnapshot` 交付与 1:1 整数混合，支持 `{TIME}`/`{DATE}` 动态占位符、历史资产持久化与预览画布交互拖拽。
- **摄像头画中画（PiP）**：动态探测物理设备与内置模拟源，支持矩形 / 圆角 / 正圆遮罩、水平镜像以及纯白 / 纯黑 / 自定义 / 无边框配色。
- **真实光标与屏幕实时标注**：彩色与单色 XOR（如 I-beam）指针零泄漏合成与点击高亮波纹；全屏实时标注画板（画笔、荧光笔、矩形、箭头、橡皮擦）与全局热键仲裁。
- **隐身悬浮球与轻量化主控台**：不透明三段式主控台（待机自动停表瘦身）搭配 4 按钮侧拉胶囊悬浮球（Win10 2004+ `WDA_EXCLUDEFROMCAPTURE` / Win7 录屏托盘退避）、PNG/JPG/BMP 一键截屏与倒计时录制。

### 4. 自研播放器、时间轴剪辑台与离线配音
- **三线程解耦播放器**：解复用 / 视频软解 / 音频解码与 WinMM `waveOut` 声卡主时钟异步联动，`< 1 ms` 异步 Seek 音画同步（首帧差 `3~21 ms`），支持 `atempo` `0.5x~2.0x` 变速不变调、全屏 `2.5s` 自动隐藏控制条及右上角 `×` 关闭即暂停。
- **WYSIWYG 时间轴工作台**：支持胶片缩略图轨、首尾裁剪（单段头尾斜纹灰影 / 多段总时长视图）、游标精确拆段（严格 `[startMs, endMs)` 半开零重合）、去中段、多段重排与极速关键帧无损裁剪。
- **SRT 字幕与硬字幕烧录**：内置 SRT 解析与可视化编辑，支持软字幕实时叠加预览及抗锯齿圆角字幕条一键硬烧录（音频无损 Stream Copy）。
- **离线 AI 旁白 / 混音**：通过纯 COM Windows SAPI 5 按需加载合成中英文旁白 WAV，再经 FFmpeg `amix` 与原视频混音导出（支持低完整性路径兼容防呆与精准提示）。

### 5. 零 Qt 命令行与安全守护进程
- 支持 `--record` 前台定时录制与 `--daemon` / `--start` / `--status` / `--stop` 命名管道双运行模型，具备 128-bit 随机 `auth_token`、客户端同目录核验、动态完整性校验及 `SecureFileGuard` 输出门禁。
- 完整参数说明与退出码规范见 [docs/CLI_Manual.md](docs/CLI_Manual.md)。

---

## 实测指标与质量门禁

所有核心质量红线与长稳压测均在 MSVC Release x64（`_WIN32_WINNT=0x0601`）下实测验证：

| 验证维度 | 实测结果 |
| :--- | :--- |
| **Release 编译与单元测试** | MSBuild Release **0 警告**；CTest 单元测试 **`173 / 173` 通过**（含 6 项系统权限/WGC 沙箱预期跳过） |
| **Win7 ABI 与安全门禁** | `GATE-01 ~ GATE-06` 全绿；`dumpbin /imports` 验证 **Zero Win8+ 静态导入**，运行时 DLL 与 Qt 插件路径锁死 |
| **6 个 FFmpeg DLL 按需延迟加载** | `avcodec-60`、`avformat-60`、`avfilter-9`、`avutil-58`、`swscale-7`、`swresample-4` 均位于 `/DELAYLOAD`；`sapi.dll` 仅在配音时由 COM 动态加载 |
| **60s GUI 闲置基线** | Peak WorkingSet **`35.91 MB`**（Avg `6.63 MB`）、Avg CPU **`0 %`**、11 类禁用模块（FFmpeg / OpenGL-ANGLE / `Qt5Multimedia` / `sapi.dll`）**`0` 命中** |
| **10 分钟 1080p 连续录屏压测** | `599.972 s`（封装 `599.787 s`）/ `3822` 帧 / Peak WS `195.95 MB` / Avg CPU `11.2%` / 后半程 PrivateMB 净漂移 **`+0.21 MB`**（零泄漏）/ `moov` 前置 + 首包 IDR + A/V 漂移 **`0.02 ms`** |

---

## 架构红线与目录结构

```text
WPSRecorder/
├── src/
│   ├── core/               # [静态库 RecorderCore] 纯 C++17 / Win32，严禁引入 Qt 头文件
│   │   ├── common/         # RtlGetVersion、动态 API 加载、QPC 时钟、SRWLOCK 快照、SecureFileGuard
│   │   ├── source/         # DXGI / WGC / GDI-DWM / 分屏 / 空源
│   │   ├── layers/         # 文字水印 / 图片水印 / 摄像头画中画 / 光标点击高亮
│   │   ├── compositor/     # 场景合成、TDR 自动分段续录、HDR 64KB LUT
│   │   ├── storage/        # 水印历史原子持久化
│   │   ├── audio/          # WASAPI 采集、入口重采样、AudioMixer、JitterBuffer
│   │   ├── codec/          # 硬件编码探测(NVENC/QSV/AMF) / libx264 软编 / AAC / +faststart
│   │   ├── player/         # FFmpegPlayerEngine 三线程播放器 + SrtSubtitleParser
│   │   ├── editor/         # MediaEditorEngine（Trim / Split / Merge / Timeline / BurnSub / amix）
│   │   └── ai/             # TtsNarrationEngine（纯 COM SAPI 5 离线语音合成）
│   ├── gui/                # [wpsrecorder.exe] Qt5 Core/Gui/Widgets/Svg（零 QtMultimedia / 零启动 OpenGL）
│   └── cli/                # [wpsrecorder_cli.exe] 纯 C++17 命令行与 IPC 守护进程（零 Qt）
├── docs/
│   ├── CLI_Manual.md       # 命令行与守护进程使用手册
│   └── third_party_manifest.sha256  # FFmpeg 6.1.3 Win7 ABI 共享库 SHA-256 校验清单
├── scripts/                # GATE-01~06 门禁脚本与 verify_media_output.py
├── tests/                  # GoogleTest / CTest 单元测试套件
├── CMakeLists.txt
├── LICENSE                 # GNU General Public License v3.0
└── README.md
```

---

## 从源码构建

### 环境依赖
1. **Windows 10 / 11 x64**（构建产物兼容运行于 Windows 7 SP1 x64 + KB2670838）
2. **Visual Studio 2022（MSVC v143）** + **CMake 3.16+**
3. **Qt 5.15 LTS MSVC 2019 x64**（包含 `Core`、`Gui`、`Widgets`、`Svg`）
4. **第三方运行依赖（需自行置于 `src/third_party/`，不随源码仓库分发）**：
   - **FFmpeg 6.1.3 Win7 ABI x64 开发与运行时包**（置于 `src/third_party/ffmpeg/{include,lib,bin}`，二进制哈希校验见 [docs/third_party_manifest.sha256](docs/third_party_manifest.sha256)）
   - **GoogleTest**（置于 `src/third_party/googletest`，用于编译 `tests/`）
5. **Python 3.x**（供 `scripts/verify_media_output.py` 核验媒体结构）

### 编译与门禁验证

```powershell
# 1. CMake 配置与 Release 编译
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH="C:/Qt/Qt5.15.2/5.15.2/msvc2019_64"
cmake --build build --config Release --parallel

# 2. 运行全套 CTest 单元测试
ctest --test-dir build -C Release --output-on-failure

# 3. 质量门禁一键验收（GATE-01 ~ GATE-06）
powershell -ExecutionPolicy Bypass -File scripts/gate_win7_imports.ps1
powershell -ExecutionPolicy Bypass -File scripts/gate_crt_check.ps1
powershell -ExecutionPolicy Bypass -File scripts/gate_runtime_lock.ps1
powershell -ExecutionPolicy Bypass -File scripts/gate_static_check.ps1
```

---

## 快速使用提示

- **部署目录完整性建议**：请将可执行文件解压/部署在**未携带 NTFS `Low Mandatory Level` 标签的常规本地目录**（例如桌面或 `C:\Tools\WPSRecorder`），即可完整使用资源管理器高亮定位（`SHOpenFolderAndSelectItems`）、SAPI 5 离线 AI 配音试听导出与 CLI 守护进程 IPC。
- **GUI 模式**：运行 `wpsrecorder.exe`，选择屏幕区域 / 指定窗口 / 声音来源或开启「实时预览」调整水印与摄像头画中画，点击录制按钮或热键开始录制；录制完成后点击「视频列表」打开后期工作台进行剪辑、字幕烧录与旁白混音。
- **CLI 模式**：运行 `wpsrecorder_cli.exe --help` 或查阅 [docs/CLI_Manual.md](docs/CLI_Manual.md)。

---

## 开源许可与第三方声明（GPL-3.0）

- 本项目源码基于 **GNU General Public License v3.0（GPL-3.0）** 开源发布，完整协议文本见 [LICENSE](LICENSE)。
- **第三方组件声明**：
  - **FFmpeg 6.1.3**（启用 `--enable-gpl --enable-libx264` 定制构建的 Win7 ABI 共享库）：以 GPLv3 协议链接使用，校验信息见 [docs/third_party_manifest.sha256](docs/third_party_manifest.sha256)。
  - **Qt 5.15 LTS**：遵循 LGPLv3 / GPLv3 协议以动态链接方式部署运行时 DLL 与插件。
  - **GoogleTest**：遵循 BSD-3-Clause 协议用于单元测试套件（不打包进最终发行二进制）。
