#include "common/DiagnosticLogger.h"

#include "common/SecureFileGuard.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

namespace wpsrecorder::common {
namespace {

constexpr std::size_t kBufferFlushBytes = 16 * 1024;
constexpr std::uint64_t kNotifyBacklog = 64;
constexpr int kLogRetentionDays = 7;

const char* LevelName(DiagnosticLogger::Level level) {
    switch (level) {
        case DiagnosticLogger::Level::Debug:
            return "DEBUG";
        case DiagnosticLogger::Level::Info:
            return "INFO";
        case DiagnosticLogger::Level::Warning:
            return "WARN";
        case DiagnosticLogger::Level::Error:
            return "ERROR";
    }
    return "INFO";
}

}  // namespace

DiagnosticLogger& DiagnosticLogger::instance() {
    static DiagnosticLogger logger;
    return logger;
}

DiagnosticLogger::~DiagnosticLogger() {
    flushAndShutdown();
}

bool DiagnosticLogger::start(const std::wstring& logDirOverride) {
    if (m_running.load(std::memory_order_acquire)) {
        return true;
    }

    std::wstring logDir = logDirOverride;
    if (logDir.empty()) {
        logDir = SecureFileGuard::ensurePrivateAppDataSubdir(L"logs");
    }
    if (logDir.empty()) {
        return false;
    }

    std::wstring logPath;
    UniqueHandle file = SecureFileGuard::createExclusiveTempFile(logDir, L"wpsrecorder", L".log", logPath);
    if (!file.isValid()) {
        return false;
    }

    m_slots = std::make_unique<Slot[]>(kCapacity);
    m_writeSequence.store(0, std::memory_order_release);
    m_readSequence.store(0, std::memory_order_release);
    m_file = file.release();
    m_logPath = logPath;
    m_buffer.clear();
    m_buffer.reserve(kBufferFlushBytes * 2);

    purgeExpiredLogs(logDir);

    m_running.store(true, std::memory_order_release);
    m_writerThread = std::thread(&DiagnosticLogger::writerLoop, this);
    return true;
}

void DiagnosticLogger::log(Level level, const char* message) noexcept {
    if (message == nullptr || m_slots == nullptr || !m_running.load(std::memory_order_acquire)) {
        return;
    }

    const std::uint64_t sequence = m_writeSequence.fetch_add(1, std::memory_order_acq_rel);
    // 背压：环形队列写满时让出时间片等待刷盘线程推进读指针，保证零丢失
    while (m_running.load(std::memory_order_acquire) &&
           sequence - m_readSequence.load(std::memory_order_acquire) >= kCapacity) {
        std::this_thread::yield();
    }

    Slot& slot = m_slots[sequence % kCapacity];
    slot.timestampMs = GetTickCount64();
    slot.level = level;
    std::size_t length = std::strlen(message);
    if (length >= kTextSize) {
        length = kTextSize - 1;
    }
    std::memcpy(slot.text, message, length);
    slot.text[length] = '\0';
    slot.sequence.store(sequence + 1, std::memory_order_release);

    const std::uint64_t pending = (sequence + 1) - m_readSequence.load(std::memory_order_acquire);
    // 仅在队列由空变非空或积压达到 64 条时唤醒刷盘线程，避免每条日志都抢锁
    if (pending == 1 || pending >= kNotifyBacklog) {
        std::lock_guard<std::mutex> lock(m_wakeMutex);
        m_wakeCondition.notify_one();
    }
}

void DiagnosticLogger::logf(Level level, const char* format, ...) noexcept {
    if (format == nullptr) {
        return;
    }
    char buffer[kTextSize] = {};
    va_list arguments;
    va_start(arguments, format);
    const int written = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (written <= 0) {
        return;
    }
    log(level, buffer);
}

void DiagnosticLogger::flushAndShutdown() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_wakeMutex);
        m_wakeCondition.notify_all();
    }
    if (m_writerThread.joinable()) {
        m_writerThread.join();
    }

    while (drainOnce()) {
    }
    flushBuffer();

    if (m_file != nullptr) {
        CloseHandle(m_file);
        m_file = nullptr;
    }
    m_slots.reset();
}

void DiagnosticLogger::writerLoop() {
    std::unique_lock<std::mutex> lock(m_wakeMutex);
    while (m_running.load(std::memory_order_acquire)) {
        // 无日志时彻底挂起，消除 20ms 定时唤醒带来的待机 CPU 占用与上下文切换
        m_wakeCondition.wait(lock, [this]() {
            return !m_running.load(std::memory_order_acquire) ||
                   m_writeSequence.load(std::memory_order_acquire) >
                       m_readSequence.load(std::memory_order_acquire);
        });
        lock.unlock();
        drainOnce();
        lock.lock();
    }
    lock.unlock();

    while (drainOnce()) {
    }
    flushBuffer();
}

bool DiagnosticLogger::drainOnce() {
    bool wroteAny = false;
    while (true) {
        const std::uint64_t sequence = m_readSequence.load(std::memory_order_acquire);
        if (sequence >= m_writeSequence.load(std::memory_order_acquire)) {
            break;
        }
        Slot& slot = m_slots[sequence % kCapacity];
        if (slot.sequence.load(std::memory_order_acquire) != sequence + 1) {
            break;  // 该槽位尚未被生产者发布
        }

        char prefix[64] = {};
        const int prefixLength = std::snprintf(prefix, sizeof(prefix), "[%llu][%s] ",
                                              static_cast<unsigned long long>(slot.timestampMs),
                                              LevelName(slot.level));
        if (prefixLength > 0) {
            m_buffer.append(prefix, static_cast<std::size_t>(prefixLength));
        }
        m_buffer.append(slot.text);
        m_buffer.push_back('\n');
        m_readSequence.store(sequence + 1, std::memory_order_release);
        wroteAny = true;

        if (m_buffer.size() >= kBufferFlushBytes) {
            flushBuffer();
        }
    }
    return wroteAny;
}

void DiagnosticLogger::flushBuffer() {
    if (m_file == nullptr || m_buffer.empty()) {
        return;
    }
    DWORD written = 0;
    const DWORD length = static_cast<DWORD>(m_buffer.size());
    WriteFile(m_file, m_buffer.data(), length, &written, nullptr);
    m_buffer.clear();
}

void DiagnosticLogger::purgeExpiredLogs(const std::wstring& logDir) const {
    std::error_code error;
    const auto now = std::filesystem::file_time_type::clock::now();
    const auto retention = std::chrono::hours(24 * kLogRetentionDays);
    for (const auto& entry : std::filesystem::directory_iterator(logDir, error)) {
        if (error) {
            break;
        }
        if (!entry.is_regular_file(error)) {
            continue;
        }
        if (entry.path().extension() != L".log") {
            continue;
        }
        const auto lastWrite = entry.last_write_time(error);
        if (error || now - lastWrite <= retention) {
            continue;
        }
        std::filesystem::remove(entry.path(), error);
        error.clear();
    }
}

}  // namespace wpsrecorder::common
