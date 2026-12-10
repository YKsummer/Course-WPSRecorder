#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace wpsrecorder::common {

// RAII 句柄封装：区分 INVALID_HANDLE_VALUE 与 nullptr，析构自动 CloseHandle
class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) : m_handle(handle) {}
    ~UniqueHandle();

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept;
    UniqueHandle& operator=(UniqueHandle&& other) noexcept;

    HANDLE get() const { return m_handle; }
    bool isValid() const { return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE; }
    void reset(HANDLE handle = nullptr);
    HANDLE release();

private:
    HANDLE m_handle = nullptr;
};

// 只读校验打开时的共享策略：默认拒绝其他进程并发写，封堵校验后被篡改的 TOCTOU 窗口
enum class FileShareMode {
    ReadOnlyStrict,        // FILE_SHARE_READ：仅允许其他读者并存
    AllowConcurrentWriter  // FILE_SHARE_READ | FILE_SHARE_WRITE：显式为日志/只读监控等场景放宽
};

// 句柄级无竞态文件安全原语（T-SEC-004 ~ T-SEC-009、T-SEC-017）
class SecureFileGuard {
public:
    // 前置黑名单：UNC / 设备命名空间 / 扩展前缀 / DOS 保留设备名 / NTFS 备用数据流冒号
    static bool isUnsafeOrDevicePath(std::wstring_view path);

    // 独占创建随机命名文件：CREATE_NEW + FILE_FLAG_OPEN_REPARSE_POINT + nNumberOfLinks==1 断言；
    // 失败原因可通过 lastWin32Error 回传（0 表示无错误），便于调用方日志秒级定位
    static UniqueHandle createExclusiveTempFile(const std::wstring& dirPath,
                                               const std::wstring& prefix,
                                               const std::wstring& extension,
                                               std::wstring& outFullPath,
                                               DWORD* lastWin32Error = nullptr);

    // 打开已存在本地文件：重解析点不跟随、单硬链接、大小不超过 maxAllowedBytes（0 表示不限制）；
    // 默认 ReadOnlyStrict，调用方确需与写入方并存时显式传 AllowConcurrentWriter
    static UniqueHandle openValidatedLocalFile(const std::wstring& filePath,
                                               std::uint64_t maxAllowedBytes,
                                               FileShareMode shareMode = FileShareMode::ReadOnlyStrict);

    // 输出文件父目录规范化：解析 Junction / Symlink 真实路径并拒绝系统目录树
    static bool validateOutputParentDirectory(const std::wstring& targetOutputFilePath);

    // 按 MSVC _wargv 解析规则转义命令行参数，防止尾随反斜杠吞并结束引号
    static std::wstring escapeWindowsCommandLineArg(std::wstring_view arg);

    // 在 %LOCALAPPDATA%\WPSRecorder\<subDirName> 下创建用户独占 ACL 私有目录
    static std::wstring ensurePrivateAppDataSubdir(std::wstring_view subDirName);

    // 便携数据目录解析：优先级 WPSRECORDER_DATA_DIR 环境变量 → <exe_dir>\data（真实探针验证可写）
    // → %LOCALAPPDATA%\WPSRecorder_User 只读安装目录兜底；全部失败返回空串
    static std::wstring resolveWritableDataDir(const std::wstring& exeDir);

private:
    SecureFileGuard() = delete;
};

}  // namespace wpsrecorder::common
