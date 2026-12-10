#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "audio/PcmRingBuffer.h"

namespace wpsrecorder::core {

// 抖动缓冲消费策略（M2-S2）：吸收 WASAPI 共享模式调度抖动、防止长时间录制水位堆积。
// 50ms 安全垫层 + 5ms 淡出/淡入 + 连续欠载自动重新预缓冲，消除开录/静音恢复/拖进度条时的贴底切丝声。
// 全部状态与计算在预分配缓冲内完成，热路径零堆分配、零锁。
class JitterBufferReader {
public:
    static constexpr int kPrimingTimeoutMs = 60;   // 预缓冲最长等待
    static constexpr int kReprimeUnderruns = 3;    // 连续欠载阈值：达到后重新攒垫层

    JitterBufferReader(PcmRingBuffer& ring, int sampleRate, int channels) : m_ring(ring) {
        configure(sampleRate, channels);
    }

    // 按实际录制采样率重算 30ms 垫层/350ms 高水位/80ms 回落/5ms 淡变，44.1kHz 与 48kHz 均按真实时长生效
    void configure(int sampleRate, int channels = 2) {
        m_sampleRate = (sampleRate > 0) ? sampleRate : 48000;
        m_channels = (channels > 0) ? channels : 2;
        m_prebufferFloats = framesToFloats(m_sampleRate * 30 / 1000);
        m_highWaterFloats = framesToFloats(m_sampleRate * 350 / 1000);
        m_lowWaterFloats = framesToFloats(m_sampleRate * 80 / 1000);
        m_fadeFrames = std::max(1, m_sampleRate * 5 / 1000);
    }

    // 进入预缓冲态：录制启动、暂停恢复、热插拔重建后调用
    void markPriming() {
        m_priming.store(true, std::memory_order_release);
        m_primingStartNs.store(0, std::memory_order_release);
        m_fadeInFrames.store(0, std::memory_order_release);
        m_consecutiveUnderruns.store(0, std::memory_order_release);
    }

    void reset() {
        markPriming();
        m_lastTrimmedFloats.store(0, std::memory_order_release);
    }

    // 高水位裁剪：仅在单轮视频帧突发消费全部结束后由引擎调用，避免“边拉边砍”挖出静音洞。
    // 超过 350ms 时丢弃最旧数据回落到 80ms，并让下一次读取前 240 帧（5ms）淡入。
    void trimExcessIfNeeded() {
        const std::size_t available = m_ring.availableRead();
        if (available > m_highWaterFloats) {
            const std::size_t drop = available - m_lowWaterFloats;
            m_ring.discardFront(drop);
            m_lastTrimmedFloats.store(drop, std::memory_order_relaxed);
            m_fadeInFrames.store(m_fadeFrames, std::memory_order_release);
        } else {
            m_lastTrimmedFloats.store(0, std::memory_order_relaxed);
        }
    }

    // 拉取 frames 帧；预缓冲未满且未超时则输出整块静音且不消费数据
    std::size_t read(float* out, int frames) {
        if (out == nullptr || frames <= 0 || m_channels <= 0) {
            return 0;
        }
        const std::size_t floatCount = static_cast<std::size_t>(frames) * static_cast<std::size_t>(m_channels);
        if (m_priming.load(std::memory_order_acquire)) {
            if (m_ring.availableRead() < m_prebufferFloats) {
                const std::int64_t now = steadyNowNs();
                std::int64_t start = m_primingStartNs.load(std::memory_order_relaxed);
                if (start == 0) {
                    m_primingStartNs.store(now, std::memory_order_relaxed);
                    start = now;
                }
                if (now - start < static_cast<std::int64_t>(kPrimingTimeoutMs) * 1000000) {
                    std::memset(out, 0, floatCount * sizeof(float));
                    return 0;
                }
            }
            m_priming.store(false, std::memory_order_release);
            m_fadeInFrames.store(m_fadeFrames, std::memory_order_relaxed);
            m_primingStartNs.store(0, std::memory_order_relaxed);
        }

        // 高水位裁剪已剥离到 trimExcessIfNeeded()：由引擎在一轮突发消费结束后统一执行，
        // 避免边拉边砍导致拉取后半段被抽干形成静音洞
        const std::size_t readFloats = m_ring.readOrPadSilence(out, floatCount);
        const int readFrames = static_cast<int>(readFloats / static_cast<std::size_t>(m_channels));
        if (readFrames < frames) {
            // 欠载：有效尾部淡出；连续 3 次欠载则重新攒 50ms 垫层，避免贴底反复切丝
            applyFadeOut(out, readFrames);
            m_fadeInFrames.store(m_fadeFrames, std::memory_order_relaxed);
            const int underruns = m_consecutiveUnderruns.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (underruns >= kReprimeUnderruns) {
                markPriming();
            }
        } else {
            m_consecutiveUnderruns.store(0, std::memory_order_relaxed);
            const int fadeInRemaining = m_fadeInFrames.load(std::memory_order_relaxed);
            if (fadeInRemaining > 0) {
                const int faded = std::min(fadeInRemaining, frames);
                applyFadeIn(out, faded);
                m_fadeInFrames.store(fadeInRemaining - faded, std::memory_order_relaxed);
            }
        }
        return readFloats;
    }

    bool priming() const { return m_priming.load(std::memory_order_acquire); }

    std::size_t lastTrimmedFloats() const { return m_lastTrimmedFloats.load(std::memory_order_acquire); }

private:
    static std::int64_t steadyNowNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    std::size_t framesToFloats(int frames) const {
        if (frames <= 0) {
            return 0;
        }
        return static_cast<std::size_t>(frames) * static_cast<std::size_t>(m_channels);
    }

    void applyFadeOut(float* out, int validFrames) const {
        const int faded = std::min(validFrames, m_fadeFrames);
        if (faded <= 0) {
            return;
        }
        for (int index = 0; index < faded; ++index) {
            const int frame = validFrames - faded + index;
            const float gain = static_cast<float>(faded - 1 - index) / static_cast<float>(faded);
            for (int channel = 0; channel < m_channels; ++channel) {
                out[static_cast<std::size_t>(frame) * static_cast<std::size_t>(m_channels) +
                    static_cast<std::size_t>(channel)] *= gain;
            }
        }
    }

    void applyFadeIn(float* out, int frames) const {
        if (frames <= 0) {
            return;
        }
        for (int index = 0; index < frames; ++index) {
            const float gain = static_cast<float>(index + 1) / static_cast<float>(frames);
            for (int channel = 0; channel < m_channels; ++channel) {
                out[static_cast<std::size_t>(index) * static_cast<std::size_t>(m_channels) +
                    static_cast<std::size_t>(channel)] *= gain;
            }
        }
    }

    PcmRingBuffer& m_ring;
    int m_sampleRate = 48000;
    int m_channels = 2;
    std::size_t m_prebufferFloats = 0;
    std::size_t m_highWaterFloats = 0;
    std::size_t m_lowWaterFloats = 0;
    int m_fadeFrames = 240;  // 5ms 帧数，随采样率在 configure() 中重算
    std::atomic<bool> m_priming{true};
    std::atomic<std::int64_t> m_primingStartNs{0};
    std::atomic<int> m_fadeInFrames{0};
    std::atomic<int> m_consecutiveUnderruns{0};
    std::atomic<std::size_t> m_lastTrimmedFloats{0};
};

}  // namespace wpsrecorder::core
