#include "common/IpcSecurity.h"

#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <vector>

#include "common/CoreJson.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::common {
namespace {

constexpr std::uint64_t kMaxSessionMetadataBytes = 64ull * 1024ull;

std::wstring sessionDirectory() {
    // 测试与多实例隔离：允许 WPSRECORDER_IPC_DIR 覆盖默认会话目录
    wchar_t overrideBuffer[MAX_PATH * 2] = {};
    const DWORD overrideLength = GetEnvironmentVariableW(L"WPSRECORDER_IPC_DIR", overrideBuffer, MAX_PATH * 2);
    if (overrideLength > 0 && overrideLength < MAX_PATH * 2) {
        const std::wstring overrideDirectory(overrideBuffer, overrideLength);
        CreateDirectoryW(overrideDirectory.c_str(), nullptr);
        return overrideDirectory;
    }
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH * 2);
    if (length == 0 || length >= MAX_PATH * 2) {
        return std::wstring();
    }
    const std::wstring directory = std::wstring(buffer, length) + L"\\WPSRecorder";
    CreateDirectoryW(directory.c_str(), nullptr);
    return directory;
}

bool queryTokenUserSid(HANDLE token, std::vector<std::uint8_t>& sidBuffer) {
    DWORD length = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &length);
    if (length == 0) {
        return false;
    }
    sidBuffer.assign(length, 0);
    return GetTokenInformation(token, TokenUser, sidBuffer.data(), length, &length) != FALSE;
}

IntegrityTier tierFromLabel(const std::string& label) {
    if (label == "high") {
        return IntegrityTier::HighOrAbove;
    }
    if (label == "med") {
        return IntegrityTier::Medium;
    }
    if (label == "low") {
        return IntegrityTier::LowOrBelow;
    }
    return IntegrityTier::Unknown;
}

// 归一化：剥离 \\?\ 前缀、去掉末尾分隔符、统一小写
std::wstring normalizeDirectory(std::wstring path) {    if (path.rfind(L"\\\\?\\", 0) == 0) {
        path.erase(0, 4);
    }
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    std::transform(path.begin(), path.end(), path.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return path;
}

}  // namespace

IntegrityTier IpcSecurity::queryTokenIntegrity(HANDLE token) {
    if (token == nullptr || token == INVALID_HANDLE_VALUE) {
        return IntegrityTier::Unknown;
    }
    DWORD length = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &length);
    if (length == 0) {
        return IntegrityTier::Unknown;
    }
    std::vector<std::uint8_t> buffer(length, 0);
    if (!GetTokenInformation(token, TokenIntegrityLevel, buffer.data(), length, &length)) {
        return IntegrityTier::Unknown;
    }
    const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer.data());
    if (label->Label.Sid == nullptr) {
        return IntegrityTier::Unknown;
    }
    const DWORD subAuthorityCount = *GetSidSubAuthorityCount(label->Label.Sid);
    if (subAuthorityCount == 0) {
        return IntegrityTier::Unknown;
    }
    const DWORD rid = *GetSidSubAuthority(label->Label.Sid, subAuthorityCount - 1);
    if (rid >= SECURITY_MANDATORY_HIGH_RID) {
        return IntegrityTier::HighOrAbove;
    }
    if (rid >= SECURITY_MANDATORY_MEDIUM_RID) {
        return IntegrityTier::Medium;
    }
    return IntegrityTier::LowOrBelow;
}

IntegrityTier IpcSecurity::queryProcessIntegrity(HANDLE process) {
    // 注意：GetCurrentProcess() 返回的伪句柄恰为 (HANDLE)-1，不可与 INVALID_HANDLE_VALUE 比较
    if (process == nullptr) {
        return IntegrityTier::Unknown;
    }
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) {
        return IntegrityTier::Unknown;
    }
    const IntegrityTier tier = queryTokenIntegrity(token);
    CloseHandle(token);
    return tier;
}

IntegrityTier IpcSecurity::currentProcessIntegrity() {
    return queryProcessIntegrity(GetCurrentProcess());
}

const char* IpcSecurity::integrityLabel(IntegrityTier tier) {
    switch (tier) {
        case IntegrityTier::HighOrAbove:
            return "high";
        case IntegrityTier::Medium:
            return "med";
        case IntegrityTier::LowOrBelow:
            return "low";
        case IntegrityTier::Unknown:
            return "unknown";
    }
    return "unknown";
}

bool IpcSecurity::isSupportedTier(IntegrityTier tier) {
    return tier == IntegrityTier::Medium || tier == IntegrityTier::HighOrAbove;
}

bool IpcSecurity::isUsableTier(IntegrityTier tier) {
    return tier == IntegrityTier::LowOrBelow || tier == IntegrityTier::Medium ||
           tier == IntegrityTier::HighOrAbove;
}

