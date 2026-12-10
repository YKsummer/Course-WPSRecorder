#include "IpcClient.h"

#include <chrono>
#include <thread>
#include <vector>

#include "common/IpcFraming.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::cli {
namespace {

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

std::wstring currentExecutablePath() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return std::wstring();
    }
    return std::wstring(buffer, length);
}

}  // namespace

IpcClient::IpcClient() = default;

IpcClient::~IpcClient() {
    close();
}

bool IpcClient::readActiveSession(common::IpcSessionInfo& outInfo) {
    const common::IntegrityTier tier = common::IpcSecurity::currentProcessIntegrity();
    if (!common::IpcSecurity::isUsableTier(tier)) {
        return false;
    }
    return common::IpcSecurity::readSessionMetadata(tier, outInfo);
}

bool IpcClient::connectOnce(const common::IpcSessionInfo& session) {
    const std::wstring pipeName = utf8ToWide(session.pipeName);
    if (pipeName.empty()) {
        m_lastError = "pipe_name_invalid";
        return false;
    }
    HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        m_lastError = "pipe_unavailable";
        return false;
    }
    if (!common::IpcSecurity::verifyPipeServer(pipe, session)) {
        CloseHandle(pipe);
        m_lastError = "server_identity_mismatch";
        return false;
    }
    m_pipe = pipe;
    m_session = session;
    m_lastError.clear();
    return true;
}

bool IpcClient::connect(int timeoutMs) {
    close();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    for (;;) {
        common::IpcSessionInfo session;
        if (readActiveSession(session)) {
            if (connectOnce(session)) {
                return true;
            }
        } else {
            m_lastError = "session_metadata_missing";
        }
        if (timeoutMs <= 0 || std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void IpcClient::close() {
    if (m_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(m_pipe);
        m_pipe = INVALID_HANDLE_VALUE;
    }
    m_session = common::IpcSessionInfo{};
}

bool IpcClient::request(const core::CoreJson& command, core::CoreJson& response) {
    if (m_pipe == INVALID_HANDLE_VALUE) {
        m_lastError = "not_connected";
        return false;
    }
    core::CoreJson payload = command;
    payload.set("protocol_version", core::CoreJson(1));
    payload.set("auth_token", core::CoreJson(m_session.authToken));
    if (!common::IpcFraming::writeJson(m_pipe, payload)) {
        m_lastError = "write_failed";
        return false;
    }
    if (!common::IpcFraming::readJson(m_pipe, response)) {
        m_lastError = "read_failed";
        return false;
    }
    return true;
}

bool IpcClient::spawnDaemon(std::wstring& error) {
    const std::wstring executable = currentExecutablePath();
    if (executable.empty()) {
        error = L"无法确定 CLI 可执行文件路径";
        return false;
    }
    const std::wstring commandLine = common::SecureFileGuard::escapeWindowsCommandLineArg(executable) + L" --daemon";
    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo = {};
    const BOOL created = CreateProcessW(executable.c_str(), buffer.data(), nullptr, nullptr, FALSE,
                                        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &startupInfo,
                                        &processInfo);
    if (!created) {
        error = L"自动拉起守护进程失败";
        return false;
    }
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    return true;
}

bool IpcClient::ensureDaemon(int timeoutMs, std::wstring& error) {
    error.clear();
    if (connect(0)) {
        return true;
    }
    if (!spawnDaemon(error)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(timeoutMs, 100));
    while (std::chrono::steady_clock::now() < deadline) {
        if (connect(0)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    error = L"等待守护进程就绪超时";
    return false;
}

}  // namespace wpsrecorder::cli
