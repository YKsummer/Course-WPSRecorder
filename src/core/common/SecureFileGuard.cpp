#include "common/SecureFileGuard.h"

#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <string>
#include <vector>

#include "DiagnosticLogger.h"

namespace wpsrecorder::common {
namespace {

constexpr std::size_t kMaxPathLength = 32767;

bool IsSeparator(wchar_t ch) {
    return ch == L'\\' || ch == L'/';
}

std::wstring ToUpperCopy(std::wstring_view text) {
    std::wstring result(text);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });
    return result;
}

// 组件剥离扩展名与尾部空格后比对 DOS 保留设备名
bool IsReservedDeviceName(std::wstring_view component) {
    std::wstring name(component);
    while (!name.empty() && name.back() == L' ') {
        name.pop_back();
    }
    const std::wstring::size_type dot = name.find(L'.');
    if (dot != std::wstring::npos) {
        name.erase(dot);
    }
    while (!name.empty() && name.back() == L' ') {
        name.pop_back();
    }
    if (name.empty()) {
        return false;
    }

    const std::wstring upper = ToUpperCopy(name);
    if (upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL") {
        return true;
    }
    if (upper.size() == 4 && (upper.compare(0, 3, L"COM") == 0 || upper.compare(0, 3, L"LPT") == 0)) {
        return upper[3] >= L'1' && upper[3] <= L'9';
    }
    return false;
}

std::wstring JoinPath(std::wstring_view dir, std::wstring_view name) {
    std::wstring result(dir);
    if (result.empty() || !IsSeparator(result.back())) {
        result.push_back(L'\\');
    }
    result.append(name);
    return result;
}

// 128-bit CSPRNG 随机十六进制串（BCryptGenRandom 系统首选随机源）
std::wstring RandomHex128() {
    std::array<unsigned char, 16> bytes{};
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return std::wstring();
    }
    static const wchar_t kDigits[] = L"0123456789abcdef";
    std::wstring hex;
    hex.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes) {
        hex.push_back(kDigits[(byte >> 4) & 0x0F]);
        hex.push_back(kDigits[byte & 0x0F]);
    }
    return hex;
}

// 断言：磁盘文件、单硬链接、大小不超限
bool IsSingleLinkDiskFile(HANDLE handle, std::uint64_t maxBytes) {
    if (GetFileType(handle) != FILE_TYPE_DISK) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        return false;
    }
    if (info.nNumberOfLinks != 1) {
        return false;
    }
    const std::uint64_t size =
        (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | static_cast<std::uint64_t>(info.nFileSizeLow);
    if (maxBytes != 0 && size > maxBytes) {
        return false;
    }
    return true;
}

