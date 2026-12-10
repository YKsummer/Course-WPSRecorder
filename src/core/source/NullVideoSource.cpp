#include "source/NullVideoSource.h"

namespace wpsrecorder::core {

bool NullVideoSource::initialize(const SourceConfig& config) {
    (void)config;
    m_initialized = true;
    return true;
}

bool NullVideoSource::start() {
    m_running = m_initialized;
    return m_running;
}

void NullVideoSource::stop() {
    m_running = false;
}

bool NullVideoSource::acquireFrame(VideoFrame& outFrame, int timeoutMs) {
    (void)outFrame;
    (void)timeoutMs;
    return false;  // 纯音频模式没有视频帧
}

}  // namespace wpsrecorder::core
