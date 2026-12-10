#include "layers/BaseVideoLayer.h"

namespace wpsrecorder::core {

BaseVideoLayer::BaseVideoLayer(std::string id) : m_id(std::move(id)) {}

void BaseVideoLayer::setBaseFrame(const VideoFrame* frame) {
    m_frame = frame;
    m_dirty = true;
}

CoreJson BaseVideoLayer::serialize() const {
    return serializeLayerCommon(m_id, layerType(), m_displayName, m_zOrder, m_visible, m_bounds);
}

bool BaseVideoLayer::deserialize(const CoreJson& json) {
    std::string id;
    std::string type;
    std::string displayName;
    int zOrder = 0;
    bool visible = true;
    RectF bounds;
    if (!deserializeLayerCommon(json, id, type, displayName, zOrder, visible, bounds)) {
        return false;
    }
    if (type != layerType()) {
        return false;
    }
    m_id = std::move(id);
    m_displayName = std::move(displayName);
    m_zOrder = zOrder;
    m_visible = visible;
    m_bounds = bounds;
    m_dirty = true;
    return true;
}

bool BaseVideoLayer::renderCpu(CpuSurface& canvas, std::int64_t ptsMs) {
    (void)ptsMs;
    if (!m_visible || m_frame == nullptr || m_frame->data[0] == nullptr) {
        return false;
    }
    if (m_frame->format != PixelFormat::Bgra32) {
        return false;  // YUV 帧由合成器的 SwsContext 统一转换，此处只处理 BGRA 底图
    }
    const RectI dstRect = normalizedRectToPixels(m_bounds, canvas.width, canvas.height);
    if (!canvas.blitBgraAlpha(m_frame->data[0], m_frame->width, m_frame->height, m_frame->linesize[0], dstRect, 1.0f)) {
        return false;
    }
    if (m_dirty) {
        ++m_uploadCount;
        m_dirty = false;
    }
    return true;
}

}  // namespace wpsrecorder::core
