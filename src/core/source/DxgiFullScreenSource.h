#pragma once

#include <windows.h>

// d3d10_1.h 必须先于 d3d11.h 引入（SDK 校验 d3d10.h / d3d10_1.h 的包含顺序）
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

// Win8+ 桌面复制视频源：DXGI 1.2 DuplicateOutput + D3D11 Staging 纹理回读。
// 1. 所有 Win8+ 导出函数均经 DynamicApiLoader 动态绑定，严守 Win7 零静态导入；
// 2. 支持单屏区域 GPU 局部裁剪（CopySubresourceRegion），消除 GDI 滚动闪烁；
// 3. 支持竖屏/倒置屏（ROTATE90 / ROTATE180 / ROTATE270）智能坐标映射与正向像素还原；
// 4. 跳过 LastPresentTime==0 / AccumulatedFrames==0 无提交帧，瞬时重建复用缓存防闪黑。
class DxgiFullScreenSource final : public IVideoSource {
public:
    DxgiFullScreenSource() = default;
    ~DxgiFullScreenSource() override;

    DxgiFullScreenSource(const DxgiFullScreenSource&) = delete;
    DxgiFullScreenSource& operator=(const DxgiFullScreenSource&) = delete;

    bool initialize(const SourceConfig& config) override;
    bool start() override;
    void stop() override;
    bool acquireFrame(VideoFrame& outFrame, int timeoutMs) override;

    Size2i nativeSize() const override { return m_size; }
    bool supportsGpuTexture() const override { return true; }
    AdapterLuid adapterLuid() const override { return m_luid; }
    int displayRotationDegrees() const override;

    // 旋转还原纯辅助函数（零依赖，供单元测试直接覆盖 0/90/180/270 四种旋转数学正确性）
    static void computeTextureCropBox(int desktopW, int desktopH, int texW, int texH,
                                      DXGI_MODE_ROTATION rotation,
                                      int cropX, int cropY, int cropW, int cropH,
                                      int& outBoxX, int& outBoxY, int& outBoxW, int& outBoxH,
                                      DXGI_MODE_ROTATION& outEffectiveRotation);
    static void copyAndUnrotateBgra(const std::uint8_t* srcData, int srcStride, int srcW, int srcH,
                                    DXGI_MODE_ROTATION effectiveRotation,
                                    std::uint8_t* dstData, int dstStride, int dstW, int dstH);
    // HDR 校色纯数学辅助（便于单测）：IEEE754 half 解码、scRGB 线性光 → ACES → sRGB 8bit
    static float halfToFloat(std::uint16_t half);
    static std::uint8_t toneMapScRgbToSrgbByte(float linearValue, float scale);
    static void convertScRgbFp16ToBgra8(const std::uint16_t* src, int srcStrideBytes, int width, int height,
                                        float sdrWhiteNits, std::uint8_t* dst, int dstStride);
    // 64 KB half→sRGB 查找表（SDR 白点变化时重建），热路径每像素仅 3 次查表、零 pow
    void ensureHdrLut(float sdrWhiteNits);
    void convertFp16RowToBgra(const std::uint16_t* srcRgba16, std::uint8_t* dstBgra, int width) const;

private:
    bool findOutput(int monitorIndex, const RectI& region);
    bool createDuplication();
    bool recreateDuplication();
    bool ensureStagingTexture(int width, int height, DXGI_FORMAT format);
    bool ensureHdrScratch(int width, int height);
    float querySdrWhiteNits() const;
    bool allocateCacheBuffer();
    bool fillOutput(VideoFrame& outFrame);
    // 静止桌面首帧兜底：DXGI 超时且尚无缓存帧时用 Win7 原生 GDI BitBlt 抓一帧
    bool captureInitialGdiFrame();
    bool returnCachedOrGdiFrame(VideoFrame& outFrame);
    void releaseAll();

    IDXGIFactory1* m_factory = nullptr;
    IDXGIAdapter1* m_adapter = nullptr;
    IDXGIOutput* m_output = nullptr;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    IDXGIOutputDuplication* m_duplication = nullptr;
    ID3D11Texture2D* m_stagingTexture = nullptr;
    Size2i m_stagingSize;
    std::uint8_t* m_cache = nullptr;
    int m_cacheStride = 0;

    // 显示器桌面方向尺寸、旋转模式与桌面坐标系下的选区裁剪矩形
    int m_monitorLeft = 0;
    int m_monitorTop = 0;
    int m_monitorWidth = 0;
    int m_monitorHeight = 0;
    DXGI_MODE_ROTATION m_rotation = DXGI_MODE_ROTATION_IDENTITY;
    int m_cropX = 0;
    int m_cropY = 0;
    int m_cropWidth = 0;
    int m_cropHeight = 0;

    Size2i m_size;
    AdapterLuid m_luid;
    bool m_hasCachedFrame = false;
    bool m_running = false;

    // HDR（scRGB FP16）采集：格式、SDR 白点亮度与旋转前 BGRA 临时缓冲
    DXGI_FORMAT m_captureFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    DXGI_FORMAT m_stagingFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool m_hdrCapture = false;
    float m_sdrWhiteNits = 200.0f;
    std::array<std::uint8_t, 65536> m_hdrToSrgbLut{};
    float m_hdrLutNits = -1.0f;  // 当前 LUT 对应的 SDR 白点亮度；-1 表示尚未构建
    std::wstring m_outputDeviceName;
    std::vector<std::uint8_t> m_hdrBgraScratch;
    int m_hdrScratchW = 0;
    int m_hdrScratchH = 0;
};

}  // namespace wpsrecorder::core
