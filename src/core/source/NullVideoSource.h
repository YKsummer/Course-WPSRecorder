#pragma once

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

// 纯音频模式的空视频源：不创建任何 GDI/显存对象，acquireFrame 恒返回 false
class NullVideoSource final : public IVideoSource {
public:
    bool initialize(const SourceConfig& config) override;
    bool start() override;
    void stop() override;
    bool acquireFrame(VideoFrame& outFrame, int timeoutMs) override;

    Size2i nativeSize() const override { return Size2i{0, 0}; }
    bool supportsGpuTexture() const override { return false; }
    AdapterLuid adapterLuid() const override { return AdapterLuid{}; }

private:
    bool m_initialized = false;
    bool m_running = false;
};

}  // namespace wpsrecorder::core