bool EqualsOrChildOf(const std::wstring& candidate, std::wstring root) {
    while (!root.empty() && IsSeparator(root.back())) {
        root.pop_back();
    }
    if (root.empty()) {
        return false;
    }
    if (CompareStringOrdinal(candidate.c_str(), static_cast<int>(candidate.size()), root.c_str(),
                             static_cast<int>(root.size()), TRUE) == CSTR_EQUAL) {
        return true;
    }
    if (candidate.size() <= root.size()) {
        return false;
    }
    const std::wstring prefix = candidate.substr(0, root.size());
    if (CompareStringOrdinal(prefix.c_str(), static_cast<int>(prefix.size()), root.c_str(),
                             static_cast<int>(root.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    return IsSeparator(candidate[root.size()]);
}

std::wstring GetEnvVar(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return std::wstring();
    }
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) {
        return std::wstring();
    }
    value.resize(written);
    return value;
}

// 日志输出用：宽字符路径转 UTF-8（失败返回空串）
std::string WideToUtf8(const std::wstring& text) {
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

// 逐级递归创建目录（全新便携目录可能整体不存在）
bool EnsureDirectoryTree(const std::wstring& directory) {    if (directory.empty()) {
        return false;
    }
    std::wstring current;
    current.reserve(directory.size());
    std::size_t index = 0;
    if (directory.size() >= 2 && directory[1] == L':') {
        current = directory.substr(0, 2);
        index = 2;
    }
    while (index < directory.size()) {
        if (IsSeparator(directory[index])) {
            ++index;
            continue;
        }
        std::size_t next = index;
        while (next < directory.size() && !IsSeparator(directory[next])) {
            ++next;
        }
        if (!current.empty() && !IsSeparator(current.back())) {
            current.push_back(L'\\');
        }
        current.append(directory, index, next - index);
        if (!CreateDirectoryW(current.c_str(), nullptr)) {
            const DWORD createError = GetLastError();
            if (createError != ERROR_ALREADY_EXISTS) {
                return false;
            }
            // 同名普通文件会返回 ERROR_ALREADY_EXISTS：必须确认现存的确实是目录
            const DWORD attributes = GetFileAttributesW(current.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return false;
            }
        }
        index = next;
    }
    return !current.empty();
}

// 真实写探针：CREATE_ALWAYS + FILE_FLAG_DELETE_ON_CLOSE，句柄关闭即自删，绝不残留垃圾文件
bool IsDirectoryWritable(const std::wstring& directory) {
    if (directory.empty()) {
        return false;
    }
    const std::wstring probePath = JoinPath(directory, L"wps_data_probe_" + RandomHex128() + L".tmp");
    HANDLE probe = CreateFileW(probePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
        return false;
    }
    const char payload = '1';
    DWORD written = 0;
    const bool ok = WriteFile(probe, &payload, 1, &written, nullptr) != FALSE && written == 1;
    CloseHandle(probe);
    DeleteFileW(probePath.c_str());  // DELETE_ON_CLOSE 兜底：外部扫描句柄可能导致延迟删除
    return ok;
}

}  // namespace

UniqueHandle::~UniqueHandle() {
    reset();
}

UniqueHandle::UniqueHandle(UniqueHandle&& other) noexcept : m_handle(other.m_handle) {
    other.m_handle = nullptr;
}

UniqueHandle& UniqueHandle::operator=(UniqueHandle&& other) noexcept {
    if (this != &other) {
        reset(other.m_handle);
        other.m_handle = nullptr;
    }
    return *this;
}

void UniqueHandle::reset(HANDLE handle) {
    if (isValid()) {
        CloseHandle(m_handle);
    }
    m_handle = handle;
}

HANDLE UniqueHandle::release() {
    const HANDLE released = m_handle;
    m_handle = nullptr;
    return released;
}

bool SecureFileGuard::isUnsafeOrDevicePath(std::wstring_view path) {
    if (path.empty() || path.size() >= kMaxPathLength) {
        return true;
    }
    // UNC（\\server\share）、设备命名空间（\\.\）与扩展前缀（\\?\）
    if (path.size() >= 2 && ((path[0] == L'\\' && path[1] == L'\\') || (path[0] == L'/' && path[1] == L'/'))) {
        return true;
    }
    // 仅允许盘符后的冒号（C:），其余位置冒号视为 NTFS 备用数据流
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] == L':' && i != 1) {
            return true;
        }
    }

    std::wstring_view::size_type start = 0;
    while (start < path.size()) {
        std::wstring_view::size_type end = start;
        while (end < path.size() && !IsSeparator(path[end])) {
            ++end;
        }
        if (end > start && IsReservedDeviceName(path.substr(start, end - start))) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

UniqueHandle SecureFileGuard::createExclusiveTempFile(const std::wstring& dirPath,
                                                      const std::wstring& prefix,
                                                      const std::wstring& extension,
                                                      std::wstring& outFullPath,
                                                      DWORD* lastWin32Error) {
    outFullPath.clear();
    if (lastWin32Error != nullptr) {
        *lastWin32Error = ERROR_SUCCESS;
    }
    if (isUnsafeOrDevicePath(dirPath)) {
        if (lastWin32Error != nullptr) {
            *lastWin32Error = ERROR_INVALID_NAME;
        }
        return UniqueHandle();
    }
    const std::wstring hex = RandomHex128();
    if (hex.empty()) {
        if (lastWin32Error != nullptr) {
            *lastWin32Error = ERROR_NOT_ENOUGH_MEMORY;
        }
        return UniqueHandle();
    }
    const std::wstring fullPath = JoinPath(dirPath, prefix + L"_" + hex + extension);
    if (isUnsafeOrDevicePath(fullPath)) {
        if (lastWin32Error != nullptr) {
            *lastWin32Error = ERROR_INVALID_NAME;
        }
        return UniqueHandle();
    }

    HANDLE handle = CreateFileW(fullPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (lastWin32Error != nullptr) {
            *lastWin32Error = GetLastError();
        }
        return UniqueHandle();
    }

    UniqueHandle guard(handle);
    if (!IsSingleLinkDiskFile(handle, 0)) {
        if (lastWin32Error != nullptr) {
            *lastWin32Error = ERROR_FILE_INVALID;
        }
        guard.reset();
        DeleteFileW(fullPath.c_str());
        return UniqueHandle();
    }
    outFullPath = fullPath;
    return guard;
}

UniqueHandle SecureFileGuard::openValidatedLocalFile(const std::wstring& filePath,
                                                     std::uint64_t maxAllowedBytes,
                                                     FileShareMode shareMode) {
    if (isUnsafeOrDevicePath(filePath)) {
        return UniqueHandle();
    }
    // 默认仅共享读：拒绝其他进程在校验通过后继续写入（TOCTOU 内容篡改窗口）
    const DWORD shareFlags = shareMode == FileShareMode::AllowConcurrentWriter
                                 ? (FILE_SHARE_READ | FILE_SHARE_WRITE)
                                 : FILE_SHARE_READ;
    HANDLE handle = CreateFileW(filePath.c_str(), GENERIC_READ, shareFlags, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return UniqueHandle();
    }
    UniqueHandle guard(handle);
    if (!IsSingleLinkDiskFile(handle, maxAllowedBytes)) {
        return UniqueHandle();
    }
    return guard;
}

bool SecureFileGuard::validateOutputParentDirectory(const std::wstring& targetOutputFilePath) {
    if (isUnsafeOrDevicePath(targetOutputFilePath)) {
        return false;
    }
    const std::wstring::size_type separator = targetOutputFilePath.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        return false;
    }

    std::wstring parent = targetOutputFilePath.substr(0, separator);
    if (parent.size() == 2 && parent[1] == L':') {
        parent.push_back(L'\\');
    }
    if (parent.empty() || isUnsafeOrDevicePath(parent)) {
        return false;
    }

    UniqueHandle dirHandle(CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!dirHandle.isValid()) {
        return false;
    }

    std::vector<wchar_t> buffer(1024);
    DWORD length = GetFinalPathNameByHandleW(dirHandle.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                                             FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0) {
        return false;
    }
    if (length >= buffer.size()) {
        buffer.resize(static_cast<std::size_t>(length) + 1);
        length = GetFinalPathNameByHandleW(dirHandle.get(), buffer.data(), static_cast<DWORD>(buffer.size()),
                                           FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (length == 0 || length >= buffer.size()) {
            return false;
        }
    }

    std::wstring realPath(buffer.data(), length);
    // 剥离 \\?\ 前缀；若解析结果为 UNC（\\server\share）直接拒绝
    if (realPath.rfind(L"\\\\?\\", 0) == 0) {
        realPath.erase(0, 4);
    }
    if (realPath.rfind(L"\\\\", 0) == 0) {
        return false;
    }

    const wchar_t* const kForbiddenRoots[] = {L"SystemRoot", L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramData"};
    for (const wchar_t* name : kForbiddenRoots) {
        const std::wstring root = GetEnvVar(name);
        if (!root.empty() && EqualsOrChildOf(realPath, root)) {
            return false;
        }
    }
    return true;
}

std::wstring SecureFileGuard::escapeWindowsCommandLineArg(std::wstring_view arg) {
    // 空串、含空白/引号，或以反斜杠结尾时都必须加引号（否则尾随反斜杠会吞并结束引号）
    const bool needsQuote = arg.empty() || arg.find_first_of(L" \t\"") != std::wstring_view::npos ||
                            arg.back() == L'\\';
    if (!needsQuote) {
        return std::wstring(arg);
    }

    std::wstring escaped;
    escaped.reserve(arg.size() + 8);
    escaped.push_back(L'"');
    std::size_t backslashCount = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashCount;
            continue;
        }
        if (ch == L'"') {
            escaped.append(backslashCount * 2 + 1, L'\\');
            escaped.push_back(L'"');
            backslashCount = 0;
            continue;
        }
        escaped.append(backslashCount, L'\\');
        backslashCount = 0;
        escaped.push_back(ch);
    }
    escaped.append(backslashCount * 2, L'\\');
    escaped.push_back(L'"');
    return escaped;
}

