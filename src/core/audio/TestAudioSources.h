#pragma once

#include <cstdint>
#include <vector>

#include "audio/IAudioSource.h"

namespace wpsrecorder::core {

// 静音音频源：输出全 0 的 48kHz 立体声交错 Float32 PCM
class SilentAudioSource final : public IAudioSource {
public:
    bool initialize(int sampleRate, int channels) override;
    bool start() override;
    void stop() override;
    bool readChunk(AudioChunk& outChunk, int timeoutMs) override;

    int sampleRate() const override { return m_sampleRate; }
    int channels() const override { return m_channels; }

private:
    std::vector<float> m_buffer;
    int m_sampleRate = 48000;
    int m_channels = 2;
    std::int64_t m_ptsMs = 0;
    bool m_running = false;
};

// 测试音源：标准正弦波（默认 440 Hz），用于 WAV 与含音轨视频验证
class TestToneAudioSource final : public IAudioSource {
public:
    void setFrequency(double frequencyHz) { m_frequencyHz = frequencyHz; }

    bool initialize(int sampleRate, int channels) override;
    bool start() override;
    void stop() override;
    bool readChunk(AudioChunk& outChunk, int timeoutMs) override;

    int sampleRate() const override { return m_sampleRate; }
    int channels() const override { return m_channels; }

private:
    std::vector<float> m_buffer;
    int m_sampleRate = 48000;
    int m_channels = 2;
    double m_frequencyHz = 440.0;
    double m_phase = 0.0;
    std::int64_t m_ptsMs = 0;
    bool m_running = false;
};

}  // namespace wpsrecorder::core
