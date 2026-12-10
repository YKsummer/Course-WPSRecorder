#include "layers/TextWatermarkLayer.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace wpsrecorder::core {
namespace {

constexpr int kRasterPadding = 2;

std::wstring utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return std::wstring();
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string formatClock(std::int64_t ptsMs) {
    const std::int64_t totalSeconds = ptsMs > 0 ? ptsMs / 1000 : 0;
    const int hours = static_cast<int>((totalSeconds / 3600) % 100);
    const int minutes = static_cast<int>((totalSeconds / 60) % 60);
    const int seconds = static_cast<int>(totalSeconds % 60);
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d", hours, minutes, seconds);
    return std::string(buffer);
}

std::string formatDate() {
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    char buffer[16] = {};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", static_cast<int>(now.wYear),
                  static_cast<int>(now.wMonth), static_cast<int>(now.wDay));
    return std::string(buffer);
}

void replaceAll(std::string& text, const std::string& token, const std::string& replacement) {
    std::string::size_type position = 0;
    while ((position = text.find(token, position)) != std::string::npos) {
        text.replace(position, token.size(), replacement);
        position += replacement.size();
    }
}

ColorRgba readColor(const CoreJson& object, const char* key, const ColorRgba& fallback) {
    const CoreJson* value = object.find(key);
    if (value == nullptr || !value->isObject()) {
        return fallback;
    }
    ColorRgba color = fallback;
    const auto readChannel = [&value](const char* channelKey, std::uint8_t defaultValue) -> std::uint8_t {
        const CoreJson* channel = value->find(channelKey);
        if (channel == nullptr || !channel->isNumber()) {
            return defaultValue;
        }
        return static_cast<std::uint8_t>(std::clamp<std::int64_t>(channel->asInt64(), 0, 255));
    };
    color.r = readChannel("r", color.r);
    color.g = readChannel("g", color.g);
    color.b = readChannel("b", color.b);
    color.a = readChannel("a", color.a);
    return color;
}

CoreJson writeColor(const ColorRgba& color) {
    CoreJson json = CoreJson::makeObject();
    json.set("r", CoreJson(static_cast<std::int64_t>(color.r)));
    json.set("g", CoreJson(static_cast<std::int64_t>(color.g)));
    json.set("b", CoreJson(static_cast<std::int64_t>(color.b)));
    json.set("a", CoreJson(static_cast<std::int64_t>(color.a)));
    return json;
}

}  // namespace

TextWatermarkLayer::TextWatermarkLayer(std::string id) : m_id(std::move(id)) {}

void TextWatermarkLayer::setTextTemplate(std::string text) {
    if (text != m_textTemplate) {
        m_textTemplate = std::move(text);
        m_dirty = true;
    }
}

void TextWatermarkLayer::setTextColor(const ColorRgba& color) {
    // 同值不置脏：拖拽帧的 buildLayers 会反复同步颜色，无差别置脏等于每帧重光栅化
    if (color.r == m_textColor.r && color.g == m_textColor.g && color.b == m_textColor.b &&
        color.a == m_textColor.a) {
        return;
    }
    m_textColor = color;
    m_dirty = true;
}

void TextWatermarkLayer::setBackgroundColor(const ColorRgba& color) {
    if (color.r == m_backgroundColor.r && color.g == m_backgroundColor.g && color.b == m_backgroundColor.b &&
        color.a == m_backgroundColor.a) {
        return;
    }
    m_backgroundColor = color;
    m_dirty = true;
}

void TextWatermarkLayer::setFontSize(int pixelHeight) {
    const int clamped = std::clamp(pixelHeight, 8, 512);
    if (clamped != m_fontSize) {
        m_fontSize = clamped;
        m_dirty = true;
    }
}

void TextWatermarkLayer::setOpacity(float opacity) {
    m_opacity = std::clamp(opacity, 0.0f, 1.0f);
}

std::string TextWatermarkLayer::expandText(std::int64_t ptsMs) const {
    std::string text = m_textTemplate;
    replaceAll(text, "{TIME}", formatClock(ptsMs));
    replaceAll(text, "{DATE}", formatDate());
    return text;
}

