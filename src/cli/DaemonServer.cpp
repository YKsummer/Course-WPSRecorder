#define PSAPI_VERSION 1

#include "DaemonServer.h"

#include <psapi.h>
#include <sddl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "common/DiagnosticLogger.h"
#include "common/IpcFraming.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::cli {
namespace {

constexpr DWORD kPipeBufferBytes = 64 * 1024;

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

std::wstring utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

const char* stateToString(core::RecorderState state) {
    switch (state) {
        case core::RecorderState::Recording:
            return "recording";
        case core::RecorderState::Paused:
            return "paused";
        case core::RecorderState::Stopped:
        case core::RecorderState::Failed:
            return "idle";
        case core::RecorderState::Idle:
            return "idle";
    }
    return "idle";
}

core::CoreJson makeErrorResponse(const char* message) {
    core::CoreJson response = core::CoreJson::makeObject();
    response.set("protocol_version", core::CoreJson(1));
    response.set("ok", core::CoreJson(false));
    response.set("error", core::CoreJson(message != nullptr ? message : "unknown_error"));
    return response;
}

int readInt(const core::CoreJson& request, const char* key, int fallback) {
    const core::CoreJson* value = request.find(key);
    if (value == nullptr || !value->isNumber()) {
        return fallback;
    }
    return static_cast<int>(value->asInt64());
}

std::int64_t readInt64(const core::CoreJson& request, const char* key, std::int64_t fallback) {
    const core::CoreJson* value = request.find(key);
    if (value == nullptr || !value->isNumber()) {
        return fallback;
    }
    return value->asInt64();
}

std::string readString(const core::CoreJson& request, const char* key, const char* fallback) {
    const core::CoreJson* value = request.find(key);
    if (value == nullptr || !value->isString()) {
        return std::string(fallback);
    }
    return value->asString();
}

}  // namespace

DaemonServer::DaemonServer() = default;

DaemonServer::~DaemonServer() {
    stop();
}

std::wstring DaemonServer::pipeName() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_pipeName;
}

std::string DaemonServer::lastError() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_lastError;
}

std::string DaemonServer::lastRejectionReason() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_lastRejection;
}

void DaemonServer::setRejection(const char* reason) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    m_lastRejection = reason != nullptr ? reason : "unknown";
    common::DiagnosticLogger::instance().logf(common::DiagnosticLogger::Level::Warning,
                                              "IPC 客户端被拒绝: %s", m_lastRejection.c_str());
}

bool DaemonServer::start(const DaemonOptions& options) {
    stop();
    m_options = options;

    const common::IntegrityTier tier = common::IpcSecurity::currentProcessIntegrity();
    if (!common::IpcSecurity::isUsableTier(tier)) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "无法确定当前进程完整性级别，拒绝启动守护进程";
        return false;
    }
    common::IntegrityPolicy policy = common::IntegrityPolicy::EnforceMediumOrHigh;
#ifdef WPSRECORDER_UNIT_TEST_ONLY
    if (options.allowLowIntegrity) {
        policy = common::IntegrityPolicy::AllowLowForUnitTest;
    }
#endif
    if (!common::IpcSecurity::isIntegrityAllowed(tier, policy)) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "进程完整性级别低于 Medium，拒绝启动守护进程";
        return false;
    }
    const std::string suffix = common::IpcSecurity::generateRandomHex128();
    if (suffix.empty()) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "BCryptGenRandom 生成 128-bit 随机串失败";
        return false;
    }

    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    const std::wstring pipeName = common::IpcSecurity::buildPipeName(sessionId, tier, suffix);

    const std::wstring sddl = common::IpcSecurity::integritySddl(tier);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (sddl.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                              &descriptor, nullptr)) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "动态 SDDL 安全描述符构造失败";
        return false;
    }
    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;

    HANDLE pipe = CreateNamedPipeW(pipeName.c_str(),
                                   PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, kPipeBufferBytes,
                                   kPipeBufferBytes, 0, &attributes);
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "命名管道创建失败（可能已被抢注）";
        return false;
    }

    common::IpcSessionInfo session;
    session.serverPid = GetCurrentProcessId();
    session.sessionId = sessionId;
    session.pipeName = wideToUtf8(pipeName);
    session.authToken = suffix;
    session.integrityLabel = common::IpcSecurity::integrityLabel(tier);
    if (!common::IpcSecurity::writeSessionMetadata(session)) {
        CloseHandle(pipe);
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_lastError = "会话元数据原子落盘失败";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_pipe = pipe;
        m_pipeName = pipeName;
        m_session = session;
        m_tier = tier;
        m_lastError.clear();
        m_lastRejection.clear();
        m_exitRequested = false;
        m_cpuSampleValid = false;
    }
    m_stopRequested.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    m_thread = std::thread(&DaemonServer::acceptLoop, this);
    return true;
}

