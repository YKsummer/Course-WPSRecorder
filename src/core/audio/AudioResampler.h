#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct SwrContext;

namespace wpsrecorder::core {

// 入口标准化重采样器（M2-S1）：封装 libswresample，把 WASAPI 设备原生混音格式
// （44.1k/96k、单声道/5.1、Float32/Int16）统一转换为 48kHz / Stereo / 交错 Float32，
// 与 MediaEncoderMuxer 的音频入口格式严格一致。
class AudioResampler {
public:
    AudioResampler() = default;
    ~AudioResampler();

    AudioResampler(const AudioResampler&) = delete;
    AudioResampler& operator=(const AudioResampler&) = delete;

    // inputBitsPerSample 为 WAVEFORMATEX.wBitsPerSample；inputChannelMask 为 0 时按声道数取默认布局
    bool init(int inputSampleRate, int inputChannels, int inputBitsPerSample, std::uint32_t inputChannelMask,
              bool inputIsFloat, int targetSampleRate, int targetChannels);

    // 输入交错原始 PCM，返回输出帧数（每帧 targetChannels 个 float）；out 容量不足时自动扩容
    std::size_t convert(const std::uint8_t* input, std::size_t inputFrames, std::vector<float>& out);

    // 丢弃 SwrContext 内部残留样本（暂停/恢复时清旧音）
    void reset();

    void release();

    bool isReady() const { return m_context != nullptr; }
    int inputSampleRate() const { return m_inputSampleRate; }
    int inputChannels() const { return m_inputChannels; }
    const std::string& lastError() const { return m_lastError; }

private:
    SwrContext* m_context = nullptr;
    int m_inputSampleRate = 0;
    int m_inputChannels = 0;
    int m_targetSampleRate = 0;
    int m_targetChannels = 0;
    std::string m_lastError;
};

}  // namespace wpsrecorder::core
