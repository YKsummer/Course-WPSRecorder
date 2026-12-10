#pragma once

#include <cstdint>

#include "common/CoreTypes.h"

namespace wpsrecorder::core {

struct SourceConfig {
    int monitorIndex = 0;   // 默认主显示器（枚举序号）
    RectI region{0, 0, 0, 0};  // width/height > 0 时启用区域裁剪（桌面坐标）
    void* targetWindow = nullptr;  // 非空时启用单窗口录制（HWND，优先级高于 region）
    int targetFps = 30;
    bool forceGdiFallback = false;  // 测试或配置强制走 GDI 降级通道
};

struct AdapterLuid {
    std::uint32_t lowPart = 0;
    std::int32_t highPart = 0;

    bool isValid() const { return lowPart != 0u || highPart != 0; }
};

// 跨代屏幕视频源统一接口：DXGI（Win8+）、GDI/DWM 降级（Win7）、空源（纯音频）
class IVideoSource {
public:
    virtual ~IVideoSource() = default;

    virtual bool initialize(const SourceConfig& config) = 0;
    virtual bool start() = 0;
    virtual void stop() = 0;

    // outFrame 若自带 data[0]/linesize[0]（通常来自预分配帧池）则拷入该缓冲；
    // 否则直接指向源内部缓存的 BGRA 位图，调用方不得释放。
    virtual bool acquireFrame(VideoFrame& outFrame, int timeoutMs) = 0;

    virtual Size2i nativeSize() const = 0;
    virtual bool supportsGpuTexture() const = 0;
    virtual AdapterLuid adapterLuid() const = 0;
    virtual bool isHdrContent() const { return false; }  // M1 固定 false，HDR 留待 M2

    // 显示器顺时针旋转角度（0 / 90 / 180 / 270）；acquireFrame 输出的 CPU 帧已自动旋转为正向直立画面，
    // 本字段同时供 M2 阶段 GPU 纹理直通预览/合成 Shader 做智能正向旋转。
    virtual int displayRotationDegrees() const { return 0; }
};

}  // namespace wpsrecorder::core
