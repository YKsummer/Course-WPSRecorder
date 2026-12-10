# WPSRecorder CLI 使用手册（`wpsrecorder_cli.exe`）

`wpsrecorder_cli.exe` 是 WPSRecorder 的纯 C++17 / Win32 命令行录屏端，与 GUI 主控台共用核心引擎静态库 `RecorderCore`，**零 Qt 依赖**、**6 个 FFmpeg DLL 延迟按需加载**，并严格执行动态完整性安全检验与 `SecureFileGuard` 输出路径门禁。

---

## 1. 运行形态总览

`wpsrecorder_cli.exe` 支持两类运行模型（源码入口见 [main.cpp](../src/cli/main.cpp)）：

1. **前台定时录制模式（`--record`）**：直接启动录制并在达到 `--duration <sec>` 后自动停止封装（含 `+faststart`），向 `stdout` 输出单行 JSON 摘要后退出。
2. **后台守护进程 + 命名管道控制模式（`--daemon` / `--start` / `--status` / `--stop`）**：
   - 守护进程创建带当前会话与完整性 SDDL 标签的命名管道（`FILE_FLAG_FIRST_PIPE_INSTANCE` + 128-bit 随机 `auth_token` + 客户端同映像目录核验）；
   - `--start` 自动按需拉起守护进程（若尚未运行）并启动录制；`--status` 查询实时状态、已写帧数、平均帧率、工作集内存与 CPU%；`--stop` 停止录制（加 `--shutdown` 同时关闭守护进程）。
   - **重要安全限制**：守护进程策略强制为 `EnforceMediumOrHigh`（拒绝 Low Integrity 进程启动守护进程），且请部署于未继承 `Low Mandatory Level` 的常规本地目录使用。

---

## 2. 命令行参数完整对照表

> 下表严格对照 [main.cpp](../src/cli/main.cpp) 与 [DaemonServer.cpp](../src/cli/DaemonServer.cpp) 源码实现列出：

### 2.1 模式与生命周期参数

| 参数 | 适用模式 | 说明 |
| :--- | :--- | :--- |
| `--version` | 信息查询 | 打印版本字符串 `WPSRecorder CLI 1.0.0` 并返回退出码 `0` |
| `--help` / `-h` | 信息查询 | 向 `stderr` 打印用法说明并返回退出码 `0` |
| `--record` | 前台定时录制 | 必须搭配 `--duration <sec>` 与 `--output <path>` |
| `--duration <sec>` | 前台定时录制 | 录制时长（秒，支持浮点小数，需 `> 0`） |
| `--daemon` | 后台守护进程 | 在前台阻塞监听 IPC 命名管道，可配合 `--exit-on-stop` 在停录后自动退出 |
| `--exit-on-stop` | 守护进程选项 | 与 `--daemon` 联用，收到 `stop` 命令后关闭守护进程 |
| `--start` | IPC 控制 | 连接或自动拉起守护进程，必须指定 `--output <path>`，透传全部采集与编码参数 |
| `--status` | IPC 控制 | 查询当前录制状态与资源占用；若守护进程未运行，直接返回 `"state":"idle"` JSON（退出码 `0`） |
| `--stop` | IPC 控制 | 停止当前录制并将成片正常封装落盘（带 `+faststart`） |
| `--shutdown` | IPC 控制 | 与 `--stop` 联用，停录后通知守护进程退出 |

### 2.2 采集、音频、画面与封装参数

适用于 `--record` 与 `--start`（完整由 `DaemonServer` / `RecorderEngine` 接收执行）：

| 参数 | 取值 / 格式 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- |
| `--output <path>` | 本地磁盘文件路径 | 必填 | 经 `SecureFileGuard` 校验：拒绝 UNC、设备路径（`\\\\.\\...`）、重解析点（Symlink/Junction）及系统受保护目录 |
| `--format <fmt>` | `mp4` \| `mov` \| `avi` \| `flv` \| `wav` | `mp4` | 容器封装格式；`.mp4`/`.mov` 停止时自动写入 `+faststart`（`moov` 前置） |
| `--fps <N>` | 整数（如 `24`/`30`/`60`） | `30` | 目标输出帧率 |
| `--res <WxH>` | 如 `1920x1080`、`1280x720` | 跟随源分辨率 | 宽高需在 `[64..8192] x [64..4320]` 之间（与 `--width`/`--height` 等价） |
| `--width <W>` `--height <H>` | 整数像素 | 跟随源分辨率 | 手动指定输出宽高；若放在 `--res` 之后可覆盖前者 |
| `--bitrate <kbps>` | 整数 `[100..200000]` | `0`（编码器默认） | 视频目标码率，单位 **kbps**（内部换算为 `kbps * 1000` bps 透传给软/硬编） |
| `--source <mode>` | `auto` \| `gdi` \| `null` | `auto` | `auto`：自动（Win10 2004+ 窗口走 WGC、桌面走 DXGI，Win7 自动回退 GDI）；`gdi`：强制 GDI/PrintWindow；`null`：仅录音频（`audioOnly`） |
| `--region <x,y,w,h>` | 物理像素矩形（如 `0,0,1280,720`） | 全屏 | 支持负坐标（多屏桌面），`w`/`h` 必须为正；若同时传 `--window` 则以窗口为准 |
| `--window <target>` | 窗口标题关键字 或 HWND（十进制 / `0x...`） | 无 | 定向录制单个窗口，底层走与 GUI 一致的防黑屏路由（WGC / DXGI Follow / PrintWindow） |
| `--audio <mode>` | `none` \| `system` \| `mic` \| `both` \| `mix` \| `silent` \| `tone` | `silent` | `system`：WASAPI 系统内录；`mic`：麦克风；`both`/`mix`：系统 + 麦克风混音；`none`：无音轨；`silent`：静音占位轨；`tone`：440Hz 测试音轨 |

