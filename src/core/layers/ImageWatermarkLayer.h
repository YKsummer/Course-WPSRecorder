#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "layers/ICompositorLayer.h"

namespace wpsrecorder::core {

// 图片水印图层：SecureFileGuard 校验 + WIC 解码为 BGRA32 + 脏标记缩放缓存
class ImageWatermarkLayer final : public ICompositorLayer {
public:
    explicit ImageWatermarkLayer(std::string id = "image-watermark");
    ~ImageWatermarkLayer() override = default;

    // 仅接受经安全校验的本地 PNG/JPG：文件 <= 10 MB，像素尺寸 <= 4096 x 4096
    bool loadFromFile(const std::wstring& filePath);

    void setOpacity(float opacity);
    float opacity() const { return m_opacity; }
    std::uint64_t uploadOrRasterCount() const { return m_uploadOrRasterCount; }
    Size2i imageSize() const { return m_imageSize; }
    const std::string& imagePath() const { return m_imagePath; }

    std::string layerId() const override { return m_id; }
    std::string layerType() const override { return "imageWatermark"; }
    std::string displayName() const override { return m_displayName; }

    int zOrder() const override { return m_zOrder; }
    void setZOrder(int order) override { m_zOrder = order; }
    bool isVisible() const override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        return m_visible;
    }
    void setVisible(bool visible) override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        m_visible = visible;
    }

    RectF normalizedBounds() const override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        return m_bounds;
    }
    // 纯拖动/缩放只改目标矩形：不置 m_dirty，缩放在 renderCpu 里按尺寸精准触发一次
    void setNormalizedBounds(const RectF& bounds) override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        m_bounds = bounds;
    }

    CoreJson serialize() const override;
    bool deserialize(const CoreJson& json) override;

    void markDirty() override { m_dirty = true; }
    bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) override;

private:
    bool rebuildScaledCache(int targetWidth, int targetHeight);

    struct CopyableMutex {
        mutable std::mutex mtx;
        CopyableMutex() = default;
        CopyableMutex(const CopyableMutex&) {}
        CopyableMutex& operator=(const CopyableMutex&) { return *this; }
    };

    CopyableMutex m_stateMutex;
    std::string m_id;
    std::string m_displayName = "Image Watermark";
    int m_zOrder = 10;
    bool m_visible = true;
    RectF m_bounds{0.72f, 0.72f, 0.24f, 0.24f};

    std::vector<std::uint8_t> m_pixels;
    std::vector<std::uint8_t> m_scaledPixels;
    Size2i m_imageSize;
    int m_scaledWidth = 0;
    int m_scaledHeight = 0;
    float m_opacity = 1.0f;
    std::uint64_t m_uploadOrRasterCount = 0;
    bool m_dirty = true;
    std::string m_imagePath;
};

}  // namespace wpsrecorder::core
