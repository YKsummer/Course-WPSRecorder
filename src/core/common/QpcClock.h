#pragma once

#include <cstdint>

namespace wpsrecorder::common {

// 基于 QPC 的高精度录制时钟：暂停期间严格冻结，支持幂等 pause/resume（T-COM-003）
class QpcClock {
public:
    enum class State { Stopped, Running, Paused };

    QpcClock() = default;

    void start();
    void pause();
    void resume();
    void reset();

    std::int64_t elapsedUs() const;
    std::int64_t elapsedMs() const;
    State state() const { return m_state; }

private:
    static std::int64_t frequency();
    static std::int64_t nowTicks();

    std::int64_t m_startTicks = 0;
    std::int64_t m_pauseStartTicks = 0;
    std::int64_t m_accumulatedPausedTicks = 0;
    State m_state = State::Stopped;
};

}  // namespace wpsrecorder::common
