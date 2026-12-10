#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "layers/ICompositorLayer.h"

namespace wpsrecorder::core {

// 文字水印图层：GDI 灰度遮罩 + 逐像素 Alpha 还原，{TIME}/{DATE} 动态变量按需重绘
class TextWatermarkLayer final : public ICompositorLayer {
public:
    explicit TextWatermarkLayer(std::string id = "text-watermark");

    void setTextTemplate(std::string text);
    const std::string& textTemplate() const { return m_textTemplate; }
    void setTextColor(const ColorRgba& color);
    void setBackgroundColor(const ColorRgba& color);
    void setFontSize(int pixelHeight);
    void setOpacity(float opacity);

    std::uint64_t rasterCount() const { return m_rasterCount; }
    Size2i rasterSize() const { return Size2i{m_rasterWidth, m_rasterHeight}; }

    // 展开 {TIME}/{DATE} 后的最终文本（供测试断言秒级跳变）
    std::string expandText(std::int64_t ptsMs) const;

    std::string layerId() const override { return m_id; }
    std::string layerType() const override { return "textWatermark"; }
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
    // 纯平移只改目标矩形：文字栅格与位置无关，置脏会让拖拽帧帧重光栅化
    void setNormalizedBounds(const RectF& bounds) override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        m_bounds = bounds;
    }

    bool supportsInlineTextEdit() const override { return true; }

    CoreJson serialize() const override;
    bool deserialize(const CoreJson& json) override;

    void markDirty() override { m_dirty = true; }
    bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) override;

private:
    bool rasterize(const std::string& text);

    struct CopyableMutex {
        mutable std::mutex mtx;
        CopyableMutex() = default;
        CopyableMutex(const CopyableMutex&) {}
        CopyableMutex& operator=(const CopyableMutex&) { return *this; }
    };

    CopyableMutex m_stateMutex;
    std::string m_id;
    std::string m_displayName = "Text Watermark";
    int m_zOrder = 20;
    bool m_visible = true;
    RectF m_bounds{0.02f, 0.03f, 0.36f, 0.08f};

    std::string m_textTemplate = "REC {TIME}";
    ColorRgba m_textColor{255, 255, 255, 255};
    ColorRgba m_backgroundColor{0, 0, 0, 0};
    int m_fontSize = 28;
    float m_opacity = 1.0f;

    std::vector<std::uint8_t> m_rasterPixels;
    int m_rasterWidth = 0;
    int m_rasterHeight = 0;
    std::string m_cachedText;
    std::uint64_t m_rasterCount = 0;
    bool m_dirty = true;
};

}  // namespace wpsrecorder::core
