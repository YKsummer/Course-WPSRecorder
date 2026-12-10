#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

class DxgiFullScreenSource;

// Win8.1+ 窗口录制终极兜底：DXGI 桌面复制 + 每帧动态追踪窗口物理矩形。
// 1. 输出画布尺寸在 initialize 时锁定（编码器分辨率全程不变）；
// 2. 窗口移动/缩放时实时从桌面帧裁剪窗口当前像素，居中裁剪或黑边填充，严禁越界；
// 3. 窗口最小化/关闭时复用末帧有效画面，不黑屏不崩溃；
// 4. 窗口跨显示器拖动时自动重新绑定窗口中心所在显示器的桌面复制；
// 5. 桌面复制、GPU 裁剪与竖屏旋转还原全部复用 DxgiFullScreenSource，零新增静态导入。
class DxgiWindowFollowSource final : public IVideoSource {
public:
    DxgiWindowFollowSource();
    ~DxgiWindowFollowSource() override;

    DxgiWindowFollowSource(const DxgiWindowFollowSource&) = delete;
    DxgiWindowFollowSource& operator=(const DxgiWindowFollowSource&) = delete;

    bool initialize(const SourceConfig& config) override;
    bool start() override;
    void stop() override;
    bool acquireFrame(VideoFrame& outFrame, int timeoutMs) override;

    Size2i nativeSize() const override { return m_size; }
    bool supportsGpuTexture() const override { return false; }
    AdapterLuid adapterLuid() const override;
    int displayRotationDegrees() const override { return 0; }

private:
    bool bindMonitor(HMONITOR monitor);
    bool refreshWindowRect(RectI& outRect) const;
    bool fillOutput(VideoFrame& outFrame);
    void releaseAll();

    void* m_targetWindow = nullptr;  // HWND：生命周期由用户/WindowPicker 持有，本类只做有效性校验
    std::unique_ptr<DxgiFullScreenSource> m_desktop;
    HMONITOR m_monitor = nullptr;
    RectI m_monitorRect;
    std::uint8_t* m_canvas = nullptr;
    int m_canvasStride = 0;
    std::size_t m_canvasBytes = 0;
    Size2i m_size;
    bool m_hasCachedFrame = false;
    bool m_running = false;
};

}  // namespace wpsrecorder::core