// 当前进程用户 SID 字符串：用于私有目录显式授权，避免受限令牌下 Owner Rights 判定失败
std::wstring CurrentUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return std::wstring();
    }
    UniqueHandle tokenGuard(token);
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        return std::wstring();
    }
    std::vector<BYTE> buffer(size);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        return std::wstring();
    }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR sidText = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sidText)) {
        return std::wstring();
    }
    std::wstring result(sidText);
    LocalFree(sidText);
    return result;
}

std::wstring SecureFileGuard::ensurePrivateAppDataSubdir(std::wstring_view subDirName) {
    const std::wstring localAppData = GetEnvVar(L"LOCALAPPDATA");
    if (localAppData.empty() || subDirName.empty()) {
        return std::wstring();
    }
    if (subDirName.find_first_of(L"\\/:*?\"<>|") != std::wstring_view::npos) {
        return std::wstring();
    }

    // 显式授权当前用户 + 系统账户；仅 OW 在受限令牌/沙箱环境下可能拿不到访问权
    const std::wstring userSid = CurrentUserSidString();
    std::wstring sddl = L"D:P(A;OICI;GA;;;SY)";
    if (!userSid.empty()) {
        sddl = L"D:P(A;OICI;GA;;;" + userSid + L")(A;OICI;GA;;;SY)";
    } else {
        sddl = L"D:P(A;OICI;GA;;;OW)(A;OICI;GA;;;SY)";
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor,
                                                              nullptr)) {
        return std::wstring();
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;

    const std::wstring appRoot = JoinPath(localAppData, L"WPSRecorder");
    const std::wstring targetDir = JoinPath(appRoot, subDirName);
    CreateDirectoryW(appRoot.c_str(), &attributes);
    const BOOL created = CreateDirectoryW(targetDir.c_str(), &attributes);
    const DWORD createError = created ? ERROR_SUCCESS : GetLastError();
    LocalFree(descriptor);

    if (!created && createError != ERROR_ALREADY_EXISTS) {
        return std::wstring();
    }
    return targetDir;
}

