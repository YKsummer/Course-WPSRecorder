#include "audio/TestAudioSources.h"

#include <algorithm>
#include <cmath>

namespace wpsrecorder::core {
namespace {

constexpr int kChunkFrames = 480;  // 10 ms @ 48 kHz

constexpr double kTwoPi = 6.283185307179586476925286766559;

}  // namespace

bool SilentAudioSource::initialize(int sampleRate, int channels) {
    if (sampleRate <= 0 || channels <= 0) {
        return false;
    }
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_buffer.assign(static_cast<std::size_t>(kChunkFrames) * static_cast<std::size_t>(channels), 0.0f);
    m_ptsMs = 0;
    return true;
}

bool SilentAudioSource::start() {
    m_running = !m_buffer.empty();
    return m_running;
}

void SilentAudioSource::stop() {
    m_running = false;
}

bool SilentAudioSource::readChunk(AudioChunk& outChunk, int timeoutMs) {
    (void)timeoutMs;
    if (!m_running) {
        return false;
    }
    outChunk.interleavedPcm = m_buffer.data();
    outChunk.numFrames = kChunkFrames;
    outChunk.sampleRate = m_sampleRate;
    outChunk.channels = m_channels;
    outChunk.ptsMs = m_ptsMs;
    m_ptsMs += static_cast<std::int64_t>(kChunkFrames) * 1000 / m_sampleRate;
    return true;
}

bool TestToneAudioSource::initialize(int sampleRate, int channels) {
    if (sampleRate <= 0 || channels <= 0) {
        return false;
    }
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_buffer.assign(static_cast<std::size_t>(kChunkFrames) * static_cast<std::size_t>(channels), 0.0f);
    m_phase = 0.0;
    m_ptsMs = 0;
    return true;
}

bool TestToneAudioSource::start() {
    m_running = !m_buffer.empty();
    return m_running;
}

void TestToneAudioSource::stop() {
    m_running = false;
}

bool TestToneAudioSource::readChunk(AudioChunk& outChunk, int timeoutMs) {
    (void)timeoutMs;
    if (!m_running) {
        return false;
    }
    const double phaseStep = kTwoPi * m_frequencyHz / static_cast<double>(m_sampleRate);
    for (int frame = 0; frame < kChunkFrames; ++frame) {
        const auto sample = static_cast<float>(std::sin(m_phase) * 0.3);
        for (int channel = 0; channel < m_channels; ++channel) {
            m_buffer[static_cast<std::size_t>(frame) * static_cast<std::size_t>(m_channels) +
                     static_cast<std::size_t>(channel)] = sample;
        }
        m_phase += phaseStep;
        if (m_phase >= kTwoPi) {
            m_phase -= kTwoPi;
        }
    }
    outChunk.interleavedPcm = m_buffer.data();
    outChunk.numFrames = kChunkFrames;
    outChunk.sampleRate = m_sampleRate;
    outChunk.channels = m_channels;
    outChunk.ptsMs = m_ptsMs;
    m_ptsMs += static_cast<std::int64_t>(kChunkFrames) * 1000 / m_sampleRate;
    return true;
}

}  // namespace wpsrecorder::core
