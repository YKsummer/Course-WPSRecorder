// wpsrecorder_cli.exe：前台同步录制 + 后台守护进程 + 动态完整性安全 IPC（零 Qt）

#include <windows.h>

#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

#include "DaemonServer.h"
#include "IpcClient.h"
#include "RecorderEngine.h"
#include "WindowTargetResolver.h"
#include "common/CoreJson.h"
#include "common/MinidumpHandler.h"
#include "common/SecureFileGuard.h"
#include "common/SystemProbe.h"

namespace {

constexpr const char* kCliVersion = "1.0.0";
constexpr int kDaemonReadyTimeoutMs = 3000;

struct CliOptions {
    bool showVersion = false;
    bool showHelp = false;
    bool daemon = false;
    bool start = false;
    bool status = false;
    bool stop = false;
    bool shutdown = false;
    bool record = false;
    bool exitOnStop = false;
    double durationSec = 0.0;
    std::wstring output;
    std::wstring window;  // 窗口录制目标：标题关键字或十进制/0x 十六进制 HWND
    bool hasRegion = false;
    int regionX = 0;
    int regionY = 0;
    int regionWidth = 0;
    int regionHeight = 0;
    std::string format = "mp4";
    int fps = 30;
    int width = 0;
    int height = 0;
    int videoBitrateBps = 0;  // --bitrate kbps * 1000；0 表示编码器自动码率
    std::string audio = "silent";
    std::string source = "auto";
};

std::string wideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

// 解析 --region x,y,w,h（允许空格）：宽高必须为正，坐标可为负（多屏桌面坐标）
bool parseRegion(const std::wstring& text, int& x, int& y, int& width, int& height) {
    int values[4] = {0, 0, 0, 0};
    const wchar_t* cursor = text.c_str();
    for (int index = 0; index < 4; ++index) {
        while (*cursor == L' ' || *cursor == L'\t') {
            ++cursor;
        }
        wchar_t* end = nullptr;
        values[index] = static_cast<int>(std::wcstol(cursor, &end, 10));
        if (end == cursor) {
            return false;
        }
        cursor = end;
        while (*cursor == L' ' || *cursor == L'\t') {
            ++cursor;
        }
        if (index < 3) {
            if (*cursor != L',') {
                return false;
            }
            ++cursor;
        }
    }
    while (*cursor == L' ' || *cursor == L'\t') {
        ++cursor;
    }
    if (*cursor != L'\0' || values[2] <= 0 || values[3] <= 0) {
        return false;
    }
    x = values[0];
    y = values[1];
    width = values[2];
    height = values[3];
    return true;
}

// 严格十进制解析：整串必须被完整消费，拒绝 "1080p"/"abc" 之类脏值
bool parseWideInt(const std::wstring& text, int& value) {
    if (text.empty()) {
        return false;
    }
    wchar_t* end = nullptr;
    const long parsed = std::wcstol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0') {
        return false;
    }
    if (parsed < INT_MIN || parsed > INT_MAX) {
        return false;
    }
    value = static_cast<int>(parsed);
    return true;
}

