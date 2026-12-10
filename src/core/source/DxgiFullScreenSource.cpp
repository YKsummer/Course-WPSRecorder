#include "source/DxgiFullScreenSource.h"

// IDXGIOutput5::DuplicateOutput1 仅在 QueryInterface 成功后走 vtable 调用，
// 不会产生任何 Win8+ 静态导入（GATE-03 约束）
#include <dxgi1_5.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>

#include "common/DiagnosticLogger.h"
#include "common/DynamicApiLoader.h"

namespace wpsrecorder::core {
namespace {

using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID riid, void** factory);
using D3D11CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software,
                                             UINT flags, const D3D_FEATURE_LEVEL* featureLevels,
                                             UINT featureLevelCount, UINT sdkVersion, ID3D11Device** device,
                                             D3D_FEATURE_LEVEL* featureLevel, ID3D11DeviceContext** immediateContext);

constexpr int kAlignBytes = 32;

int alignUp(int value, int alignment) {
    if (value <= 0) {
        return 0;
    }
    return (value + alignment - 1) / alignment * alignment;
}

// IEEE754 binary16 → float（含次正规数/Inf/NaN）
float DecodeHalf(std::uint16_t half) {
    const std::uint32_t sign = (half >> 15) & 0x1u;
    const std::uint32_t exponent = (half >> 10) & 0x1Fu;
    const std::uint32_t mantissa = half & 0x3FFu;
    float value = 0.0f;
    if (exponent == 0) {
        value = std::ldexp(static_cast<float>(mantissa), -24);
    } else if (exponent == 31) {
        value = (mantissa != 0) ? std::numeric_limits<float>::quiet_NaN()
                                : std::numeric_limits<float>::infinity();
    } else {
        value = std::ldexp(static_cast<float>(mantissa | 0x400u), static_cast<int>(exponent) - 25);
    }
    return sign != 0 ? -value : value;
}

// 65536 项 half→float 静态查找表：仅首次命中 HDR 帧时构建，SDR/待机零开销
const std::array<float, 65536>& HalfToFloatTable() {
    static const std::array<float, 65536> table = [] {
        std::array<float, 65536> values{};
        for (std::uint32_t index = 0; index < values.size(); ++index) {
            values[index] = DecodeHalf(static_cast<std::uint16_t>(index));
        }
        return values;
    }();
    return table;
}

// ACES Filmic + sRGB OETF：输入为 scRGB 线性光，scale 归一化到 SDR 白点
std::uint8_t ToneMapLinearToSrgbByte(float linearValue, float scale) {
    const float x = std::max(0.0f, linearValue * scale);
    const float aces = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    const float clamped = std::clamp(aces, 0.0f, 1.0f);
    const float srgb = clamped <= 0.0031308f ? clamped * 12.92f
                                             : 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f));
}

}  // namespace

DxgiFullScreenSource::~DxgiFullScreenSource() {
    releaseAll();
}

int DxgiFullScreenSource::displayRotationDegrees() const {
    switch (m_rotation) {
        case DXGI_MODE_ROTATION_ROTATE90: return 90;
        case DXGI_MODE_ROTATION_ROTATE180: return 180;
        case DXGI_MODE_ROTATION_ROTATE270: return 270;
        default: return 0;
    }
}

void DxgiFullScreenSource::computeTextureCropBox(int desktopW, int desktopH, int texW, int texH,
                                                 DXGI_MODE_ROTATION rotation,
                                                 int cropX, int cropY, int cropW, int cropH,
                                                 int& outBoxX, int& outBoxY, int& outBoxW, int& outBoxH,
                                                 DXGI_MODE_ROTATION& outEffectiveRotation) {
    // 兼容部分虚拟显示驱动已提前旋正桌面纹理的情况：仅当扫描纹理宽高与桌面宽高互换时才按 90/270 旋转映射
    DXGI_MODE_ROTATION effective = rotation;
    if (rotation == DXGI_MODE_ROTATION_ROTATE90 || rotation == DXGI_MODE_ROTATION_ROTATE270) {
        if (texW == desktopW && texH == desktopH && desktopW != desktopH) {
            effective = DXGI_MODE_ROTATION_IDENTITY;
        }
    }
    outEffectiveRotation = effective;

    switch (effective) {
        case DXGI_MODE_ROTATION_ROTATE90:
            // Desktop (dx, dy) <- Texture (tx = dy, ty = texH - 1 - dx)
            outBoxX = cropY;
            outBoxY = texH - (cropX + cropW);
            outBoxW = cropH;
            outBoxH = cropW;
            break;
        case DXGI_MODE_ROTATION_ROTATE180:
            // Desktop (dx, dy) <- Texture (tx = texW - 1 - dx, ty = texH - 1 - dy)
            outBoxX = texW - (cropX + cropW);
            outBoxY = texH - (cropY + cropH);
            outBoxW = cropW;
            outBoxH = cropH;
            break;
        case DXGI_MODE_ROTATION_ROTATE270:
            // Desktop (dx, dy) <- Texture (tx = texW - 1 - dy, ty = dx)
            outBoxX = texW - (cropY + cropH);
            outBoxY = cropX;
            outBoxW = cropH;
            outBoxH = cropW;
            break;
        default:
            outBoxX = cropX;
            outBoxY = cropY;
            outBoxW = cropW;
            outBoxH = cropH;
            break;
    }
}