std::wstring IpcSecurity::integritySddl(IntegrityTier tier) {
    if (tier == IntegrityTier::HighOrAbove) {
        return L"D:(A;;GA;;;OW)(A;;GA;;;SY)S:(ML;;NW;;;HI)";
    }
    if (tier == IntegrityTier::Medium) {
        return L"D:(A;;GA;;;OW)(A;;GA;;;SY)S:(ML;;NW;;;ME)";
    }
    if (tier == IntegrityTier::LowOrBelow) {
        return L"D:(A;;GA;;;OW)(A;;GA;;;SY)S:(ML;;NW;;;LW)";
    }
    return std::wstring();
}

std::string IpcSecurity::generateRandomHex128() {
    std::uint8_t bytes[16] = {};
    const NTSTATUS status = BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status != 0) {
        return std::string();
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(32, '\0');
    for (std::size_t index = 0; index < 16; ++index) {
        out[index * 2] = kHex[(bytes[index] >> 4) & 0x0F];
        out[index * 2 + 1] = kHex[bytes[index] & 0x0F];
    }
    return out;
}

std::wstring IpcSecurity::buildPipeName(std::uint32_t sessionId, IntegrityTier tier,
                                        const std::string& suffixHex) {
    const std::string label = integrityLabel(tier);
    const std::wstring wideLabel(label.begin(), label.end());
    const std::wstring suffix(suffixHex.begin(), suffixHex.end());
    return L"\\\\.\\pipe\\wpsrecorder_ipc_" + std::to_wstring(sessionId) + L"_" + wideLabel + L"_" + suffix;
}

bool IpcSecurity::constantTimeEquals(const std::string& left, const std::string& right) {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference |= static_cast<unsigned char>(left[index] ^ right[index]);
    }
    return difference == 0;
}

std::wstring IpcSecurity::directoryOf(const std::wstring& imagePath) {
    const std::wstring::size_type separator = imagePath.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        return std::wstring();
    }
    return imagePath.substr(0, separator);
}

bool IpcSecurity::sameInstallDirectory(const std::wstring& imagePathA, const std::wstring& imagePathB) {
    const std::wstring directoryA = normalizeDirectory(directoryOf(imagePathA));
    const std::wstring directoryB = normalizeDirectory(directoryOf(imagePathB));
    if (directoryA.empty() || directoryB.empty()) {
        return false;
    }
    return directoryA == directoryB;
}

bool IpcSecurity::queryProcessImagePath(std::uint32_t processId, std::wstring& outImagePath) {
    outImagePath.clear();
    if (processId == 0) {
        return false;
    }
    UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId));
    if (!process.isValid()) {
        return false;
    }
    wchar_t buffer[MAX_PATH * 2] = {};
    DWORD length = static_cast<DWORD>(std::size(buffer));
    if (!QueryFullProcessImageNameW(process.get(), 0, buffer, &length)) {
        return false;
    }
    outImagePath.assign(buffer, length);
    return !outImagePath.empty();
}

std::wstring IpcSecurity::currentProcessImagePath() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return std::wstring();
    }
    return std::wstring(buffer, length);
}

bool IpcSecurity::sameUserAndIntegrity(HANDLE tokenA, HANDLE tokenB) {
    if (tokenA == nullptr || tokenB == nullptr) {
        return false;
    }
    std::vector<std::uint8_t> userA;
    std::vector<std::uint8_t> userB;
    if (!queryTokenUserSid(tokenA, userA) || !queryTokenUserSid(tokenB, userB)) {
        return false;
    }
    const auto* sidA = reinterpret_cast<const TOKEN_USER*>(userA.data())->User.Sid;
    const auto* sidB = reinterpret_cast<const TOKEN_USER*>(userB.data())->User.Sid;
    if (sidA == nullptr || sidB == nullptr || !EqualSid(const_cast<PSID>(sidA), const_cast<PSID>(sidB))) {
        return false;
    }
    return queryTokenIntegrity(tokenA) == queryTokenIntegrity(tokenB);
}

bool IpcSecurity::verifyPipeServer(HANDLE pipe, const IpcSessionInfo& expected) {
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    ULONG serverPid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &serverPid) || serverPid != expected.serverPid) {
        return false;
    }
    std::wstring imagePath;
    if (!queryProcessImagePath(serverPid, imagePath)) {
        return false;
    }
    if (!sameInstallDirectory(imagePath, currentProcessImagePath())) {
        return false;
    }
    UniqueHandle serverProcess(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, serverPid));
    if (!serverProcess.isValid()) {
        return false;
    }
    HANDLE serverToken = nullptr;
    HANDLE selfToken = nullptr;
    if (!OpenProcessToken(serverProcess.get(), TOKEN_QUERY, &serverToken)) {
        return false;
    }
    UniqueHandle serverTokenHandle(serverToken);
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &selfToken)) {
        return false;
    }
    UniqueHandle selfTokenHandle(selfToken);
    return sameUserAndIntegrity(serverTokenHandle.get(), selfTokenHandle.get());
}