void printJson(const wpsrecorder::core::CoreJson& json) {
    const std::string text = json.stringify();
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void printUsage() {
    std::fputs(
        "WPSRecorder CLI 用法:\n"
        "  --version\n"
        "  --record --duration <sec> --output <path> [--format mp4|mov|avi|flv|wav] [--fps N]\n"
        "           [--width W --height H | --res <WxH>] [--bitrate <kbps>]\n"
        "           [--audio none|system|mic|both|mix|silent|tone] [--source auto|gdi|dxgi|null]\n"
        "           [--region x,y,w,h] [--window <标题关键字或十进制/0x 十六进制 HWND>]\n"
        "  --daemon [--exit-on-stop]\n"
        "  --start --output <path> [同上可选参数] [--window ...]\n"
        "  --status\n"
        "  --stop [--shutdown]\n",
        stderr);
}

bool parseOptions(int argc, wchar_t* argv[], CliOptions& options, std::string& error) {
    for (int index = 1; index < argc; ++index) {
        std::wstring argument = argv[index] != nullptr ? argv[index] : L"";
        const auto requireValue = [&](std::wstring& value) -> bool {
            if (index + 1 >= argc) {
                error = "缺少参数值: " + wideToUtf8(argument);
                return false;
            }
            value = argv[++index] != nullptr ? argv[index] : L"";
            return true;
        };
        const auto requireNarrow = [&](std::string& value) -> bool {
            std::wstring wide;
            if (!requireValue(wide)) {
                return false;
            }
            value = wideToUtf8(wide);
            return true;
        };

        if (argument == L"--version") {
            options.showVersion = true;
        } else if (argument == L"--help" || argument == L"-h") {
            options.showHelp = true;
        } else if (argument == L"--daemon") {
            options.daemon = true;
        } else if (argument == L"--start") {
            options.start = true;
        } else if (argument == L"--status") {
            options.status = true;
        } else if (argument == L"--stop") {
            options.stop = true;
        } else if (argument == L"--shutdown") {
            options.shutdown = true;
        } else if (argument == L"--record") {
            options.record = true;
        } else if (argument == L"--exit-on-stop") {
            options.exitOnStop = true;
        } else if (argument == L"--output") {
            if (!requireValue(options.output)) {
                return false;
            }
        } else if (argument == L"--window") {
            if (!requireValue(options.window)) {
                return false;
            }
        } else if (argument == L"--region") {
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            if (!parseRegion(value, options.regionX, options.regionY, options.regionWidth,
                             options.regionHeight)) {
                error = "参数格式应为 --region x,y,w,h";
                return false;
            }
            options.hasRegion = true;
        } else if (argument == L"--format") {
            if (!requireNarrow(options.format)) {
                return false;
            }
        } else if (argument == L"--fps") {
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            options.fps = _wtoi(value.c_str());
        } else if (argument == L"--width") {
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            options.width = _wtoi(value.c_str());
        } else if (argument == L"--height") {
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            options.height = _wtoi(value.c_str());
        } else if (argument == L"--res") {
            // 教师评测脚本习惯写法：--res 1920x1080（与 --width/--height 等价，后者优先被覆盖）
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            const std::size_t separator = value.find_first_of(L"xX");
            int width = 0;
            int height = 0;
            if (separator == std::wstring::npos || separator == 0 || separator + 1 >= value.size() ||
                !parseWideInt(value.substr(0, separator), width) ||
                !parseWideInt(value.substr(separator + 1), height)) {
                error = "参数格式应为 --res 宽x高（如 1920x1080）";
                return false;
            }
            if (width < 64 || height < 64 || width > 8192 || height > 4320) {
                error = "--res 超出合法范围 [64..8192]x[64..4320]";
                return false;
            }
            options.width = width;
            options.height = height;
        } else if (argument == L"--bitrate") {
            // 教师评测脚本习惯写法：--bitrate 5000（单位 kbps，内部换算 bps）
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            int kbps = 0;
            if (!parseWideInt(value, kbps)) {
                error = "参数格式应为 --bitrate 码率（单位 kbps）";
                return false;
            }
            if (kbps < 100 || kbps > 200000) {
                error = "--bitrate (kbps) 超出合法范围 [100..200000]";
                return false;
            }
            options.videoBitrateBps = kbps * 1000;
        } else if (argument == L"--duration") {
            std::wstring value;
            if (!requireValue(value)) {
                return false;
            }
            options.durationSec = _wtof(value.c_str());
        } else if (argument == L"--audio") {
            if (!requireNarrow(options.audio)) {
                return false;
            }
        } else if (argument == L"--source") {
            if (!requireNarrow(options.source)) {
                return false;
            }
        } else {
            error = "未知参数: " + wideToUtf8(argument);
            return false;
        }
    }
    return true;
}

// 实际落地的采集通道名：供自动化脚本核对 --window 是否走到了预期防黑屏路由
const char* videoSourceName(wpsrecorder::core::VideoSourceKind kind) {
    using wpsrecorder::core::VideoSourceKind;
    switch (kind) {
        case VideoSourceKind::WgcWindowCapture:
            return "wgc_window";
        case VideoSourceKind::GdiFallback:
            return "gdi_fallback";
        case VideoSourceKind::DxgiDesktopDuplication:
            return "dxgi_desktop";
        case VideoSourceKind::DxgiWindowFollow:
            return "dxgi_window_follow";
        case VideoSourceKind::Null:
            return "null";
    }
    return "unknown";
}

wpsrecorder::core::ContainerFormat containerFromName(const std::string& name) {
    using wpsrecorder::core::ContainerFormat;
    if (name == "mov") {
        return ContainerFormat::Mov;
    }
    if (name == "avi") {
        return ContainerFormat::Avi;
    }
    if (name == "flv") {
        return ContainerFormat::Flv;
    }
    if (name == "wav") {
        return ContainerFormat::Wav;
    }
    return ContainerFormat::Mp4;
}

// --audio 取值映射：none/system/mic/both 为 M2-S1 真实采集模式；
// silent（静音轨）与 tone（440Hz 测试音）保留给无麦克风环境与自动化单测
bool applyAudioModeOption(const std::string& name, wpsrecorder::core::RecordingConfig& config) {
    using wpsrecorder::core::AudioCaptureMode;
    if (name == "none") {
        config.enableAudio = false;
        return true;
    }
    if (name == "silent") {
        config.enableAudio = true;
        return true;
    }
    if (name == "tone") {
        config.enableAudio = true;
        config.useTestToneAudio = true;
        return true;
    }
    config.enableAudio = true;
    if (name == "system") {
        config.audioCaptureMode = AudioCaptureMode::SystemOnly;
        return true;
    }
    if (name == "mic") {
        config.audioCaptureMode = AudioCaptureMode::MicrophoneOnly;
        return true;
    }
    if (name == "both" || name == "mix") {
        config.audioCaptureMode = AudioCaptureMode::Mixed;
        return true;
    }
    return false;
}

wpsrecorder::core::CoreJson makeErrorJson(const std::string& message) {
    using wpsrecorder::core::CoreJson;
    CoreJson json = CoreJson::makeObject();
    json.set("protocol_version", CoreJson(1));
    json.set("ok", CoreJson(false));
    json.set("error", CoreJson(message));
    return json;
}

wpsrecorder::core::CoreJson makeStartRequest(const CliOptions& options, HWND targetWindow) {
    using wpsrecorder::core::CoreJson;
    CoreJson request = CoreJson::makeObject();
    request.set("command", CoreJson("start"));
    request.set("output", CoreJson(wideToUtf8(options.output)));
    request.set("format", CoreJson(options.format));
    request.set("fps", CoreJson(options.fps));
    request.set("audio", CoreJson(options.audio));
    request.set("source", CoreJson(options.source));
    request.set("video_bitrate", CoreJson(options.videoBitrateBps));
    if (options.width > 0 && options.height > 0) {
        request.set("width", CoreJson(options.width));
        request.set("height", CoreJson(options.height));
    }
    if (targetWindow != nullptr) {
        request.set("window_hwnd", CoreJson(static_cast<std::int64_t>(reinterpret_cast<INT_PTR>(targetWindow))));
    }
    if (options.hasRegion) {
        request.set("region_x", CoreJson(options.regionX));
        request.set("region_y", CoreJson(options.regionY));
        request.set("region_width", CoreJson(options.regionWidth));
        request.set("region_height", CoreJson(options.regionHeight));
    }
    return request;
}

// --window 解析失败时统一输出 JSON 错误并返回非零退出码（自动化脚本可直接判定）
bool resolveRequestedWindow(const CliOptions& options, HWND& targetWindow) {
    targetWindow = nullptr;
    if (options.window.empty()) {
        return true;
    }
    std::string windowError;
    if (!wpsrecorder::cli::resolveWindowTarget(options.window, targetWindow, windowError)) {
        printJson(makeErrorJson(windowError));
        return false;
    }
    return true;
}

int runDaemon(const CliOptions& options) {
    wpsrecorder::cli::DaemonOptions daemonOptions;
    daemonOptions.exitOnStop = options.exitOnStop;
    // 生产形态恒为默认策略（严格 Medium/High）；不存在任何环境变量/命令行放行开关
    daemonOptions.allowLowIntegrity = false;

    wpsrecorder::cli::DaemonServer server;
    if (!server.start(daemonOptions)) {
        printJson(makeErrorJson(server.lastError()));
        return 1;
    }
    while (server.isRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    server.stop();
    return 0;
}

int runStart(const CliOptions& options) {
    if (options.output.empty()) {
        printJson(makeErrorJson("missing_output_path"));
        return 2;
    }
    HWND targetWindow = nullptr;
    if (!resolveRequestedWindow(options, targetWindow)) {
        return 1;
    }
    wpsrecorder::cli::IpcClient client;
    std::wstring daemonError;
    if (!client.ensureDaemon(kDaemonReadyTimeoutMs, daemonError)) {
        printJson(makeErrorJson(wideToUtf8(daemonError)));
        return 1;
    }
    wpsrecorder::core::CoreJson response;
    if (!client.request(makeStartRequest(options, targetWindow), response)) {
        printJson(makeErrorJson(client.lastError()));
        return 1;
    }
    printJson(response);
    const wpsrecorder::core::CoreJson* ok = response.find("ok");
    return (ok != nullptr && ok->isBool() && ok->asBool()) ? 0 : 1;
}

int runStatus() {
    wpsrecorder::cli::IpcClient client;
    if (!client.connect(0)) {
        wpsrecorder::core::CoreJson idle = wpsrecorder::core::CoreJson::makeObject();
        idle.set("protocol_version", wpsrecorder::core::CoreJson(1));
        idle.set("state", wpsrecorder::core::CoreJson("idle"));
        idle.set("duration_sec", wpsrecorder::core::CoreJson(0.0));
        idle.set("frames_written", wpsrecorder::core::CoreJson(static_cast<std::int64_t>(0)));
        idle.set("avg_fps", wpsrecorder::core::CoreJson(0.0));
        idle.set("mem_mb", wpsrecorder::core::CoreJson(static_cast<std::int64_t>(0)));
        idle.set("cpu_pct", wpsrecorder::core::CoreJson(0.0));
        printJson(idle);
        return 0;
    }
    wpsrecorder::core::CoreJson request = wpsrecorder::core::CoreJson::makeObject();
    request.set("command", wpsrecorder::core::CoreJson("status"));
    wpsrecorder::core::CoreJson response;
    if (!client.request(request, response)) {
        printJson(makeErrorJson(client.lastError()));
        return 1;
    }
    printJson(response);
    return 0;
}

int runStop(const CliOptions& options) {
    wpsrecorder::cli::IpcClient client;
    if (!client.connect(kDaemonReadyTimeoutMs)) {
        printJson(makeErrorJson("daemon_not_running"));
        return 1;
    }
    wpsrecorder::core::CoreJson stopRequest = wpsrecorder::core::CoreJson::makeObject();
    stopRequest.set("command", wpsrecorder::core::CoreJson("stop"));
    wpsrecorder::core::CoreJson stopResponse;
    if (!client.request(stopRequest, stopResponse)) {
        printJson(makeErrorJson(client.lastError()));
        return 1;
    }
    if (options.shutdown) {
        wpsrecorder::core::CoreJson shutdownRequest = wpsrecorder::core::CoreJson::makeObject();
        shutdownRequest.set("command", wpsrecorder::core::CoreJson("shutdown"));
        wpsrecorder::core::CoreJson shutdownResponse;
        client.request(shutdownRequest, shutdownResponse);
    }
    printJson(stopResponse);
    const wpsrecorder::core::CoreJson* ok = stopResponse.find("ok");
    return (ok != nullptr && ok->isBool() && ok->asBool()) ? 0 : 1;
}

int runRecord(const CliOptions& options) {
    if (options.output.empty() || options.durationSec <= 0.0) {
        printJson(makeErrorJson("missing_duration_or_output"));
        return 2;
    }
    if (wpsrecorder::common::SecureFileGuard::isUnsafeOrDevicePath(options.output)) {
        printJson(makeErrorJson("unsafe_output_path"));
        return 1;
    }
    if (!wpsrecorder::common::SecureFileGuard::validateOutputParentDirectory(options.output)) {
        printJson(makeErrorJson("forbidden_output_directory"));
        return 1;
    }

    wpsrecorder::core::RecordingConfig config;
    config.outputPath = options.output;
    config.container = containerFromName(options.format);
    config.fps = options.fps;
    if (!applyAudioModeOption(options.audio, config)) {
        printJson(makeErrorJson("invalid_audio_mode"));
        return 2;
    }
    config.audioOnly = options.source == "null";
    config.source.forceGdiFallback = options.source == "gdi";
    if (options.hasRegion && !config.audioOnly) {
        config.source.region = wpsrecorder::core::RectI{options.regionX, options.regionY, options.regionWidth,
                                                        options.regionHeight};
    }
    if (!config.audioOnly) {
        HWND targetWindow = nullptr;
        if (!resolveRequestedWindow(options, targetWindow)) {
            return 1;
        }
        config.source.targetWindow = targetWindow;
    }
    if (options.width > 0 && options.height > 0) {
        config.outputSize.width = options.width;
        config.outputSize.height = options.height;
    }
    if (options.videoBitrateBps > 0) {
        config.videoBitrate = options.videoBitrateBps;
    }

    wpsrecorder::core::RecorderEngine engine;
    if (!engine.start(config)) {
        printJson(makeErrorJson(engine.lastError()));
        return 1;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(options.durationSec * 1000.0));
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const bool stopped = engine.stop();
    const wpsrecorder::core::RecordingStats stats = engine.stats();

    wpsrecorder::core::CoreJson json = wpsrecorder::core::CoreJson::makeObject();
    json.set("protocol_version", wpsrecorder::core::CoreJson(1));
    json.set("ok", wpsrecorder::core::CoreJson(stopped));
    json.set("state", wpsrecorder::core::CoreJson(stopped ? "idle" : "error"));
    json.set("duration_sec", wpsrecorder::core::CoreJson(stats.durationSec));
    json.set("frames_written", wpsrecorder::core::CoreJson(stats.framesWritten));
    json.set("avg_fps", wpsrecorder::core::CoreJson(stats.avgFps));
    json.set("output", wpsrecorder::core::CoreJson(wideToUtf8(options.output)));
    json.set("video_source", wpsrecorder::core::CoreJson(videoSourceName(engine.videoSourceKind())));
    if (!stopped) {
        json.set("error", wpsrecorder::core::CoreJson(engine.lastError()));
    }
    printJson(json);
    return stopped ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
    // 首行安全锁定：DLL 搜索路径 + 外部注入环境变量 + 用户隔离崩溃转储
    wpsrecorder::common::SystemProbe::lockProcessDllSearchPaths();
    SetEnvironmentVariableW(L"QT_PLUGIN_PATH", nullptr);
    SetEnvironmentVariableW(L"FONTCONFIG_FILE", nullptr);
    SetEnvironmentVariableW(L"FONTCONFIG_PATH", nullptr);
    const std::wstring crashDirectory = wpsrecorder::common::SecureFileGuard::ensurePrivateAppDataSubdir(L"crash");
    if (!crashDirectory.empty()) {
        wpsrecorder::common::MinidumpHandler::install(crashDirectory);
    }

    CliOptions options;
    std::string parseError;
    if (!parseOptions(argc, argv, options, parseError)) {
        printJson(makeErrorJson(parseError));
        printUsage();
        return 2;
    }
    if (options.showHelp) {
        printUsage();
        return 0;
    }
    if (options.showVersion) {
        std::printf("WPSRecorder CLI %s\n", kCliVersion);
        return 0;
    }
    if (options.daemon) {
        return runDaemon(options);
    }
    if (options.record) {
        return runRecord(options);
    }
    if (options.start) {
        return runStart(options);
    }
    if (options.status) {
        return runStatus();
    }
    if (options.stop) {
        return runStop(options);
    }
    printUsage();
    return 2;
}
