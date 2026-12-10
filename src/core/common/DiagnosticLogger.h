#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace wpsrecorder::common {

// 无锁环形异步诊断日志器（T-COM-005）：
// 热路径仅做固定槽位拷贝与序列号发布，不分配堆内存、不做文件 I/O；
// 单个后台低优先级线程批量刷盘，退出前可强制清空队列保证零丢失。
class DiagnosticLogger {
public:
    enum class Level : std::uint8_t { Debug = 0, Info = 1, Warning = 2, Error = 3 };

    static DiagnosticLogger& instance();

    // logDirOverride 为空时落盘至 %LOCALAPPDATA%/WPSRecorder/logs 目录
    bool start(const std::wstring& logDirOverride = std::wstring());
    void log(Level level, const char* message) noexcept;
    void logf(Level level, const char* format, ...) noexcept;
    void flushAndShutdown();

    const std::wstring& logFilePath() const { return m_logPath; }

    DiagnosticLogger(const DiagnosticLogger&) = delete;
    DiagnosticLogger& operator=(const DiagnosticLogger&) = delete;

private:
    static constexpr std::size_t kCapacity = 128;
    static constexpr std::size_t kTextSize = 240;

    struct Slot {
        std::atomic<std::uint64_t> sequence{0};
        std::uint64_t timestampMs = 0;
        Level level = Level::Info;
        char text[kTextSize] = {};
    };

    DiagnosticLogger() = default;
    ~DiagnosticLogger();

    void writerLoop();
    bool drainOnce();
    void flushBuffer();
    void purgeExpiredLogs(const std::wstring& logDir) const;

    std::unique_ptr<Slot[]> m_slots;
    std::atomic<std::uint64_t> m_writeSequence{0};
    std::atomic<std::uint64_t> m_readSequence{0};
    std::atomic<bool> m_running{false};
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCondition;
    std::thread m_writerThread;
    HANDLE m_file = nullptr;
    std::string m_buffer;
    std::wstring m_logPath;
};

}  // namespace wpsrecorder::common