void DxgiFullScreenSource::copyAndUnrotateBgra(const std::uint8_t* srcData, int srcStride, int srcW, int srcH,
                                               DXGI_MODE_ROTATION effectiveRotation,
                                               std::uint8_t* dstData, int dstStride, int dstW, int dstH) {
    if (srcData == nullptr || dstData == nullptr || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return;
    }
    if (effectiveRotation == DXGI_MODE_ROTATION_IDENTITY || effectiveRotation == DXGI_MODE_ROTATION_UNSPECIFIED) {
        const std::size_t copyBytes = static_cast<std::size_t>(std::min(srcW, dstW)) * 4u;
        const int rows = std::min(srcH, dstH);
        for (int row = 0; row < rows; ++row) {
            std::memcpy(dstData + static_cast<std::size_t>(row) * static_cast<std::size_t>(dstStride),
                        srcData + static_cast<std::size_t>(row) * static_cast<std::size_t>(srcStride),
                        copyBytes);
        }
        return;
    }

    if (effectiveRotation == DXGI_MODE_ROTATION_ROTATE90) {
        // src 为 (dstH x dstW)，dst(ox, oy) <- src(sx = oy, sy = dstW - 1 - ox)
        for (int oy = 0; oy < dstH; ++oy) {
            auto* dstRow = reinterpret_cast<std::uint32_t*>(
                dstData + static_cast<std::size_t>(oy) * static_cast<std::size_t>(dstStride));
            const int sx = std::min(oy, srcW - 1);
            for (int ox = 0; ox < dstW; ++ox) {
                const int sy = std::clamp(dstW - 1 - ox, 0, srcH - 1);
                const auto* srcPx = reinterpret_cast<const std::uint32_t*>(
                    srcData + static_cast<std::size_t>(sy) * static_cast<std::size_t>(srcStride));
                dstRow[ox] = srcPx[sx];
            }
        }
        return;
    }

    if (effectiveRotation == DXGI_MODE_ROTATION_ROTATE180) {
        for (int oy = 0; oy < dstH; ++oy) {
            auto* dstRow = reinterpret_cast<std::uint32_t*>(
                dstData + static_cast<std::size_t>(oy) * static_cast<std::size_t>(dstStride));
            const int sy = std::clamp(dstH - 1 - oy, 0, srcH - 1);
            const auto* srcRow = reinterpret_cast<const std::uint32_t*>(
                srcData + static_cast<std::size_t>(sy) * static_cast<std::size_t>(srcStride));
            for (int ox = 0; ox < dstW; ++ox) {
                const int sx = std::clamp(dstW - 1 - ox, 0, srcW - 1);
                dstRow[ox] = srcRow[sx];
            }
        }
        return;
    }

    if (effectiveRotation == DXGI_MODE_ROTATION_ROTATE270) {
        // src 为 (dstH x dstW)，dst(ox, oy) <- src(sx = dstH - 1 - oy, sy = ox)
        for (int oy = 0; oy < dstH; ++oy) {
            auto* dstRow = reinterpret_cast<std::uint32_t*>(
                dstData + static_cast<std::size_t>(oy) * static_cast<std::size_t>(dstStride));
            const int sx = std::clamp(dstH - 1 - oy, 0, srcW - 1);
            for (int ox = 0; ox < dstW; ++ox) {
                const int sy = std::min(ox, srcH - 1);
                const auto* srcPx = reinterpret_cast<const std::uint32_t*>(
                    srcData + static_cast<std::size_t>(sy) * static_cast<std::size_t>(srcStride));
                dstRow[ox] = srcPx[sx];
            }
        }
    }
}