std::wstring SecureFileGuard::resolveWritableDataDir(const std::wstring& exeDir) {
    // 第一优先级：显式 WPSRECORDER_DATA_DIR（CLI 自动化与单测隔离）；非法路径直接忽略
    const std::wstring overrideDir = GetEnvVar(L"WPSRECORDER_DATA_DIR");
    if (!overrideDir.empty() && !isUnsafeOrDevicePath(overrideDir)) {
        EnsureDirectoryTree(overrideDir);
        return overrideDir;
    }

    // 第二优先级（日常默认）：<exe_dir>\data，真实写探针验证后再启用，绕开 AppData 权限锁
    if (!exeDir.empty() && !isUnsafeOrDevicePath(exeDir)) {
        const std::wstring portableDir = JoinPath(exeDir, L"data");
        if (EnsureDirectoryTree(portableDir) && IsDirectoryWritable(portableDir)) {
            return portableDir;
        }
        DiagnosticLogger::instance().logf(DiagnosticLogger::Level::Warning,
                                          "便携数据目录不可写，尝试回退用户目录：%s",
                                          WideToUtf8(portableDir).c_str());
    }

    // 第三优先级：只读安装目录兜底到 %LOCALAPPDATA%\WPSRecorder_User
    const std::wstring fallbackDir = ensurePrivateAppDataSubdir(L"WPSRecorder_User");
    if (!fallbackDir.empty() && IsDirectoryWritable(fallbackDir)) {
        DiagnosticLogger::instance().logf(DiagnosticLogger::Level::Warning,
                                          "已回退到用户可写数据目录：%s", WideToUtf8(fallbackDir).c_str());
        return fallbackDir;
    }
    DiagnosticLogger::instance().log(DiagnosticLogger::Level::Error,
                                     "便携数据目录解析失败：exe 目录与用户回退目录均不可写");
    return std::wstring();
}

}  // namespace wpsrecorder::common