---

## 3. 输出 JSON 与退出码规范

### 3.1 常见 stdout JSON 示例

**`--record` 结束输出**：

```json
{"protocol_version":1,"ok":true,"state":"idle","duration_sec":10.02,"frames_written":298,"avg_fps":29.74,"output":"D:\\Recordings\\demo.mp4","video_source":"dxgi_desktop"}
```

其中 `video_source` 可能取值为：`wgc_window`、`dxgi_desktop`、`dxgi_window_follow`、`gdi_fallback`、`null`。

**`--start` / `--status` / `--stop` 输出**：

```json
{"protocol_version":1,"ok":true,"command":"start"}
{"protocol_version":1,"state":"recording","duration_sec":5.05,"frames_written":148,"avg_fps":29.31,"mem_mb":143,"cpu_pct":1.2}
{"protocol_version":1,"ok":true,"command":"stop"}
```

守护进程未运行或已空闲时 `--status` 返回：

```json
{"protocol_version":1,"state":"idle","duration_sec":0.0,"frames_written":0,"avg_fps":0.0,"mem_mb":0,"cpu_pct":0.0}
```

### 3.2 进程退出码

| 退出码 | 含义 |
| :---: | :--- |
| `0` | 命令成功执行（录制/控制成功、或 `--version`/`--help`/`--status` 成功） |
| `1` | 运行时或安全门禁错误（输出路径非法、低完整性被守护进程拒绝、窗口句柄未找到、设备启动/停止失败） |
| `2` | 命令行参数解析错误或缺少必填参数（`--output`、`--duration`、非法 `--audio`/`--res`/`--bitrate` 值等） |

---

## 4. 常用命令示例

### 示例 1：前台录制 10 秒 1080p 桌面 + 混合音频

```powershell
.\wpsrecorder_cli.exe --record --duration 10 --res 1920x1080 --fps 30 --bitrate 5000 --audio mix --output "D:\Recordings\desktop_10s.mp4"
```

### 示例 2：后台守护进程分步控制（自动化评测常用流程）

```powershell
.\wpsrecorder_cli.exe --start --output "D:\Recordings\session.mp4" --res 1280x720 --fps 30 --audio system
Start-Sleep -Seconds 5
.\wpsrecorder_cli.exe --status
.\wpsrecorder_cli.exe --stop --shutdown
```

### 示例 3：按区域截录或定向录制指定窗口

```powershell
# 截取左上角 1280x720 区域 + GDI 通道 + 仅系统声
.\wpsrecorder_cli.exe --record --duration 15 --region 0,0,1280,720 --source gdi --audio system --output "D:\Recordings\region.mp4"

# 按窗口标题关键字录制
.\wpsrecorder_cli.exe --record --duration 15 --window "Notepad" --audio none --output "D:\Recordings\window.mp4"
```

### 示例 4：纯音频 WAV 录制

```powershell
.\wpsrecorder_cli.exe --record --duration 30 --format wav --source null --audio system --output "D:\Recordings\audio_only.wav"
```

---

## 5. 环境与排障注意事项

1. **环境变量锁定**：`wpsrecorder_cli.exe` 在 `wmain` 首行执行 `SystemProbe::lockProcessDllSearchPaths()` 并清除外部注入的 `QT_PLUGIN_PATH`、`FONTCONFIG_FILE`、`FONTCONFIG_PATH`，仅从安装目录及系统目录加载依赖库。
2. **Low Mandatory Level（低完整性）目录提示**：若将程序置于带有 NTFS `Low Mandatory Level` 标签的受限目录运行，`--daemon` 与 SAPI 5 语音功能会按系统安全策略受阻；请将绿色交付目录拷贝至常规本地目录（例如 `D:\Tools\WPSRecorder` 或桌面目录）使用。
3. **日志与崩溃转储路径**：CLI 诊断日志与 Minidump 默认受限写往 `%LOCALAPPDATA%\WPSRecorder\crash`（便携数据目录优先使用 `<exe>\data`）。
4. **音频模式说明**：若目标宿主机未连接物理麦克风，`--audio mic` / `--audio both` 可能因采集设备缺失失败，可改用 `--audio system`（系统环回）、`--audio silent` 或 `--audio tone` 进行链路验证。