float DxgiFullScreenSource::halfToFloat(std::uint16_t half) {
    return HalfToFloatTable()[half];
}

std::uint8_t DxgiFullScreenSource::toneMapScRgbToSrgbByte(float linearValue, float scale) {
    return ToneMapLinearToSrgbByte(linearValue, scale);
}

void DxgiFullScreenSource::ensureHdrLut(float sdrWhiteNits) {
    const float clampedNits = (sdrWhiteNits >= 80.0f && sdrWhiteNits <= 1000.0f) ? sdrWhiteNits : 200.0f;
    if (std::fabs(m_hdrLutNits - clampedNits) < 0.5f) {
        return;
    }
    const float scale = 80.0f / clampedNits;
    for (std::uint32_t half = 0; half < 65536u; ++half) {
        float value = halfToFloat(static_cast<std::uint16_t>(half));
        if (!std::isfinite(value) || value <= 0.0f) {
            m_hdrToSrgbLut[half] = 0;
            continue;
        }
        value *= scale;
        // ACES Filmic 高光软压缩
        const float mapped = (value * (2.51f * value + 0.03f)) / (value * (2.43f * value + 0.59f) + 0.14f);
        const float clamped = std::clamp(mapped, 0.0f, 1.0f);
        // 标准 sRGB OETF
        const float srgb =
            (clamped <= 0.0031308f) ? (12.92f * clamped) : (1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f);
        m_hdrToSrgbLut[half] = static_cast<std::uint8_t>(std::clamp(std::lround(srgb * 255.0f), 0L, 255L));
    }
    m_hdrLutNits = clampedNits;
}

void DxgiFullScreenSource::convertFp16RowToBgra(const std::uint16_t* srcRgba16, std::uint8_t* dstBgra,
                                                 int width) const {
    const auto* lut = m_hdrToSrgbLut.data();
    // 每像素 3 次查表 + 1 次 32bit 合并写入（BGRA 小端），避免 4 次字节写与索引重算
    auto* dst = reinterpret_cast<std::uint32_t*>(dstBgra);
    for (int x = 0; x < width; ++x) {
        const std::uint16_t red = srcRgba16[0];
        const std::uint16_t green = srcRgba16[1];
        const std::uint16_t blue = srcRgba16[2];
        dst[x] = static_cast<std::uint32_t>(lut[blue]) | (static_cast<std::uint32_t>(lut[green]) << 8) |
                 (static_cast<std::uint32_t>(lut[red]) << 16) | 0xFF000000u;
        srcRgba16 += 4;
    }
}

void DxgiFullScreenSource::convertScRgbFp16ToBgra8(const std::uint16_t* src, int srcStrideBytes, int width,
                                                   int height, float sdrWhiteNits, std::uint8_t* dst,
                                                   int dstStride) {
    if (src == nullptr || dst == nullptr || width <= 0 || height <= 0) {
        return;
    }
    const auto& table = HalfToFloatTable();
    const float scale = 80.0f / std::max(1.0f, sdrWhiteNits);
    for (int row = 0; row < height; ++row) {
        const auto* srcRow = reinterpret_cast<const std::uint16_t*>(
            reinterpret_cast<const std::uint8_t*>(src) + static_cast<std::size_t>(row) *
                                                            static_cast<std::size_t>(srcStrideBytes));
        auto* dstRow = dst + static_cast<std::size_t>(row) * static_cast<std::size_t>(dstStride);
        for (int col = 0; col < width; ++col) {
            // scRGB FP16 像素为 R/G/B/A 四个 half（小端），输出 BGRA32
            const float red = table[srcRow[col * 4 + 0]];
            const float green = table[srcRow[col * 4 + 1]];
            const float blue = table[srcRow[col * 4 + 2]];
            dstRow[col * 4 + 0] = ToneMapLinearToSrgbByte(blue, scale);
            dstRow[col * 4 + 1] = ToneMapLinearToSrgbByte(green, scale);
            dstRow[col * 4 + 2] = ToneMapLinearToSrgbByte(red, scale);
            dstRow[col * 4 + 3] = 255;
        }
    }
}

