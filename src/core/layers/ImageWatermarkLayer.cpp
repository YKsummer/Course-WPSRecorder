#include "layers/ImageWatermarkLayer.h"

#include <windows.h>

#include <wincodec.h>

#include <algorithm>
#include <cstring>

#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

constexpr std::uint64_t kMaxImageBytes = 10ull * 1024ull * 1024ull;
constexpr int kMaxImageDimension = 4096;

std::string wideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

// 读取已经通过 SecureFileGuard 校验的文件句柄内存字节（避免路径被替换后的二次打开）
bool readValidatedFileBytes(HANDLE file, std::vector<std::uint8_t>& outBytes) {
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
        return false;
    }
    outBytes.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < outBytes.size()) {
        DWORD read = 0;
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(outBytes.size() - offset, 1u << 20));
        if (!ReadFile(file, outBytes.data() + offset, request, &read, nullptr) || read == 0) {
            return false;
        }
        offset += read;
    }
    return true;
}

bool decodeWithWic(const std::vector<std::uint8_t>& encodedBytes, std::vector<std::uint8_t>& outPixels,
                   Size2i& outSize) {
    const HRESULT initResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninitialize = (initResult == S_OK);
    if (FAILED(initResult) && initResult != RPC_E_CHANGED_MODE) {
        return false;
    }

    bool success = false;
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;

    do {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory)))) {
            break;
        }
        if (FAILED(factory->CreateStream(&stream))) {
            break;
        }
        if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(encodedBytes.data()),
                                                static_cast<DWORD>(encodedBytes.size())))) {
            break;
        }
        if (FAILED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
            break;
        }
        if (FAILED(decoder->GetFrame(0, &frame))) {
            break;
        }
        UINT pixelWidth = 0;
        UINT pixelHeight = 0;
        if (FAILED(frame->GetSize(&pixelWidth, &pixelHeight)) || pixelWidth == 0 || pixelHeight == 0 ||
            pixelWidth > static_cast<UINT>(kMaxImageDimension) || pixelHeight > static_cast<UINT>(kMaxImageDimension)) {
            break;
        }
        if (FAILED(factory->CreateFormatConverter(&converter))) {
            break;
        }
        if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                         WICBitmapPaletteTypeCustom))) {
            break;
        }
        outSize.width = static_cast<int>(pixelWidth);
        outSize.height = static_cast<int>(pixelHeight);
        outPixels.assign(static_cast<std::size_t>(pixelWidth) * pixelHeight * 4u, 0);
        if (FAILED(converter->CopyPixels(nullptr, pixelWidth * 4u, static_cast<UINT>(outPixels.size()),
                                         outPixels.data()))) {
            break;
        }
        success = true;
    } while (false);

    if (converter != nullptr) {
        converter->Release();
    }
    if (frame != nullptr) {
        frame->Release();
    }
    if (decoder != nullptr) {
        decoder->Release();
    }
    if (stream != nullptr) {
        stream->Release();
    }
    if (factory != nullptr) {
        factory->Release();
    }
    if (needUninitialize) {
        CoUninitialize();
    }
    return success;
}

}  // namespace

ImageWatermarkLayer::ImageWatermarkLayer(std::string id) : m_id(std::move(id)) {}

bool ImageWatermarkLayer::loadFromFile(const std::wstring& filePath) {
    const std::string utf8Path = wideToUtf8(filePath);
    if (utf8Path.empty()) {
        return false;
    }
    if (common::SecureFileGuard::isUnsafeOrDevicePath(filePath)) {
        return false;
    }

    common::UniqueHandle file =
        common::SecureFileGuard::openValidatedLocalFile(filePath, kMaxImageBytes, common::FileShareMode::ReadOnlyStrict);
    if (!file.isValid()) {
        return false;
    }
    std::vector<std::uint8_t> encodedBytes;
    if (!readValidatedFileBytes(file.get(), encodedBytes)) {
        return false;
    }

    std::vector<std::uint8_t> pixels;
    Size2i size;
    if (!decodeWithWic(encodedBytes, pixels, size)) {
        return false;
    }

    m_pixels = std::move(pixels);
    m_imageSize = size;
    m_imagePath = utf8Path;
    m_dirty = true;
    return true;
}

