#include "common/QpcClock.h"

#include <windows.h>

namespace wpsrecorder::common {

std::int64_t QpcClock::frequency() {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return static_cast<std::int64_t>(value.QuadPart);
}

std::int64_t QpcClock::nowTicks() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<std::int64_t>(value.QuadPart);
}

void QpcClock::start() {
    reset();
    m_startTicks = nowTicks();
    m_state = State::Running;
}

void QpcClock::pause() {
    if (m_state != State::Running) {
        return;  // 幂等：停止态或已暂停态重复调用不改变计时
    }
    m_pauseStartTicks = nowTicks();
    m_state = State::Paused;
}

void QpcClock::resume() {
    if (m_state != State::Paused) {
        return;  // 幂等：运行态或停止态调用不重复累加暂停区间
    }
    m_accumulatedPausedTicks += nowTicks() - m_pauseStartTicks;
    m_pauseStartTicks = 0;
    m_state = State::Running;
}

void QpcClock::reset() {
    m_startTicks = 0;
    m_pauseStartTicks = 0;
    m_accumulatedPausedTicks = 0;
    m_state = State::Stopped;
}

std::int64_t QpcClock::elapsedUs() const {
    if (m_state == State::Stopped) {
        return 0;
    }
    const std::int64_t frequencyValue = frequency();
    if (frequencyValue <= 0) {
        return 0;
    }
    const std::int64_t endTicks = (m_state == State::Paused) ? m_pauseStartTicks : nowTicks();
    const std::int64_t activeTicks = endTicks - m_startTicks - m_accumulatedPausedTicks;
    if (activeTicks <= 0) {
        return 0;
    }
    return (activeTicks * 1000000) / frequencyValue;
}

std::int64_t QpcClock::elapsedMs() const {
    return elapsedUs() / 1000;
}

}  // namespace wpsrecorder::common