bool DxgiFullScreenSource::initialize(const SourceConfig& config) {
    releaseAll();
    m_hasCachedFrame = false;

    const auto createFactory =
        common::DynamicApiLoader::resolve<CreateDXGIFactory1Fn>(L"dxgi.dll", "CreateDXGIFactory1");
    const auto createDeviceFn =
        common::DynamicApiLoader::resolve<D3D11CreateDeviceFn>(L"d3d11.dll", "D3D11CreateDevice");
    if (createFactory == nullptr || createDeviceFn == nullptr) {
        return false;
    }

    HRESULT hr = createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&m_factory));
    if (FAILED(hr) || m_factory == nullptr) {
        releaseAll();
        return false;
    }
    if (!findOutput(config.monitorIndex, config.region)) {
        releaseAll();
        return false;
    }

    hr = createDeviceFn(m_adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &m_device,
                        nullptr, &m_context);
    if (FAILED(hr) || m_device == nullptr || m_context == nullptr) {
        releaseAll();
        return false;
    }

    ID3D10Multithread* multithread = nullptr;
    if (SUCCEEDED(m_device->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&multithread))) &&
        multithread != nullptr) {
        multithread->SetMultithreadProtected(TRUE);
        multithread->Release();
    }

    if (!createDuplication()) {
        releaseAll();
        return false;
    }
    if (!allocateCacheBuffer()) {
        releaseAll();
        return false;
    }
    return true;
}

bool DxgiFullScreenSource::findOutput(int monitorIndex, const RectI& region) {
    const bool cropRegion = region.width > 0 && region.height > 0;
    int outputIndex = 0;
    for (UINT adapterIndex = 0;; ++adapterIndex) {
        IDXGIAdapter1* adapter = nullptr;
        if (m_factory->EnumAdapters1(adapterIndex, &adapter) != S_OK || adapter == nullptr) {
            break;
        }
        bool matched = false;
        for (UINT outputOrdinal = 0;; ++outputOrdinal) {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(outputOrdinal, &output) != S_OK || output == nullptr) {
                break;
            }
            DXGI_OUTPUT_DESC outputDesc = {};
            if (FAILED(output->GetDesc(&outputDesc)) || outputDesc.AttachedToDesktop == FALSE) {
                output->Release();
                ++outputIndex;
                continue;
            }
            const RECT& rc = outputDesc.DesktopCoordinates;
            const bool contained = cropRegion && region.x >= static_cast<int>(rc.left) &&
                                   region.y >= static_cast<int>(rc.top) &&
                                   region.x + region.width <= static_cast<int>(rc.right) &&
                                   region.y + region.height <= static_cast<int>(rc.bottom);
            if (contained || (!cropRegion && outputIndex == monitorIndex)) {
                m_adapter = adapter;
                m_output = output;
                matched = true;
                break;
            }
            output->Release();
            ++outputIndex;
        }
        if (!matched) {
            adapter->Release();
            continue;
        }

        DXGI_OUTPUT_DESC outputDesc = {};
        if (FAILED(m_output->GetDesc(&outputDesc))) {
            return false;
        }
        DXGI_ADAPTER_DESC1 adapterDesc = {};
        if (FAILED(adapter->GetDesc1(&adapterDesc))) {
            return false;
        }
        m_luid.lowPart = adapterDesc.AdapterLuid.LowPart;
        m_luid.highPart = adapterDesc.AdapterLuid.HighPart;
        m_monitorLeft = static_cast<int>(outputDesc.DesktopCoordinates.left);
        m_monitorTop = static_cast<int>(outputDesc.DesktopCoordinates.top);
        m_monitorWidth = static_cast<int>(outputDesc.DesktopCoordinates.right - outputDesc.DesktopCoordinates.left);
        m_monitorHeight = static_cast<int>(outputDesc.DesktopCoordinates.bottom - outputDesc.DesktopCoordinates.top);
        m_rotation = outputDesc.Rotation;
        m_outputDeviceName.assign(outputDesc.DeviceName);
        if (m_monitorWidth <= 0 || m_monitorHeight <= 0) {
            return false;
        }
        if (cropRegion) {
            m_cropX = region.x - static_cast<int>(outputDesc.DesktopCoordinates.left);
            m_cropY = region.y - static_cast<int>(outputDesc.DesktopCoordinates.top);
            m_cropWidth = region.width;
            m_cropHeight = region.height;
        } else {
            m_cropX = 0;
            m_cropY = 0;
            m_cropWidth = m_monitorWidth;
            m_cropHeight = m_monitorHeight;
        }
        m_size.width = m_cropWidth;
        m_size.height = m_cropHeight;
        return true;
    }
    return false;
}