bool IpcSecurity::verifyPipeClient(HANDLE pipe) {
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid)) {
        return false;
    }
    std::wstring imagePath;
    if (!queryProcessImagePath(clientPid, imagePath)) {
        return false;
    }
    if (!sameInstallDirectory(imagePath, currentProcessImagePath())) {
        return false;
    }

    // 模拟客户端安全上下文取 TokenUser/IL，取完立即恢复自身上下文
    if (!ImpersonateNamedPipeClient(pipe)) {
        return false;
    }
    HANDLE clientToken = nullptr;
    const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &clientToken);
    RevertToSelf();
    if (!opened || clientToken == nullptr) {
        if (clientToken != nullptr) {
            CloseHandle(clientToken);
        }
        return false;
    }
    UniqueHandle clientTokenHandle(clientToken);

    HANDLE selfToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &selfToken)) {
        return false;
    }
    UniqueHandle selfTokenHandle(selfToken);
    return sameUserAndIntegrity(clientTokenHandle.get(), selfTokenHandle.get());
}

std::wstring IpcSecurity::sessionMetadataPathForDirectory(const std::wstring& directory, IntegrityTier tier) {
    if (directory.empty() || !isUsableTier(tier)) {
        return std::wstring();
    }
    const std::string label = integrityLabel(tier);
    const std::wstring wideLabel(label.begin(), label.end());
    return directory + L"\\ipc_session_" + wideLabel + L".json";
}

std::wstring IpcSecurity::sessionMetadataPath(IntegrityTier tier) {
    const std::wstring directory = sessionDirectory();
    return sessionMetadataPathForDirectory(directory, tier);
}

bool IpcSecurity::writeSessionMetadataTo(const std::wstring& directory, const IpcSessionInfo& info) {
    const std::wstring targetPath = sessionMetadataPathForDirectory(directory, tierFromLabel(info.integrityLabel));
    if (targetPath.empty()) {
        return false;
    }

    core::CoreJson json = core::CoreJson::makeObject();
    json.set("server_pid", core::CoreJson(static_cast<std::int64_t>(info.serverPid)));
    json.set("session_id", core::CoreJson(static_cast<std::int64_t>(info.sessionId)));
    json.set("pipe_name", core::CoreJson(info.pipeName));
    json.set("auth_token", core::CoreJson(info.authToken));
    json.set("integrity", core::CoreJson(info.integrityLabel));
    const std::string payload = json.stringify();

    std::wstring tempPath;
    UniqueHandle file = SecureFileGuard::createExclusiveTempFile(directory, L"ipc_session", L".json", tempPath);
    if (!file.isValid()) {
        return false;
    }
    DWORD written = 0;
    if (!WriteFile(file.get(), payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr) ||
        written != payload.size()) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    file.reset();
    if (!MoveFileExW(tempPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

bool IpcSecurity::writeSessionMetadata(const IpcSessionInfo& info) {
    return writeSessionMetadataTo(sessionDirectory(), info);
}

bool IpcSecurity::readSessionMetadataFrom(const std::wstring& directory, IntegrityTier tier,
                                          IpcSessionInfo& outInfo) {
    const std::wstring path = sessionMetadataPathForDirectory(directory, tier);
    if (path.empty()) {
        return false;
    }
    UniqueHandle file = SecureFileGuard::openValidatedLocalFile(path, kMaxSessionMetadataBytes,
                                                                FileShareMode::ReadOnlyStrict);
    if (!file.isValid()) {
        return false;
    }
    std::string payload;
    payload.resize(static_cast<std::size_t>(kMaxSessionMetadataBytes));
    DWORD read = 0;
    if (!ReadFile(file.get(), payload.data(), static_cast<DWORD>(payload.size()), &read, nullptr)) {
        return false;
    }
    payload.resize(read);

    core::CoreJson json;
    if (!core::CoreJson::parse(payload, json) || !json.isObject()) {
        return false;
    }
    const core::CoreJson* pid = json.find("server_pid");
    const core::CoreJson* pipeName = json.find("pipe_name");
    const core::CoreJson* token = json.find("auth_token");
    const core::CoreJson* integrity = json.find("integrity");
    const core::CoreJson* sessionId = json.find("session_id");
    if (pid == nullptr || !pid->isNumber() || pipeName == nullptr || !pipeName->isString() || token == nullptr ||
        !token->isString() || integrity == nullptr || !integrity->isString()) {
        return false;
    }
    outInfo.serverPid = static_cast<std::uint32_t>(pid->asInt64());
    outInfo.sessionId = (sessionId != nullptr && sessionId->isNumber())
                            ? static_cast<std::uint32_t>(sessionId->asInt64())
                            : 0;
    outInfo.pipeName = pipeName->asString();
    outInfo.authToken = token->asString();
    outInfo.integrityLabel = integrity->asString();
    return !outInfo.pipeName.empty() && !outInfo.authToken.empty();
}

bool IpcSecurity::readSessionMetadata(IntegrityTier tier, IpcSessionInfo& outInfo) {
    return readSessionMetadataFrom(sessionDirectory(), tier, outInfo);
}

void IpcSecurity::removeSessionMetadata(IntegrityTier tier) {
    const std::wstring path = sessionMetadataPath(tier);
    if (!path.empty()) {
        DeleteFileW(path.c_str());
    }
}

}  // namespace wpsrecorder::common
