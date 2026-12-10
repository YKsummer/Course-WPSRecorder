#pragma once

#include <windows.h>

#include <memory>
#include <utility>

namespace wpsrecorder::common {

// 基于 Win32 SRWLOCK 的无锁不可变快照容器（T-COM-004）：
// 读路径：仅持共享锁拷贝 shared_ptr 局部引用，随后完全无锁遍历；
// 写路径：仅在独占临界区内做一次指针交接，旧快照的析构发生在临界区之外
template <typename T>
class SrwImmutableSnapshot {
public:
    SrwImmutableSnapshot() { InitializeSRWLock(&m_lock); }
    ~SrwImmutableSnapshot() = default;

    SrwImmutableSnapshot(const SrwImmutableSnapshot&) = delete;
    SrwImmutableSnapshot& operator=(const SrwImmutableSnapshot&) = delete;

    std::shared_ptr<const T> loadShared() const {
        AcquireSRWLockShared(&m_lock);
        std::shared_ptr<const T> snapshot = m_snapshot;
        ReleaseSRWLockShared(&m_lock);
        return snapshot;
    }

    void store(std::shared_ptr<const T> next) {
        std::shared_ptr<const T> previous;  // 在临界区内仅交换，析构延后到临界区外
        AcquireSRWLockExclusive(&m_lock);
        previous = std::move(m_snapshot);
        m_snapshot = std::move(next);
        ReleaseSRWLockExclusive(&m_lock);
    }

private:
    mutable SRWLOCK m_lock;
    std::shared_ptr<const T> m_snapshot;
};

}  // namespace wpsrecorder::common