bool DxgiFullScreenSource::createDuplication() {
    IDXGIOutput1* output1 = nullptr;
    HRESULT hr = m_output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1));
    if (FAILED(hr) || output1 == nullptr) {
        return false;
    }

    // 优先 IDXGIOutput5::DuplicateOutput1 申请 scRGB FP16 表面（HDR 桌面），
    // 手写 IID 常量避免依赖高版本 SDK 静态库；Win7/Win8 上 QueryInterface 失败即无缝回退
    hr = E_FAIL;
    IDXGIOutput5* output5 = nullptr;
    static const GUID kIidIDXGIOutput5 = {0x80A07424, 0xAB52, 0x42EB, {0x83, 0x3C, 0x0C, 0x42, 0xFD, 0x28, 0x2D, 0x98}};
    if (SUCCEEDED(m_output->QueryInterface(kIidIDXGIOutput5, reinterpret_cast<void**>(&output5))) &&
        output5 != nullptr) {
        const DXGI_FORMAT supportedFormats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = output5->DuplicateOutput1(m_device, 0, static_cast<UINT>(std::size(supportedFormats)),
                                       supportedFormats, &m_duplication);
        output5->Release();
    }
    if (FAILED(hr) || m_duplication == nullptr) {
        hr = output1->DuplicateOutput(m_device, &m_duplication);
    }
    output1->Release();
    if (FAILED(hr) || m_duplication == nullptr) {
        m_duplication = nullptr;
        return false;
    }
    DXGI_OUTDUPL_DESC duplDesc = {};
    m_duplication->GetDesc(&duplDesc);
    if (duplDesc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        m_rotation = duplDesc.Rotation;
    }
    m_captureFormat = duplDesc.ModeDesc.Format;
    m_hdrCapture = m_captureFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (m_hdrCapture) {
        m_sdrWhiteNits = querySdrWhiteNits();
        common::DiagnosticLogger::instance().logf(
            common::DiagnosticLogger::Level::Info,
            "DXGI 桌面采集模式: HDR(FP16, sdrWhite=%.1fnits) -> sRGB 色彩校准", m_sdrWhiteNits);
    } else {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Info,
                                                 "DXGI 桌面采集模式: SDR(BGRA8)");
    }
    return true;
}

// DisplayConfigGetDeviceInfo(GET_SDR_WHITE_LEVEL)：100% 运行时 GetProcAddress，零 Win10 静态导入
float DxgiFullScreenSource::querySdrWhiteNits() const {
    using GetDisplayConfigBufferSizesFn = LONG(WINAPI*)(UINT32, UINT32*, UINT32*);
    using QueryDisplayConfigFn = LONG(WINAPI*)(UINT32, UINT32*, DISPLAYCONFIG_PATH_INFO*, UINT32*,
                                               DISPLAYCONFIG_MODE_INFO*, DISPLAYCONFIG_TOPOLOGY_ID*);
    using DisplayConfigGetDeviceInfoFn = LONG(WINAPI*)(DISPLAYCONFIG_DEVICE_INFO_HEADER*);

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr || m_outputDeviceName.empty()) {
        return 200.0f;
    }
    const auto getSizes = reinterpret_cast<GetDisplayConfigBufferSizesFn>(
        GetProcAddress(user32, "GetDisplayConfigBufferSizes"));
    const auto queryConfig =
        reinterpret_cast<QueryDisplayConfigFn>(GetProcAddress(user32, "QueryDisplayConfig"));
    const auto getDeviceInfo = reinterpret_cast<DisplayConfigGetDeviceInfoFn>(
        GetProcAddress(user32, "DisplayConfigGetDeviceInfo"));
    if (getSizes == nullptr || queryConfig == nullptr || getDeviceInfo == nullptr) {
        return 200.0f;
    }

    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (getSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
        return 200.0f;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (queryConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
        ERROR_SUCCESS) {
        return 200.0f;
    }
    for (UINT32 index = 0; index < pathCount; ++index) {
        const DISPLAYCONFIG_PATH_INFO& path = paths[index];
        // 先取 source GDI 设备名，与当前采集输出（\\.\DISPLAYx）精确配对
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName = {};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = path.sourceInfo.adapterId;
        sourceName.header.id = path.sourceInfo.id;
        if (getDeviceInfo(&sourceName.header) != ERROR_SUCCESS) {
            continue;
        }
        if (m_outputDeviceName != sourceName.viewGdiDeviceName) {
            continue;
        }
        DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel = {};
        whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        whiteLevel.header.size = sizeof(whiteLevel);
        whiteLevel.header.adapterId = path.targetInfo.adapterId;
        whiteLevel.header.id = path.targetInfo.id;
        if (getDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS && whiteLevel.SDRWhiteLevel > 0) {
            return static_cast<float>(whiteLevel.SDRWhiteLevel) / 1000.0f * 80.0f;
        }
    }
    return 200.0f;
}