void ImageWatermarkLayer::setOpacity(float opacity) {
    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
    if (clamped != m_opacity) {
        m_opacity = clamped;
        m_dirty = true;
    }
}

bool ImageWatermarkLayer::rebuildScaledCache(int targetWidth, int targetHeight) {
    if (targetWidth <= 0 || targetHeight <= 0 || m_pixels.empty()) {
        return false;
    }
    m_scaledPixels.assign(static_cast<std::size_t>(targetWidth) * static_cast<std::size_t>(targetHeight) * 4u, 0);
    CpuSurface surface;
    surface.bgraData = m_scaledPixels.data();
    surface.width = targetWidth;
    surface.height = targetHeight;
    surface.stride = targetWidth * 4;
    surface.clear(ColorRgba{0, 0, 0, 0});
    if (!surface.blitBgraAlpha(m_pixels.data(), m_imageSize.width, m_imageSize.height, m_imageSize.width * 4,
                               RectI{0, 0, targetWidth, targetHeight}, 1.0f)) {
        return false;
    }
    m_scaledWidth = targetWidth;
    m_scaledHeight = targetHeight;
    return true;
}

bool ImageWatermarkLayer::renderCpu(CpuSurface& canvas, std::int64_t ptsMs) {
    (void)ptsMs;
    bool visible = false;
    RectF bounds;
    float opacity = 1.0f;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        visible = m_visible;
        bounds = m_bounds;
        opacity = m_opacity;
    }
    if (!visible || m_pixels.empty() || !canvas.isValid()) {
        return false;
    }
    const RectI dstRect = normalizedRectToPixels(bounds, canvas.width, canvas.height);
    if (dstRect.width <= 0 || dstRect.height <= 0) {
        return false;
    }
    if (m_dirty || m_scaledWidth != dstRect.width || m_scaledHeight != dstRect.height) {
        if (!rebuildScaledCache(dstRect.width, dstRect.height)) {
            return false;
        }
        ++m_uploadOrRasterCount;
        m_dirty = false;
    }
    return canvas.blitBgraAlpha(m_scaledPixels.data(), m_scaledWidth, m_scaledHeight, m_scaledWidth * 4, dstRect,
                                opacity);
}

CoreJson ImageWatermarkLayer::serialize() const {
    CoreJson json = serializeLayerCommon(m_id, layerType(), m_displayName, m_zOrder, m_visible, m_bounds);
    json.set("opacity", CoreJson(static_cast<double>(m_opacity)));
    json.set("imagePath", CoreJson(m_imagePath));
    json.set("imageWidth", CoreJson(m_imageSize.width));
    json.set("imageHeight", CoreJson(m_imageSize.height));
    return json;
}

bool ImageWatermarkLayer::deserialize(const CoreJson& json) {
    std::string id;
    std::string type;
    std::string displayName;
    int zOrder = 0;
    bool visible = true;
    RectF bounds;
    if (!deserializeLayerCommon(json, id, type, displayName, zOrder, visible, bounds)) {
        return false;
    }
    if (type != layerType()) {
        return false;
    }
    const CoreJson* opacityValue = json.find("opacity");
    const CoreJson* pathValue = json.find("imagePath");
    m_id = std::move(id);
    m_displayName = std::move(displayName);
    m_zOrder = zOrder;
    m_visible = visible;
    m_bounds = bounds;
    m_opacity = (opacityValue != nullptr && opacityValue->isNumber())
                    ? std::clamp(static_cast<float>(opacityValue->asDouble()), 0.0f, 1.0f)
                    : 1.0f;
    m_imagePath = (pathValue != nullptr && pathValue->isString()) ? pathValue->asString() : std::string();
    m_dirty = true;
    return true;
}

}  // namespace wpsrecorder::core
