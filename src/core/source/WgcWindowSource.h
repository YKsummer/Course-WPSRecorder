#pragma once

#include <windows.h>

// d3d10_1.h 必须先于 d3d11.h 引入（SDK 校验 d3d10.h / d3d10_1.h 的包含顺序）
#include <d3d10_1.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdint>

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

// Win10 1903+/Win11 窗口捕获源：Windows.Graphics.Capture（WGC）自由线程帧池。
// 采用无自定义 WinRT 委托回调的拉取式轮询（TryGetNextFrame），规避 IMarshal 等
// 未知 IID 查询导致的 COM 虚表越界崩溃；每帧与释放会话前经 IClosable::Close() 收尾。
// 红线：所有 WinRT / Win8+ API（combase.dll!RoInitialize / RoGetActivationFactory /
// WindowsCreateStringReference、d3d11.dll!CreateDirect3D11DeviceFromDXGIDevice）均经
// DynamicApiLoader 动态绑定，零 Win8+ 静态导入，Win7 SP1 下 initialize 直接返回 false。
class WgcWindowSource final : public IVideoSource {
public:
    WgcWindowSource();
    ~WgcWindowSource() override;

    WgcWindowSource(const WgcWindowSource&) = delete;
    WgcWindowSource& operator=(const WgcWindowSource&) = delete;

    bool initialize(const SourceConfig& config) override;
    bool start() override;
    void stop() override;
    bool acquireFrame(VideoFrame& outFrame, int timeoutMs) override;

    Size2i nativeSize() const override { return m_size; }
    bool supportsGpuTexture() const override { return true; }
    AdapterLuid adapterLuid() const override { return m_luid; }

private:
    bool ensureStagingTexture(int width, int height);
    bool fillOutput(VideoFrame& outFrame);
    void releaseStaging();
    void releaseAll();

    HWND m_targetWindow = nullptr;
    IUnknown* m_item = nullptr;       // IGraphicsCaptureItem
    IUnknown* m_framePool = nullptr;  // IDirect3D11CaptureFramePool
    IUnknown* m_session = nullptr;    // IGraphicsCaptureSession
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11Texture2D* m_stagingTexture = nullptr;
    std::uint8_t* m_cache = nullptr;
    std::size_t m_cacheBytes = 0;
    int m_cacheStride = 0;
    int m_stagingWidth = 0;
    int m_stagingHeight = 0;
    Size2i m_size;
    AdapterLuid m_luid;
    bool m_hasCachedFrame = false;
    bool m_running = false;
};

}  // namespace wpsrecorder::core
