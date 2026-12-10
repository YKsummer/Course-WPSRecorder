#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "layers/ICompositorLayer.h"

namespace wpsrecorder::core {

enum class CameraSourceMode {
    SimulatedDemo = 0,   // 内置动态模拟摄像头（无物理摄像头时默认启用，确定性可测）
    PhysicalDevice = 1   // 本机真实摄像头（动态探测，不可用自动回退模拟源）
};

enum class CameraMaskShape {
    RoundedRect = 0,
    Circle = 1
};

struct CameraPipConfig {
    bool enabled = false;
    CameraSourceMode mode = CameraSourceMode::SimulatedDemo;
    int deviceIndex = 0;
    std::string deviceName = "模拟摄像头（无物理设备可用）";
    CameraMaskShape maskShape = CameraMaskShape::RoundedRect;
    bool mirrorHorizontal = false;
    int borderWidthPx = 3;
    ColorRgba borderColor{59, 130, 246, 255};
    RectF normalizedBounds{0.74f, 0.68f, 0.22f, 0.26f};
    float opacity = 1.0f;
};

// 摄像头画中画图层：无物理摄像头时渲染动态模拟演播室画面（头肩剪影 + 呼吸圆环 + 扫描线 + REC 闪烁），
// 物理设备经 avicap32.dll 运行时动态枚举（零静态导入，零常驻 DLL）；圆形/圆角遮罩 + 边框 + 水平镜像。
class CameraPipLayer final : public ICompositorLayer {
public:
    explicit CameraPipLayer(const CameraPipConfig& config);
    ~CameraPipLayer() override = default;

    // 枚举本机物理摄像头（动态 LoadLibraryW(L"avicap32.dll") -> capGetDriverDescriptionW，零静态导入）
    static std::vector<std::string> enumeratePhysicalCameras();

    void setConfig(const CameraPipConfig& config);
    CameraPipConfig config() const {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        return m_config;
    }

    std::string layerId() const override { return "camera-pip"; }
    std::string layerType() const override { return "cameraPip"; }
    std::string displayName() const override { return "Camera PIP"; }

    int zOrder() const override { return m_zOrder; }
    void setZOrder(int order) override { m_zOrder = order; }
    bool isVisible() const override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        return m_config.enabled;
    }
    void setVisible(bool visible) override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        m_config.enabled = visible;
    }

    RectF normalizedBounds() const override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        return m_config.normalizedBounds;
    }
    void setNormalizedBounds(const RectF& bounds) override {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        m_config.normalizedBounds = bounds;
    }

    CoreJson serialize() const override;
    bool deserialize(const CoreJson& json) override;
    void markDirty() override { (void)0; }

    bool renderCpu(CpuSurface& canvas, std::int64_t ptsMs) override;

private:
    void renderSimulatedFrame(int w, int h, std::int64_t ptsMs, bool mirrorHorizontal);
    void applyMaskAndComposite(CpuSurface& canvas, int dstX, int dstY, int dstW, int dstH,
                               const CameraPipConfig& cfg);

    struct CopyableMutex {
        mutable std::mutex mtx;
        CopyableMutex() = default;
        CopyableMutex(const CopyableMutex&) {}
        CopyableMutex& operator=(const CopyableMutex&) { return *this; }
    };

    CopyableMutex m_stateMutex;
    CameraPipConfig m_config;
    int m_zOrder = 950;
    std::vector<std::uint8_t> m_frameBgra;  // 预分配复用，杜绝每帧堆分配
    int m_frameW = 0;
    int m_frameH = 0;
};

}  // namespace wpsrecorder::core