bool DxgiFullScreenSource::recreateDuplication() {
    if (m_duplication != nullptr) {
        m_duplication->Release();
        m_duplication = nullptr;
    }
    return createDuplication();
}

bool DxgiFullScreenSource::ensureStagingTexture(int width, int height, DXGI_FORMAT format) {
    if (width <= 0 || height <= 0 || m_device == nullptr) {
        return false;
    }
    if (m_stagingTexture != nullptr && m_stagingSize.width == width && m_stagingSize.height == height &&
        m_stagingFormat == format) {
        return true;
    }
    if (m_stagingTexture != nullptr) {
        m_stagingTexture->Release();
        m_stagingTexture = nullptr;
    }
    m_stagingSize = Size2i{};

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &m_stagingTexture);
    if (FAILED(hr) || m_stagingTexture == nullptr) {
        m_stagingTexture = nullptr;
        return false;
    }
    m_stagingSize = Size2i{width, height};
    m_stagingFormat = format;
    return true;
}

bool DxgiFullScreenSource::ensureHdrScratch(int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    if (m_hdrScratchW == width && m_hdrScratchH == height && !m_hdrBgraScratch.empty()) {
        return true;
    }
    m_hdrBgraScratch.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u, 0);
    m_hdrScratchW = width;
    m_hdrScratchH = height;
    return true;
}

bool DxgiFullScreenSource::allocateCacheBuffer() {
    m_cacheStride = alignUp(m_size.width * 4, kAlignBytes);
    const std::size_t cacheBytes =
        static_cast<std::size_t>(m_cacheStride) * static_cast<std::size_t>(m_size.height);
    m_cache = static_cast<std::uint8_t*>(_aligned_malloc(cacheBytes, kAlignBytes));
    if (m_cache == nullptr) {
        return false;
    }
    std::memset(m_cache, 0, cacheBytes);
    return true;
}

bool DxgiFullScreenSource::start() {
    m_running = m_duplication != nullptr && m_cache != nullptr;
    return m_running;
}

void DxgiFullScreenSource::stop() {
    m_running = false;
}