bool TextWatermarkLayer::rasterize(const std::string& text) {
    const std::wstring wide = utf8ToWide(text);
    if (wide.empty()) {
        return false;
    }

    HDC memoryDc = CreateCompatibleDC(nullptr);
    if (memoryDc == nullptr) {
        return false;
    }
    HFONT font = CreateFontW(-m_fontSize, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    if (font == nullptr) {
        DeleteDC(memoryDc);
        return false;
    }
    HGDIOBJ oldFont = SelectObject(memoryDc, font);

    RECT measure = {0, 0, 0, 0};
    DrawTextW(memoryDc, wide.c_str(), static_cast<int>(wide.size()), &measure,
              DT_CALCRECT | DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    const int rasterWidth = static_cast<int>(measure.right - measure.left) + kRasterPadding * 2;
    const int rasterHeight = static_cast<int>(measure.bottom - measure.top) + kRasterPadding * 2;
    if (rasterWidth <= 0 || rasterHeight <= 0) {
        SelectObject(memoryDc, oldFont);
        DeleteObject(font);
        DeleteDC(memoryDc);
        return false;
    }

    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = rasterWidth;
    info.bmiHeader.biHeight = -rasterHeight;  // 自顶向下，与 BGRA32 输出一致
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memoryDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) {
        if (dib != nullptr) {
            DeleteObject(dib);
        }
        SelectObject(memoryDc, oldFont);
        DeleteObject(font);
        DeleteDC(memoryDc);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(memoryDc, dib);
    std::memset(bits, 0, static_cast<std::size_t>(rasterWidth) * static_cast<std::size_t>(rasterHeight) * 4u);

    // 白字 + 透明背景：DIB 的 R 通道即字形抗锯齿覆盖率（灰度遮罩）
    SetBkMode(memoryDc, TRANSPARENT);
    SetTextColor(memoryDc, RGB(255, 255, 255));
    RECT drawRect = {kRasterPadding, kRasterPadding, rasterWidth - kRasterPadding, rasterHeight - kRasterPadding};
    DrawTextW(memoryDc, wide.c_str(), static_cast<int>(wide.size()), &drawRect,
              DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);

    m_rasterPixels.assign(static_cast<std::size_t>(rasterWidth) * static_cast<std::size_t>(rasterHeight) * 4u, 0);
    const auto* maskPixels = static_cast<const std::uint8_t*>(bits);
    const int textAlphaBase = m_textColor.a;
    const int bgAlpha = m_backgroundColor.a;
    for (int index = 0; index < rasterWidth * rasterHeight; ++index) {
        const int glyphAlpha = maskPixels[static_cast<std::size_t>(index) * 4u + 2u];
        const int foregroundAlpha = glyphAlpha * textAlphaBase / 255;
        const int backgroundAlpha = bgAlpha * (255 - foregroundAlpha) / 255;
        const int outputAlpha = foregroundAlpha + backgroundAlpha;
        std::uint8_t* target = m_rasterPixels.data() + static_cast<std::size_t>(index) * 4u;
        if (outputAlpha <= 0) {
            continue;  // 全透明像素保持 0
        }
        const auto composite = [&](int foreground, int background) {
            const int premultiplied = foreground * foregroundAlpha + background * backgroundAlpha;
            return static_cast<std::uint8_t>(std::clamp(premultiplied / outputAlpha, 0, 255));
        };
        target[0] = composite(m_textColor.b, m_backgroundColor.b);
        target[1] = composite(m_textColor.g, m_backgroundColor.g);
        target[2] = composite(m_textColor.r, m_backgroundColor.r);
        target[3] = static_cast<std::uint8_t>(std::clamp(outputAlpha, 0, 255));
    }

    SelectObject(memoryDc, oldBitmap);
    DeleteObject(dib);
    SelectObject(memoryDc, oldFont);
    DeleteObject(font);
    DeleteDC(memoryDc);

    m_rasterWidth = rasterWidth;
    m_rasterHeight = rasterHeight;
    m_cachedText = text;
    ++m_rasterCount;
    m_dirty = false;
    return true;
}

bool TextWatermarkLayer::renderCpu(CpuSurface& canvas, std::int64_t ptsMs) {
    bool visible = false;
    RectF bounds;
    float opacity = 1.0f;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        visible = m_visible;
        bounds = m_bounds;
        opacity = m_opacity;
    }
    if (!visible || !canvas.isValid()) {
        return false;
    }
    const std::string text = expandText(ptsMs);
    // 仅当属性脏或展开文本变化（如秒数跳变）时才重新光栅化，同秒其余帧零 GDI 绘制
    if (m_dirty || text != m_cachedText || m_rasterPixels.empty()) {
        if (!rasterize(text)) {
            return false;
        }
    }
    const RectI dstRect = normalizedRectToPixels(bounds, canvas.width, canvas.height);
    if (dstRect.width <= 0 || dstRect.height <= 0) {
        return false;
    }
    return canvas.blitBgraAlpha(m_rasterPixels.data(), m_rasterWidth, m_rasterHeight, m_rasterWidth * 4, dstRect,
                                opacity);
}

CoreJson TextWatermarkLayer::serialize() const {
    CoreJson json = serializeLayerCommon(m_id, layerType(), m_displayName, m_zOrder, m_visible, m_bounds);
    json.set("text", CoreJson(m_textTemplate));
    json.set("textColor", writeColor(m_textColor));
    json.set("backgroundColor", writeColor(m_backgroundColor));
    json.set("fontSize", CoreJson(m_fontSize));
    json.set("opacity", CoreJson(static_cast<double>(m_opacity)));
    return json;
}

bool TextWatermarkLayer::deserialize(const CoreJson& json) {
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
    const CoreJson* textValue = json.find("text");
    const CoreJson* fontSizeValue = json.find("fontSize");
    const CoreJson* opacityValue = json.find("opacity");
    m_id = std::move(id);
    m_displayName = std::move(displayName);
    m_zOrder = zOrder;
    m_visible = visible;
    m_bounds = bounds;
    m_textTemplate = (textValue != nullptr && textValue->isString()) ? textValue->asString() : std::string("REC {TIME}");
    m_textColor = readColor(json, "textColor", ColorRgba{255, 255, 255, 255});
    m_backgroundColor = readColor(json, "backgroundColor", ColorRgba{0, 0, 0, 0});
    m_fontSize = (fontSizeValue != nullptr && fontSizeValue->isNumber())
                     ? std::clamp(static_cast<int>(fontSizeValue->asInt64()), 8, 512)
                     : 28;
    m_opacity = (opacityValue != nullptr && opacityValue->isNumber())
                    ? std::clamp(static_cast<float>(opacityValue->asDouble()), 0.0f, 1.0f)
                    : 1.0f;
    m_dirty = true;
    return true;
}

}  // namespace wpsrecorder::core
