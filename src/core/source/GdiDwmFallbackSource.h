#pragma once

#include <windows.h>

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

// Win7 SP1 / 降级主力视频源：逐帧仅做 BitBlt，零 GDI 对象新建。
// GDI 的 GetDC/CreateCompatibleDC 句柄具有线程归属：必须在采集线程内创建与释放，
// 否则跨线程使用会返回 ERROR_INVALID_HANDLE，表现为整段录制黑屏。
class GdiDwmFallbackSource final : public IVideoSource {
public:
    GdiDwmFallbackSource() = default;
    ~GdiDwmFallbackSource() override;

    GdiDwmFallbackSource(const GdiDwmFallbackSource&) = delete;
    GdiDwmFallbackSource& operator=(const GdiDwmFallbackSource&) = delete;

    bool initialize(const SourceConfig& config) override;
    bool start() override;
    void stop() override;
    bool acquireFrame(VideoFrame& outFrame, int timeoutMs) override;

    // 窗口模式首帧非黑探针：PrintWindow 失败或采样像素全为 0（纯黑）时返回 false，
    // 工厂据此跳过 GDI 通道改走 DXGI 窗口跟随兜底，绝不把全黑缓冲静默送进编码器
    bool probeWindowNonBlack();

    // Win7 最终兜底：窗口模式 GDI/DWM 抓取，不做非黑探针（旧系统 PrintWindow 语义差异大）
    bool initializeWindowRectFallback(const SourceConfig& config);

    Size2i nativeSize() const override { return m_size; }
    bool supportsGpuTexture() const override { return false; }
    AdapterLuid adapterLuid() const override { return AdapterLuid{}; }

private:
    void releaseResources();
    bool ensureThreadResources();
    bool createBackBuffer(int width, int height);

    HDC m_screenDc = nullptr;
    HDC m_memDc = nullptr;
    HBITMAP m_dib = nullptr;
    HBITMAP m_oldBitmap = nullptr;
    void* m_dibBits = nullptr;
    HWND m_targetWindow = nullptr;
    bool m_hasValidFrame = false;
    Size2i m_size;
    RectI m_captureRect;
    // PrintWindow 暂存 DIB 的完整尺寸与输出内容在其中的偏移：
    // 窗口模式必须按完整 GetWindowRect 尺寸渲染，再把 DWMWA_EXTENDED_FRAME_BOUNDS 区域裁剪输出
    int m_bufferWidth = 0;
    int m_bufferHeight = 0;
    int m_contentOffsetX = 0;
    int m_contentOffsetY = 0;
    DWORD m_resourceThreadId = 0;
    bool m_initialized = false;
    bool m_running = false;
};

}  // namespace wpsrecorder::core
