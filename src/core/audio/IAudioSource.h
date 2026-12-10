#pragma once

#include <cstddef>
#include <cstdint>

#include "common/CoreTypes.h"

namespace wpsrecorder::core {

// 最小音频源接口（M1-S2 仅占位/测试源，WASAPI Loopback/Capture 留待 M2）
class IAudioSource {
public:
    virtual ~IAudioSource() = default;

    virtual bool initialize(int sampleRate, int channels) = 0;
    virtual bool start() = 0;
    virtual void stop() = 0;

    // 输出交错 Float32 PCM 视图，内存归音频源所有，有效期至下次 readChunk
    virtual bool readChunk(AudioChunk& outChunk, int timeoutMs) = 0;

    // 丢弃尚未被消费的缓冲数据（暂停/恢复时清旧音，默认无缓冲的测试源无需处理）
    virtual void clearBuffer() {}

    // 首帧落地前仅保留最新 keepFloats 个样本作为防抖垫层（默认无缓冲源无需处理）
    virtual void keepLatest(std::size_t keepFloats) { (void)keepFloats; }

    virtual int sampleRate() const = 0;
    virtual int channels() const = 0;
};

}  // namespace wpsrecorder::core
