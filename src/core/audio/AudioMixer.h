#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>

namespace wpsrecorder::core {

// 双路混音器（M2-S2）：系统声 + 麦克风，纯原子目标增益/静音，热路径零锁零分配。
// 目标增益按 5ms（48kHz 立体声约 480 个交错样本）线性斜坡逼近，拖滑块/切静音无阶跃爆音；
// 输出经 C1 连续软限幅：膝点 0.85 内完全线性，超出部分 tanh 平滑压缩至 [-1.0, 1.0]。
class AudioMixer {
public:
    static constexpr float kEquivalentKnee = 0.85f;
    static constexpr std::size_t kRampSamples = 480;  // 约 5ms @48k 立体声

    void setSystemGain(float linearGain) {
        m_systemGain.store(std::max(0.0f, linearGain), std::memory_order_relaxed);
    }

    void setMicGain(float linearGain) {
        m_micGain.store(std::max(0.0f, linearGain), std::memory_order_relaxed);
    }

    void setSystemMuted(bool muted) { m_systemMuted.store(muted, std::memory_order_relaxed); }
    void setMicMuted(bool muted) { m_micMuted.store(muted, std::memory_order_relaxed); }

    float systemGain() const { return m_systemGain.load(std::memory_order_relaxed); }
    float micGain() const { return m_micGain.load(std::memory_order_relaxed); }
    bool systemMuted() const { return m_systemMuted.load(std::memory_order_relaxed); }
    bool micMuted() const { return m_micMuted.load(std::memory_order_relaxed); }

    // 立即对齐到当前目标增益（录制启动时调用，避免从上一次会话的斜坡中途开始）
    void resetSmoothing() {
        m_currentSystemGain = targetSystemGain();
        m_currentMicGain = targetMicGain();
    }

    static float softClip(float sample) {
        constexpr float knee = kEquivalentKnee;
        constexpr float headroom = 1.0f - knee;
        if (sample > knee) {
            return knee + headroom * std::tanh((sample - knee) / headroom);
        }
        if (sample < -knee) {
            return -knee + headroom * std::tanh((sample + knee) / headroom);
        }
        return sample;
    }

    // 原地混音：sysBuf / micBuf 允许为空；floatCount 为交错浮点样本数
    void mix(const float* sysBuf, const float* micBuf, float* outBuf, std::size_t floatCount) {
        const float targetSystem = targetSystemGain();
        const float targetMic = targetMicGain();
        const std::size_t rampSamples = std::min(kRampSamples, floatCount);
        const float stepSystem =
            (targetSystem - m_currentSystemGain) / static_cast<float>(std::max<std::size_t>(1, rampSamples));
        const float stepMic =
            (targetMic - m_currentMicGain) / static_cast<float>(std::max<std::size_t>(1, rampSamples));

        for (std::size_t index = 0; index < floatCount; ++index) {
            m_currentSystemGain = approach(m_currentSystemGain, targetSystem, stepSystem);
            m_currentMicGain = approach(m_currentMicGain, targetMic, stepMic);
            float sample = 0.0f;
            if (sysBuf != nullptr && m_currentSystemGain > 0.0f) {
                sample += sysBuf[index] * m_currentSystemGain;
            }
            if (micBuf != nullptr && m_currentMicGain > 0.0f) {
                sample += micBuf[index] * m_currentMicGain;
            }
            outBuf[index] = softClip(sample);
        }
    }

    // 仅供诊断/测试读取当前斜坡值
    float currentSystemGain() const { return m_currentSystemGain; }
    float currentMicGain() const { return m_currentMicGain; }

private:
    float targetSystemGain() const {
        return m_systemMuted.load(std::memory_order_relaxed) ? 0.0f
                                                             : m_systemGain.load(std::memory_order_relaxed);
    }

    float targetMicGain() const {
        return m_micMuted.load(std::memory_order_relaxed) ? 0.0f : m_micGain.load(std::memory_order_relaxed);
    }

    static float approach(float current, float target, float step) {
        if (step > 0.0f) {
            return std::min(current + step, target);
        }
        if (step < 0.0f) {
            return std::max(current + step, target);
        }
        return target;
    }

    std::atomic<float> m_systemGain{1.0f};
    std::atomic<float> m_micGain{1.0f};
    std::atomic<bool> m_systemMuted{false};
    std::atomic<bool> m_micMuted{false};
    float m_currentSystemGain = 1.0f;
    float m_currentMicGain = 1.0f;
};

}  // namespace wpsrecorder::core
