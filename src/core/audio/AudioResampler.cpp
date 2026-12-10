#include "audio/AudioResampler.h"

#include <algorithm>
#include <cstdio>

// FFmpeg 定制头内部 inline 辅助函数在 MSVC /W4 下会触发 C4244；仅在包含期间抑制
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace wpsrecorder::core {
namespace {

int countChannelMaskBits(std::uint32_t mask) {
    int bits = 0;
    while (mask != 0) {
        bits += static_cast<int>(mask & 1u);
        mask >>= 1u;
    }
    return bits;
}

// WAVEFORMATEX 原生格式映射为 FFmpeg 采样格式；不支持的组合返回 AV_SAMPLE_FMT_NONE
AVSampleFormat sampleFormatFromWaveFormat(int bitsPerSample, bool isFloat) {
    if (isFloat) {
        if (bitsPerSample == 64) {
            return AV_SAMPLE_FMT_DBL;
        }
        return AV_SAMPLE_FMT_FLT;
    }
    switch (bitsPerSample) {
        case 8:
            return AV_SAMPLE_FMT_U8;
        case 16:
            return AV_SAMPLE_FMT_S16;
        case 32:
            return AV_SAMPLE_FMT_S32;
        default:
            return AV_SAMPLE_FMT_NONE;
    }
}

}  // namespace

AudioResampler::~AudioResampler() { release(); }

bool AudioResampler::init(int inputSampleRate, int inputChannels, int inputBitsPerSample,
                          std::uint32_t inputChannelMask, bool inputIsFloat, int targetSampleRate,
                          int targetChannels) {
    release();
    m_lastError.clear();
    m_inputSampleRate = inputSampleRate;
    m_inputChannels = inputChannels;
    m_targetSampleRate = targetSampleRate;
    m_targetChannels = targetChannels;
    if (inputSampleRate <= 0 || inputChannels <= 0 || targetSampleRate <= 0 || targetChannels <= 0) {
        m_lastError = "AudioResampler: 采样率或声道数非法";
        return false;
    }
    const AVSampleFormat inputFormat = sampleFormatFromWaveFormat(inputBitsPerSample, inputIsFloat);
    if (inputFormat == AV_SAMPLE_FMT_NONE) {
        m_lastError = "AudioResampler: 不支持 24-bit 打包 PCM（共享模式应为 32-bit Float/Int）";
        return false;
    }

    AVChannelLayout inputLayout = {};
    if (inputChannelMask != 0 && countChannelMaskBits(inputChannelMask) == inputChannels) {
        av_channel_layout_from_mask(&inputLayout, inputChannelMask);
    } else {
        av_channel_layout_default(&inputLayout, inputChannels);
    }
    AVChannelLayout outputLayout = {};
    av_channel_layout_default(&outputLayout, targetChannels);

    const int allocResult = swr_alloc_set_opts2(&m_context, &outputLayout, AV_SAMPLE_FMT_FLT, targetSampleRate,
                                                &inputLayout, inputFormat, inputSampleRate, 0, nullptr);
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    if (allocResult < 0 || m_context == nullptr) {
        m_context = nullptr;
        m_lastError = "AudioResampler: swr_alloc_set_opts2 失败";
        return false;
    }
    const int initResult = swr_init(m_context);
    if (initResult < 0) {
        swr_free(&m_context);
        m_lastError = "AudioResampler: swr_init 失败";
        return false;
    }
    return true;
}

std::size_t AudioResampler::convert(const std::uint8_t* input, std::size_t inputFrames, std::vector<float>& out) {
    if (m_context == nullptr || input == nullptr || inputFrames == 0) {
        return 0;
    }
    const std::int64_t delay = swr_get_delay(m_context, m_inputSampleRate);
    const int outCapacity = static_cast<int>(
        av_rescale_rnd(delay + static_cast<std::int64_t>(inputFrames), m_targetSampleRate, m_inputSampleRate,
                       AV_ROUND_UP));
    if (outCapacity <= 0) {
        return 0;
    }
    const std::size_t needed =
        static_cast<std::size_t>(outCapacity) * static_cast<std::size_t>(m_targetChannels);
    if (out.size() < needed) {
        out.resize(needed);
    }
    std::uint8_t* outputPlanes[1] = {reinterpret_cast<std::uint8_t*>(out.data())};
    const std::uint8_t* inputPlanes[1] = {input};
    const int converted = swr_convert(m_context, outputPlanes, outCapacity, inputPlanes,
                                      static_cast<int>(inputFrames));
    if (converted < 0) {
        m_lastError = "AudioResampler: swr_convert 失败";
        return 0;
    }
    return static_cast<std::size_t>(converted);
}

void AudioResampler::reset() {
    if (m_context != nullptr) {
        swr_init(m_context);
    }
}

void AudioResampler::release() {
    if (m_context != nullptr) {
        swr_free(&m_context);
    }
}

}  // namespace wpsrecorder::core
