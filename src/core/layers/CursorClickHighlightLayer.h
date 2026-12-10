#pragma once

#include <cstdint>
#include <vector>

#include "layers/ICompositorLayer.h"

namespace wpsrecorder::core {

// 真实鼠标指针 + 鼠标点击高亮圆圈：
// - drawCursor（默认开启）：纯 Win32 GetCursorInfo + 按 HCURSOR 缓存光栅图（零热路径堆分配、零 GDI 句柄泄漏），
//   兼容彩色带 Alpha 光标与单色 XOR（如 I-beam 文本）光标；
// - clickHighlightEnabled（默认开启）：左/右键点击画成向外扩散圆环；绘制顺序为先圆环、后鼠标指针。
class CursorClickHighlightLayer final : public ICompositorLayer {
public:
    CursorClickHighlightLayer();

    // 采集源在桌面虚拟坐标系中的矩形（全屏/区域/窗口物理原点与宽高），用于换算光标在画布中的位置
    void setSourceDesktopRect(int left, int top, int width, int height);
    void setHighlightStyle(ColorRgba color, int maxRadiusPx);
    void setDrawCursor(bool enabled) { m_drawCursor = enabled; }
    bool drawCursor() const { return m_drawCursor; }
    void setClickHighlightEnabled(bool enabled) { m_clickHighlightEnabled = enabled; }
    bool clickHighlightEnabled() const { return m_clickHighlightEnabled; }
    // 供单元测试直接注入点击脉冲（零依赖真实鼠标硬件）
    void triggerPulseAtNormalized(float normX, float normY, std::int64_t ptsMs);
    // 存活脉冲数量（供单测断言过期自动消散）
    std::size_t activePulseCount() const { return m_pulses.size(); }
    // 供单元测试验证任意系统光标光栅化与合成（零依赖宿主机当前鼠标坐标）
    bool renderCursorHandleAt(CpuSurface& canvas, void* hcursor, int canvasX, int canvasY,
                              float scaleX = 1.0f, float scaleY = 1.0f);

    std::string layerId() const override { return "cursor-click-highlight"; }
    std::string layerType() const override { return "cursor_click"; }
    std::string displayName() const override { return "Cursor Click Highlight"; }

    int zOrder() const override { return m_zOrder; }
    void setZOrder(int order) override { m_zOrder = order; }
    bool isVisible() const override { return m_visible; }
    void setVisible(bool visible) override { m_visible = visible; }

    RectF normalizedBounds() const override { return RectF{0.0f, 0.0f, 1.0f, 1.0f}; }
    void setNormalizedBounds(const RectF& bounds) override { (void)bounds; }  // 恒覆盖整幅画布

    CoreJson serialize() const override;
    bool deserialize(const CoreJson& json) override;
    void markDirty() override {}

    // 实现 ICompositorLayer 虚接口（zOrder 默认 900，layerType = "cursor_click"）
    bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) override;

private:
    struct ClickPulse {
        float normX = 0.0f;
        float normY = 0.0f;
        std::int64_t startPtsMs = 0;
        ColorRgba color{};
    };

    void pollMouseClick(std::int64_t ptsMs);
    bool cacheCursorBitmap(void* hcursor);
    bool drawCachedCursor(CpuSurface& canvas, int canvasX, int canvasY, float scaleX, float scaleY) const;
    bool drawSystemCursor(CpuSurface& canvas);
    static void drawRing(CpuSurface& canvas, int cx, int cy, float radius, float thickness, ColorRgba color,
                         float alphaScale);

    int m_zOrder = 900;
    bool m_visible = true;
    bool m_drawCursor = true;
    bool m_clickHighlightEnabled = true;
    int m_srcLeft = 0;
    int m_srcTop = 0;
    int m_srcWidth = 0;
    int m_srcHeight = 0;
    ColorRgba m_color{59, 130, 246, 220};  // 默认科技蓝 #3B82F6
    int m_maxRadiusPx = 38;
    bool m_prevLeftDown = false;
    bool m_prevRightDown = false;
    std::vector<ClickPulse> m_pulses;

    // 按 HCURSOR 缓存光栅数据：光标形状不变时零 GDI 对象创建与释放
    void* m_cachedCursorHandle = nullptr;
    int m_cachedCursorW = 0;
    int m_cachedCursorH = 0;
    int m_cachedHotspotX = 0;
    int m_cachedHotspotY = 0;
    bool m_cachedIsMonochrome = false;
    std::vector<std::uint8_t> m_cachedCursorBgra;  // 彩色：BGRA32；单色：每像素 1 字节类型（0透/1黑/2白/3反色）
};

}  // namespace wpsrecorder::core
