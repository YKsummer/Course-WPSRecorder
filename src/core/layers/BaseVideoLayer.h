#pragma once

#include <cstdint>
#include <string>

#include "layers/ICompositorLayer.h"

namespace wpsrecorder::core {

// 底图图层：把上游视频帧按归一化边界绘制到画布；本身不持有帧内存
class BaseVideoLayer final : public ICompositorLayer {
public:
    explicit BaseVideoLayer(std::string id = "base-video");

    void setBaseFrame(const VideoFrame* frame);
    void clearBaseFrame() { m_frame = nullptr; }
    std::uint64_t uploadCount() const { return m_uploadCount; }

    std::string layerId() const override { return m_id; }
    std::string layerType() const override { return "baseVideo"; }
    std::string displayName() const override { return m_displayName; }

    int zOrder() const override { return m_zOrder; }
    void setZOrder(int order) override { m_zOrder = order; }
    bool isVisible() const override { return m_visible; }
    void setVisible(bool visible) override { m_visible = visible; }

    RectF normalizedBounds() const override { return m_bounds; }
    void setNormalizedBounds(const RectF& bounds) override {
        m_bounds = bounds;
        m_dirty = true;
    }

    bool supportsAspectLock() const override { return true; }

    CoreJson serialize() const override;
    bool deserialize(const CoreJson& json) override;

    void markDirty() override { m_dirty = true; }
    bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) override;

private:
    std::string m_id;
    std::string m_displayName = "Base Video";
    int m_zOrder = 0;
    bool m_visible = true;
    RectF m_bounds{0.0f, 0.0f, 1.0f, 1.0f};
    const VideoFrame* m_frame = nullptr;
    std::uint64_t m_uploadCount = 0;
    bool m_dirty = true;
};

}  // namespace wpsrecorder::core