bool DxgiFullScreenSource::acquireFrame(VideoFrame& outFrame, int timeoutMs) {
    if (!m_running || m_duplication == nullptr) {
        return false;
    }
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(std::max(0, timeoutMs));

    DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
    IDXGIResource* desktopResource = nullptr;
    HRESULT hr = S_OK;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const UINT wait = now >= deadline ? 0u : static_cast<UINT>(deadline - now);
        hr = m_duplication->AcquireNextFrame(wait, &frameInfo, &desktopResource);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return returnCachedOrGdiFrame(outFrame);
        }
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            if (desktopResource != nullptr) {
                desktopResource->Release();
                desktopResource = nullptr;
            }
            if (!recreateDuplication()) {
                return returnCachedOrGdiFrame(outFrame);
            }
            if (GetTickCount64() >= deadline) {
                return returnCachedOrGdiFrame(outFrame);
            }
            continue;
        }
        if (FAILED(hr) || desktopResource == nullptr) {
            return returnCachedOrGdiFrame(outFrame);
        }
        // 严格过滤仅鼠标/MPO 元数据更新且无实际桌面提交的帧（LastPresentTime==0 或 AccumulatedFrames==0）
        if (frameInfo.LastPresentTime.QuadPart == 0 || frameInfo.AccumulatedFrames == 0) {
            desktopResource->Release();
            desktopResource = nullptr;
            m_duplication->ReleaseFrame();
            if (GetTickCount64() >= deadline) {
                return returnCachedOrGdiFrame(outFrame);
            }
            continue;
        }
        break;
    }

    ID3D11Texture2D* desktopTexture = nullptr;
    hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&desktopTexture));
    desktopResource->Release();
    if (FAILED(hr) || desktopTexture == nullptr) {
        m_duplication->ReleaseFrame();
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    D3D11_TEXTURE2D_DESC srcDesc = {};
    desktopTexture->GetDesc(&srcDesc);
    const int texW = static_cast<int>(srcDesc.Width);
    const int texH = static_cast<int>(srcDesc.Height);
    const DXGI_FORMAT frameFormat = srcDesc.Format;
    const bool frameHdr = frameFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;

    int boxX = 0, boxY = 0, boxW = 0, boxH = 0;
    DXGI_MODE_ROTATION effectiveRotation = DXGI_MODE_ROTATION_IDENTITY;
    computeTextureCropBox(m_monitorWidth, m_monitorHeight, texW, texH, m_rotation,
                          m_cropX, m_cropY, m_cropWidth, m_cropHeight,
                          boxX, boxY, boxW, boxH, effectiveRotation);

    if (boxX < 0 || boxY < 0 || boxW <= 0 || boxH <= 0 || boxX + boxW > texW || boxY + boxH > texH ||
        !ensureStagingTexture(boxW, boxH, frameFormat) || (frameHdr && !ensureHdrScratch(boxW, boxH))) {
        desktopTexture->Release();
        m_duplication->ReleaseFrame();
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    D3D11_BOX srcBox = {};
    srcBox.left = static_cast<UINT>(boxX);
    srcBox.top = static_cast<UINT>(boxY);
    srcBox.front = 0;
    srcBox.right = static_cast<UINT>(boxX + boxW);
    srcBox.bottom = static_cast<UINT>(boxY + boxH);
    srcBox.back = 1;
    m_context->CopySubresourceRegion(m_stagingTexture, 0, 0, 0, 0, desktopTexture, 0, &srcBox);
    desktopTexture->Release();

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = m_context->Map(m_stagingTexture, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        m_duplication->ReleaseFrame();
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    if (frameHdr) {
        // scRGB FP16 → 64 KB LUT → sRGB BGRA32（消除逐像素 pow），再按旋转模式还原到缓存
        ensureHdrLut(m_sdrWhiteNits);
        const auto* srcRows = static_cast<const std::uint8_t*>(mapped.pData);
        for (int row = 0; row < boxH; ++row) {
            convertFp16RowToBgra(
                reinterpret_cast<const std::uint16_t*>(
                    srcRows + static_cast<std::size_t>(row) * static_cast<std::size_t>(mapped.RowPitch)),
                m_hdrBgraScratch.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(boxW) * 4u,
                boxW);
        }
        copyAndUnrotateBgra(m_hdrBgraScratch.data(), boxW * 4, boxW, boxH, effectiveRotation,
                            m_cache, m_cacheStride, m_size.width, m_size.height);
    } else {
        copyAndUnrotateBgra(static_cast<const std::uint8_t*>(mapped.pData),
                            static_cast<int>(mapped.RowPitch), boxW, boxH, effectiveRotation,
                            m_cache, m_cacheStride, m_size.width, m_size.height);
    }
    m_context->Unmap(m_stagingTexture, 0);
    m_duplication->ReleaseFrame();
    m_hasCachedFrame = true;
    return fillOutput(outFrame);
}

bool DxgiFullScreenSource::returnCachedOrGdiFrame(VideoFrame& outFrame) {
    if (m_hasCachedFrame) {
        return fillOutput(outFrame);
    }
    if (!captureInitialGdiFrame()) {
        return false;
    }
    return fillOutput(outFrame);
}

// 静止桌面下 DXGI 可能长时间无提交帧：用 GDI 抓一帧真实画面，避免录制等待 500ms 或写出黑帧
bool DxgiFullScreenSource::captureInitialGdiFrame() {
    if (m_cache == nullptr || m_cacheStride <= 0 || m_size.width <= 0 || m_size.height <= 0) {
        return false;
    }
    HDC screenDc = ::GetDC(nullptr);
    if (screenDc == nullptr) {
        return false;
    }
    HDC memoryDc = ::CreateCompatibleDC(screenDc);
    if (memoryDc == nullptr) {
        ::ReleaseDC(nullptr, screenDc);
        return false;
    }
    BITMAPINFO bitmapInfo = {};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = m_size.width;
    bitmapInfo.bmiHeader.biHeight = -m_size.height;  // 自顶向下，与 BGRA 缓存行序一致
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = ::CreateDIBSection(memoryDc, &bitmapInfo, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        if (bitmap != nullptr) {
            ::DeleteObject(bitmap);
        }
        ::DeleteDC(memoryDc);
        ::ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ previous = ::SelectObject(memoryDc, bitmap);
    const BOOL copied = ::BitBlt(memoryDc, 0, 0, m_size.width, m_size.height, screenDc, m_monitorLeft + m_cropX,
                                 m_monitorTop + m_cropY, SRCCOPY);
    ::SelectObject(memoryDc, previous);
    if (copied != FALSE) {
        const std::size_t rowBytes = static_cast<std::size_t>(m_size.width) * 4u;
        for (int row = 0; row < m_size.height; ++row) {
            std::memcpy(m_cache + static_cast<std::size_t>(row) * static_cast<std::size_t>(m_cacheStride),
                        static_cast<const std::uint8_t*>(bits) + static_cast<std::size_t>(row) * rowBytes, rowBytes);
        }
        m_hasCachedFrame = true;
    }
    ::DeleteObject(bitmap);
    ::DeleteDC(memoryDc);
    ::ReleaseDC(nullptr, screenDc);
    return copied != FALSE;
}

bool DxgiFullScreenSource::fillOutput(VideoFrame& outFrame) {
    if (m_cache == nullptr) {
        return false;
    }
    const int sourceStride = m_size.width * 4;
    const bool useCallerBuffer = outFrame.data[0] != nullptr && outFrame.linesize[0] >= sourceStride &&
                                 outFrame.width == m_size.width && outFrame.height == m_size.height;
    outFrame.width = m_size.width;
    outFrame.height = m_size.height;
    outFrame.format = PixelFormat::Bgra32;
    outFrame.gpuTexture = m_stagingTexture;
    if (useCallerBuffer) {
        for (int row = 0; row < m_size.height; ++row) {
            std::memcpy(
                outFrame.data[0] + static_cast<std::size_t>(row) * static_cast<std::size_t>(outFrame.linesize[0]),
                m_cache + static_cast<std::size_t>(row) * static_cast<std::size_t>(m_cacheStride),
                static_cast<std::size_t>(sourceStride));
        }
    } else {
        outFrame.data[0] = m_cache;
        outFrame.linesize[0] = m_cacheStride;
    }
    return true;
}

void DxgiFullScreenSource::releaseAll() {
    m_running = false;
    m_hasCachedFrame = false;
    m_captureFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    m_stagingFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    m_hdrCapture = false;
    m_sdrWhiteNits = 200.0f;
    m_hdrLutNits = -1.0f;
    m_hdrBgraScratch.clear();
    m_hdrScratchW = 0;
    m_hdrScratchH = 0;
    m_outputDeviceName.clear();
    m_monitorWidth = 0;
    m_monitorHeight = 0;
    m_rotation = DXGI_MODE_ROTATION_IDENTITY;
    m_cropX = 0;
    m_cropY = 0;
    m_cropWidth = 0;
    m_cropHeight = 0;
    if (m_cache != nullptr) {
        _aligned_free(m_cache);
        m_cache = nullptr;
    }
    m_cacheStride = 0;
    if (m_stagingTexture != nullptr) {
        m_stagingTexture->Release();
        m_stagingTexture = nullptr;
    }
    m_stagingSize = Size2i{};
    if (m_duplication != nullptr) {
        m_duplication->Release();
        m_duplication = nullptr;
    }
    if (m_context != nullptr) {
        m_context->Release();
        m_context = nullptr;
    }
    if (m_device != nullptr) {
        m_device->Release();
        m_device = nullptr;
    }
    if (m_output != nullptr) {
        m_output->Release();
        m_output = nullptr;
    }
    if (m_adapter != nullptr) {
        m_adapter->Release();
        m_adapter = nullptr;
    }
    if (m_factory != nullptr) {
        m_factory->Release();
        m_factory = nullptr;
    }
    m_size = Size2i{};
    m_luid = AdapterLuid{};
}

}  // namespace wpsrecorder::core
