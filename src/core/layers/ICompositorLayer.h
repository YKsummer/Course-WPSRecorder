#pragma once

#include <cstdint>
#include <string>

#include "common/CoreJson.h"
#include "common/CoreTypes.h"
#include "layers/CpuSurface.h"

namespace wpsrecorder::core {

// 零 Qt 合成图层统一接口：所有渲染均落在 CpuSurface（BGRA32）上，
// 序列化统一走 CoreJson，便于 M1-S3 CLI 与 M1-S4 GUI 复用。
class ICompositorLayer {
public:
    virtual ~ICompositorLayer() = default;

    virtual std::string layerId() const = 0;
    virtual std::string layerType() const = 0;
    virtual std::string displayName() const = 0;

    virtual int zOrder() const = 0;
    virtual void setZOrder(int order) = 0;
    virtual bool isVisible() const = 0;
    virtual void setVisible(bool visible) = 0;

    virtual RectF normalizedBounds() const = 0;
    virtual void setNormalizedBounds(const RectF& bounds) = 0;

    virtual bool supportsAspectLock() const { return false; }
    virtual bool supportsInlineTextEdit() const { return false; }

    virtual CoreJson serialize() const = 0;
    virtual bool deserialize(const CoreJson& json) = 0;

    virtual void markDirty() = 0;
    virtual void onDeviceReset(std::uint64_t newGeneration) { (void)newGeneration; }

    // 渲染到目标画布；返回 false 表示本次未产生任何可见绘制
    virtual bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) = 0;
};

// 图层公共属性的序列化键集合（三个具体图层共用，避免重复字符串散落）
CoreJson serializeLayerCommon(const std::string& id, const std::string& type, const std::string& displayName,
                              int zOrder, bool visible, const RectF& bounds);
bool deserializeLayerCommon(const CoreJson& json, std::string& id, std::string& type, std::string& displayName,
                            int& zOrder, bool& visible, RectF& bounds);

}  // namespace wpsrecorder::core