void DaemonServer::stop() {
    m_stopRequested.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_engineMutex);
        if (m_engine.isRunning()) {
            m_engine.stop();
        }
    }
    HANDLE pipe = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        pipe = m_pipe;
        m_pipe = INVALID_HANDLE_VALUE;
    }
    if (pipe != INVALID_HANDLE_VALUE) {
        // 关闭服务端句柄以打断阻塞中的 ConnectNamedPipe / ReadFile
        CancelIoEx(pipe, nullptr);
        CloseHandle(pipe);
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (m_tier != common::IntegrityTier::Unknown && !m_session.pipeName.empty()) {
            common::IpcSecurity::removeSessionMetadata(m_tier);
        }
        m_tier = common::IntegrityTier::Unknown;
        m_session = common::IpcSessionInfo{};
        m_pipeName.clear();
    }
    m_running.store(false, std::memory_order_release);
}

void DaemonServer::acceptLoop() {
    for (;;) {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            pipe = m_pipe;
        }
        if (pipe == INVALID_HANDLE_VALUE || m_stopRequested.load(std::memory_order_acquire)) {
            break;
        }

        const BOOL connected = ConnectNamedPipe(pipe, nullptr) != FALSE;
        const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
        if (!connected && connectError != ERROR_PIPE_CONNECTED) {
            if (m_stopRequested.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        if (!common::IpcSecurity::verifyPipeClient(pipe)) {
            setRejection("client_identity_mismatch");
            DisconnectNamedPipe(pipe);
            continue;
        }

        // 单连接可承载多条命令；每条帧都重新校验 protocol_version 与 auth_token
        bool exitAfterConnection = false;
        for (;;) {
            core::CoreJson request;
            if (!common::IpcFraming::readJson(pipe, request)) {
                break;
            }

            const core::CoreJson* version = request.find("protocol_version");
            const core::CoreJson* token = request.find("auth_token");
            if (version == nullptr || !version->isNumber() || version->asInt64() != 1 || token == nullptr ||
                !token->isString() ||
                !common::IpcSecurity::constantTimeEquals(token->asString(), m_session.authToken)) {
                setRejection("auth_token_or_protocol_mismatch");
                break;
            }

            core::CoreJson response;
            processRequest(request, response);
            if (!common::IpcFraming::writeJson(pipe, response)) {
                break;
            }
            FlushFileBuffers(pipe);
            if (m_exitRequested) {
                exitAfterConnection = true;
                break;
            }
        }
        DisconnectNamedPipe(pipe);

        if (exitAfterConnection) {
            break;
        }
    }
    m_running.store(false, std::memory_order_release);
}

bool DaemonServer::processRequest(const core::CoreJson& request, core::CoreJson& response) {
    const std::string command = readString(request, "command", "");
    if (command == "status") {
        fillStatus(response);
        return true;
    }
    if (command == "start") {
        return handleStart(request, response);
    }
    if (command == "stop") {
        response = core::CoreJson::makeObject();
        response.set("protocol_version", core::CoreJson(1));
        bool stopped = true;
        {
            std::lock_guard<std::mutex> lock(m_engineMutex);
            if (m_engine.isRunning()) {
                stopped = m_engine.stop();
                if (!stopped) {
                    response.set("error", core::CoreJson(m_engine.lastError()));
                }
            }
        }
        response.set("ok", core::CoreJson(stopped));
        response.set("command", core::CoreJson("stop"));
        if (m_options.exitOnStop) {
            m_exitRequested = true;
        }
        return stopped;
    }
    if (command == "shutdown") {
        {
            std::lock_guard<std::mutex> lock(m_engineMutex);
            if (m_engine.isRunning()) {
                m_engine.stop();
            }
        }
        response = core::CoreJson::makeObject();
        response.set("protocol_version", core::CoreJson(1));
        response.set("ok", core::CoreJson(true));
        response.set("command", core::CoreJson("shutdown"));
        m_exitRequested = true;
        return true;
    }
    response = makeErrorResponse("unknown_command");
    return false;
}

bool DaemonServer::handleStart(const core::CoreJson& request, core::CoreJson& response) {
    {
        std::lock_guard<std::mutex> lock(m_engineMutex);
        if (m_engine.isRunning()) {
            response = makeErrorResponse("already_recording");
            return false;
        }
    }
    const std::string output = readString(request, "output", "");
    if (output.empty()) {
        response = makeErrorResponse("missing_output_path");
        return false;
    }
    const std::wstring outputPath = utf8ToWide(output);
    if (outputPath.empty()) {
        response = makeErrorResponse("invalid_output_path");
        return false;
    }
    if (common::SecureFileGuard::isUnsafeOrDevicePath(outputPath)) {
        response = makeErrorResponse("unsafe_output_path");
        return false;
    }
    if (!common::SecureFileGuard::validateOutputParentDirectory(outputPath)) {
        response = makeErrorResponse("forbidden_output_directory");
        return false;
    }

    core::RecordingConfig config;
    config.outputPath = outputPath;
    const std::string format = readString(request, "format", "mp4");
    if (format == "mov") {
        config.container = core::ContainerFormat::Mov;
    } else if (format == "avi") {
        config.container = core::ContainerFormat::Avi;
    } else if (format == "flv") {
        config.container = core::ContainerFormat::Flv;
    } else if (format == "wav") {
        config.container = core::ContainerFormat::Wav;
    } else {
        config.container = core::ContainerFormat::Mp4;
    }
    config.fps = readInt(request, "fps", 30);
    const int width = readInt(request, "width", 0);
    const int height = readInt(request, "height", 0);
    if (width > 0 && height > 0) {
        config.outputSize.width = width;
        config.outputSize.height = height;
    }
    // --bitrate 透传：<= 0 或未传时维持编码器默认自动码率
    const int videoBitrate = readInt(request, "video_bitrate", 0);
    if (videoBitrate > 0) {
        config.videoBitrate = videoBitrate;
    }
    const std::string audioMode = readString(request, "audio", "silent");
    config.enableAudio = audioMode != "none";
    config.useTestToneAudio = audioMode == "tone";
    if (audioMode == "system") {
        config.audioCaptureMode = core::AudioCaptureMode::SystemOnly;
    } else if (audioMode == "mic") {
        config.audioCaptureMode = core::AudioCaptureMode::MicrophoneOnly;
    } else if (audioMode == "both" || audioMode == "mix") {
        config.audioCaptureMode = core::AudioCaptureMode::Mixed;
    } else if (audioMode != "none" && audioMode != "silent" && audioMode != "tone") {
        response = makeErrorResponse("invalid_audio_mode");
        return false;
    }
    const std::string sourceMode = readString(request, "source", "auto");
    if (sourceMode == "gdi") {
        config.source.forceGdiFallback = true;
    } else if (sourceMode == "null") {
        config.audioOnly = true;
    }
    // 窗口录制：CLI --window 解析出的 HWND 经 JSON 透传，底层自动走与 GUI 一致的防黑屏三级路由
    const std::int64_t windowHandleValue = readInt64(request, "window_hwnd", 0);
    if (windowHandleValue != 0 && !config.audioOnly) {
        const HWND targetWindow = reinterpret_cast<HWND>(static_cast<INT_PTR>(windowHandleValue));
        if (targetWindow == nullptr || IsWindow(targetWindow) == FALSE) {
            response = makeErrorResponse("invalid_window_hwnd");
            return false;
        }
        config.source.targetWindow = targetWindow;
    }

    // 区域录制：CLI --region 解析出的桌面坐标矩形（窗口优先，二者同时存在时以窗口为准）
    const int regionWidth = readInt(request, "region_width", 0);
    const int regionHeight = readInt(request, "region_height", 0);
    if (regionWidth > 0 && regionHeight > 0 && !config.audioOnly && config.source.targetWindow == nullptr) {
        config.source.region.x = readInt(request, "region_x", 0);
        config.source.region.y = readInt(request, "region_y", 0);
        config.source.region.width = regionWidth;
        config.source.region.height = regionHeight;
    }

    bool started = false;
    {
        std::lock_guard<std::mutex> lock(m_engineMutex);
        started = m_engine.start(config);
    }
    response = core::CoreJson::makeObject();
    response.set("protocol_version", core::CoreJson(1));
    response.set("ok", core::CoreJson(started));
    response.set("command", core::CoreJson("start"));
    if (!started) {
        std::lock_guard<std::mutex> lock(m_engineMutex);
        response.set("error", core::CoreJson(m_engine.lastError()));
    }
    return started;
}

void DaemonServer::fillStatus(core::CoreJson& response) {
    core::RecordingStats stats;
    {
        std::lock_guard<std::mutex> lock(m_engineMutex);
        stats = m_engine.stats();
    }
    response = core::CoreJson::makeObject();
    response.set("protocol_version", core::CoreJson(1));
    response.set("state", core::CoreJson(stateToString(stats.state)));
    response.set("duration_sec", core::CoreJson(stats.durationSec));
    response.set("frames_written", core::CoreJson(stats.framesWritten));
    response.set("avg_fps", core::CoreJson(stats.avgFps));
    fillResourceUsage(response);
}

void DaemonServer::fillResourceUsage(core::CoreJson& response) {
    std::uint64_t memoryMb = 0;
    PROCESS_MEMORY_COUNTERS counters = {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        memoryMb = static_cast<std::uint64_t>(counters.WorkingSetSize / (1024ull * 1024ull));
    }

    FILETIME creation = {};
    FILETIME exitTime = {};
    FILETIME kernelTime = {};
    FILETIME userTime = {};
    std::uint64_t cpuTicks = 0;
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernelTime, &userTime)) {
        const std::uint64_t kernel =
            (static_cast<std::uint64_t>(kernelTime.dwHighDateTime) << 32) | kernelTime.dwLowDateTime;
        const std::uint64_t user =
            (static_cast<std::uint64_t>(userTime.dwHighDateTime) << 32) | userTime.dwLowDateTime;
        cpuTicks = kernel + user;
    }
    const std::uint64_t wallMs = GetTickCount64();

    double cpuPercent = 0.0;
    if (m_cpuSampleValid && wallMs > m_lastCpuWallMs && cpuTicks >= m_lastCpuTicks) {
        SYSTEM_INFO info = {};
        GetSystemInfo(&info);
        const double coreCount = std::max<DWORD>(1, info.dwNumberOfProcessors);
        const double cpuMs = static_cast<double>(cpuTicks - m_lastCpuTicks) / 10000.0;
        const double elapsedMs = static_cast<double>(wallMs - m_lastCpuWallMs);
        cpuPercent = cpuMs / elapsedMs / coreCount * 100.0;
        cpuPercent = std::clamp(cpuPercent, 0.0, 100.0);
    }
    m_lastCpuTicks = cpuTicks;
    m_lastCpuWallMs = wallMs;
    m_cpuSampleValid = true;

    response.set("mem_mb", core::CoreJson(static_cast<std::int64_t>(memoryMb)));
    const double rounded = std::round(cpuPercent * 10.0) / 10.0;
    response.set("cpu_pct", core::CoreJson(rounded));
}

core::CoreJson DaemonServer::handleRequestForTesting(const core::CoreJson& request) {
    core::CoreJson response;
    processRequest(request, response);
    return response;
}

}  // namespace wpsrecorder::cli
