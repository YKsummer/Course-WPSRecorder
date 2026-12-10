#include "layers/CursorClickHighlightLayer.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace wpsrecorder::core {
namespace {

constexpr std::int64_t kPulseDurationMs = 340;
constexpr float kStartRadiusPx = 6.0f;
constexpr float kRingThicknessPx = 3.0f;

// 单通道 SrcOver 混合（源已按 alpha 预乘权重）
inline void blendPixel(std::uint8_t* dst, const ColorRgba& color, int alpha) {
    if (alpha <= 0) {
        return;
    }
    if (alpha >= 255) {
        dst[0] = color.b;
        dst[1] = color.g;
        dst[2] = color.r;
        dst[3] = 255;
        return;
    }
    const int inverse = 255 - alpha;
    dst[0] = static_cast<std::uint8_t>((static_cast<int>(color.b) * alpha + dst[0] * inverse + 127) / 255);
    dst[1] = static_cast<std::uint8_t>((static_cast<int>(color.g) * alpha + dst[1] * inverse + 127) / 255);
    dst[2] = static_cast<std::uint8_t>((static_cast<int>(color.r) * alpha + dst[2] * inverse + 127) / 255);
    dst[3] = static_cast<std::uint8_t>((255 * alpha + dst[3] * inverse + 127) / 255);
}

CoreJson writeColor(const ColorRgba& color) {
    CoreJson json = CoreJson::makeObject();
    json.set("r", CoreJson(static_cast<std::int64_t>(color.r)));
    json.set("g", CoreJson(static_cast<std::int64_t>(color.g)));
    json.set("b", CoreJson(static_cast<std::int64_t>(color.b)));
    json.set("a", CoreJson(static_cast<std::int64_t>(color.a)));
    return json;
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

}  // namespace

CursorClickHighlightLayer::CursorClickHighlightLayer() = default;

void CursorClickHighlightLayer::setSourceDesktopRect(int left, int top, int width, int height) {
    m_srcLeft = left;
    m_srcTop = top;
    m_srcWidth = std::max(0, width);
    m_srcHeight = std::max(0, height);
}

void CursorClickHighlightLayer::setHighlightStyle(ColorRgba color, int maxRadiusPx) {
    m_color = color;
    m_maxRadiusPx = std::clamp(maxRadiusPx, 8, 96);
}

void CursorClickHighlightLayer::triggerPulseAtNormalized(float normX, float normY, std::int64_t ptsMs) {
    if (normX < 0.0f || normX > 1.0f || normY < 0.0f || normY > 1.0f) {
        return;
    }
    if (m_pulses.size() >= 12) {
        m_pulses.erase(m_pulses.begin());  // 极端连点防溢出
    }
    ClickPulse pulse;
    pulse.normX = normX;
    pulse.normY = normY;
    pulse.startPtsMs = ptsMs;
    pulse.color = m_color;
    m_pulses.push_back(pulse);
}

// 按键上升沿检测：按下瞬间记录光标位置，左键科技蓝、右键琥珀金
void CursorClickHighlightLayer::pollMouseClick(std::int64_t ptsMs) {
    if (m_srcWidth <= 0 || m_srcHeight <= 0) {
        return;
    }
    const bool leftDown = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool rightDown = (::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
    const bool leftPressed = leftDown && !m_prevLeftDown;
    const bool rightPressed = rightDown && !m_prevRightDown;
    m_prevLeftDown = leftDown;
    m_prevRightDown = rightDown;
    if (!leftPressed && !rightPressed) {
        return;
    }
    POINT cursor = {0, 0};
    if (::GetCursorPos(&cursor) == FALSE) {
        return;
    }
    const float normX = static_cast<float>(cursor.x - m_srcLeft) / static_cast<float>(m_srcWidth);
    const float normY = static_cast<float>(cursor.y - m_srcTop) / static_cast<float>(m_srcHeight);
    if (normX < 0.0f || normX > 1.0f || normY < 0.0f || normY > 1.0f) {
        return;  // 光标不在采集区域内：不画（避免圆环钉在画面边缘）
    }
    if (m_pulses.size() >= 12) {
        m_pulses.erase(m_pulses.begin());
    }
    ClickPulse pulse;
    pulse.normX = normX;
    pulse.normY = normY;
    pulse.startPtsMs = ptsMs;
    pulse.color = leftPressed ? m_color : ColorRgba{245, 158, 11, 220};
    m_pulses.push_back(pulse);
}

// 抗锯齿圆环：仅遍历包围盒，单像素双边缘渐变，整层耗时 < 0.05 ms
void CursorClickHighlightLayer::drawRing(CpuSurface& canvas, int cx, int cy, float radius, float thickness,
                                         ColorRgba color, float alphaScale) {
    if (!canvas.isValid() || radius <= 0.0f || alphaScale <= 0.0f) {
        return;
    }
    const float halfThickness = std::max(0.5f, thickness * 0.5f);
    const float outer = radius + halfThickness + 1.0f;
    const float inner = std::max(0.0f, radius - halfThickness - 1.0f);
    const int extent = static_cast<int>(std::ceil(outer));
    const int minX = std::max(0, cx - extent);
    const int maxX = std::min(canvas.width - 1, cx + extent);
    const int minY = std::max(0, cy - extent);
    const int maxY = std::min(canvas.height - 1, cy + extent);
    for (int y = minY; y <= maxY; ++y) {
        std::uint8_t* row = canvas.bgraData + static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas.stride);
        const float dy = static_cast<float>(y) + 0.5f - static_cast<float>(cy);
        for (int x = minX; x <= maxX; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - static_cast<float>(cx);
            const float distance = std::sqrt(dx * dx + dy * dy);
            float coverage = 1.0f;
            if (distance > outer - 1.0f) {
                coverage *= std::clamp(outer - distance, 0.0f, 1.0f);
            }
            if (distance < inner + 1.0f) {
                coverage *= std::clamp(distance - inner, 0.0f, 1.0f);
            }
            if (coverage <= 0.0f) {
                continue;
            }
            const int alpha = static_cast<int>(static_cast<float>(color.a) * alphaScale * coverage + 0.5f);
            blendPixel(row + static_cast<std::size_t>(x) * 4u, color, alpha);
        }
    }
}

bool CursorClickHighlightLayer::cacheCursorBitmap(void* hcursor) {
    if (hcursor == nullptr) {
        return false;
    }
    if (hcursor == m_cachedCursorHandle && !m_cachedCursorBgra.empty() && m_cachedCursorW > 0 &&
        m_cachedCursorH > 0) {
        return true;
    }
    m_cachedCursorHandle = hcursor;
    m_cachedCursorW = 0;
    m_cachedCursorH = 0;
    m_cachedHotspotX = 0;
    m_cachedHotspotY = 0;
    m_cachedIsMonochrome = false;
    m_cachedCursorBgra.clear();

    ICONINFO iconInfo{};
    if (::GetIconInfo(static_cast<HCURSOR>(hcursor), &iconInfo) == FALSE) {
        return false;
    }
    struct IconGuard {
        ICONINFO& info;
        ~IconGuard() {
            if (info.hbmColor != nullptr) {
                ::DeleteObject(info.hbmColor);
            }
            if (info.hbmMask != nullptr) {
                ::DeleteObject(info.hbmMask);
            }
        }
    } guard{iconInfo};

    m_cachedHotspotX = static_cast<int>(iconInfo.xHotspot);
    m_cachedHotspotY = static_cast<int>(iconInfo.yHotspot);

    const bool isMonochrome = (iconInfo.hbmColor == nullptr && iconInfo.hbmMask != nullptr);
    BITMAP bm{};
    const HBITMAP probeBmp = iconInfo.hbmColor != nullptr ? iconInfo.hbmColor : iconInfo.hbmMask;
    if (probeBmp == nullptr || ::GetObjectW(probeBmp, sizeof(BITMAP), &bm) == 0) {
        return false;
    }
    const int width = std::clamp(static_cast<int>(bm.bmWidth), 1, 128);
    const int rawHeight = std::abs(static_cast<int>(bm.bmHeight));
    const int height = std::clamp(isMonochrome ? (rawHeight / 2) : rawHeight, 1, 128);
    if (width <= 0 || height <= 0) {
        return false;
    }

    HDC screenDc = ::GetDC(nullptr);
    HDC memDc = ::CreateCompatibleDC(screenDc);
    if (screenDc != nullptr) {
        ::ReleaseDC(nullptr, screenDc);
    }
    if (memDc == nullptr) {
        return false;
    }
    struct DcGuard {
        HDC dc;
        ~DcGuard() {
            if (dc != nullptr) {
                ::DeleteDC(dc);
            }
        }
    } dcGuard{memDc};

    if (isMonochrome) {
        // 单色 XOR 光标（如文本 I-beam）：上半区 AND 掩码、下半区 XOR 掩码
        const int fullH = height * 2;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -fullH;  // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        std::vector<std::uint8_t> maskBits(static_cast<std::size_t>(width) * static_cast<std::size_t>(fullH) * 4u, 0);
        if (::GetDIBits(memDc, iconInfo.hbmMask, 0, static_cast<UINT>(fullH), maskBits.data(), &bmi,
                        DIB_RGB_COLORS) == 0) {
            return false;
        }
        m_cachedIsMonochrome = true;
        m_cachedCursorW = width;
        m_cachedCursorH = height;
        m_cachedCursorBgra.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t andIdx =
                    (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4u;
                const std::size_t xorIdx =
                    (static_cast<std::size_t>(y + height) * static_cast<std::size_t>(width) +
                     static_cast<std::size_t>(x)) *
                    4u;
                const bool andBit = (maskBits[andIdx] != 0 || maskBits[andIdx + 1] != 0 || maskBits[andIdx + 2] != 0);
                const bool xorBit = (maskBits[xorIdx] != 0 || maskBits[xorIdx + 1] != 0 || maskBits[xorIdx + 2] != 0);
                std::uint8_t mode = 0;  // 0 = 透明（AND=1, XOR=0）
                if (!andBit && !xorBit) {
                    mode = 1;  // 纯黑
                } else if (!andBit && xorBit) {
                    mode = 2;  // 纯白
                } else if (andBit && xorBit) {
                    mode = 3;  // XOR 反色（如 I-beam 细竖线）
                }
                m_cachedCursorBgra[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                   static_cast<std::size_t>(x)] = mode;
            }
        }
        return true;
    }

    // 彩色光标（Win10/11 箭头/手型/调整大小等）：32 位 DIB + DrawIconEx
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* dibBits = nullptr;
    HBITMAP dib = ::CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (dib == nullptr || dibBits == nullptr) {
        if (dib != nullptr) {
            ::DeleteObject(dib);
        }
        return false;
    }
    HGDIOBJ oldObj = ::SelectObject(memDc, dib);
    const std::size_t byteCount =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
    std::memset(dibBits, 0, byteCount);
    ::DrawIconEx(memDc, 0, 0, static_cast<HCURSOR>(hcursor), width, height, 0, nullptr, DI_NORMAL);
    ::SelectObject(memDc, oldObj);

    m_cachedIsMonochrome = false;
    m_cachedCursorW = width;
    m_cachedCursorH = height;
    m_cachedCursorBgra.resize(byteCount);
    std::memcpy(m_cachedCursorBgra.data(), dibBits, byteCount);
    ::DeleteObject(dib);

    // 部分老式彩色光标 DrawIconEx 后 Alpha 通道全为 0：从 hbmMask 补全不透明区域 Alpha=255
    bool anyAlpha = false;
    for (std::size_t i = 3; i < byteCount; i += 4) {
        if (m_cachedCursorBgra[i] != 0) {
            anyAlpha = true;
            break;
        }
    }
    if (!anyAlpha && iconInfo.hbmMask != nullptr) {
        std::vector<std::uint8_t> maskBits(byteCount, 0);
        if (::GetDIBits(memDc, iconInfo.hbmMask, 0, static_cast<UINT>(height), maskBits.data(), &bmi,
                        DIB_RGB_COLORS) != 0) {
            for (std::size_t i = 0; i < byteCount; i += 4) {
                const bool transparent = (maskBits[i] != 0 && maskBits[i + 1] != 0 && maskBits[i + 2] != 0);
                m_cachedCursorBgra[i + 3] = transparent ? 0 : 255;
            }
        }
    }
    return true;
}

bool CursorClickHighlightLayer::drawCachedCursor(CpuSurface& canvas, int canvasX, int canvasY, float scaleX,
                                                 float scaleY) const {
    if (!canvas.isValid() || m_cachedCursorW <= 0 || m_cachedCursorH <= 0 || m_cachedCursorBgra.empty()) {
        return false;
    }
    const float sx = std::clamp(scaleX, 0.25f, 4.0f);
    const float sy = std::clamp(scaleY, 0.25f, 4.0f);
    const int dstW = std::max(1, static_cast<int>(std::lround(static_cast<float>(m_cachedCursorW) * sx)));
    const int dstH = std::max(1, static_cast<int>(std::lround(static_cast<float>(m_cachedCursorH) * sy)));
    const int hotX = static_cast<int>(std::lround(static_cast<float>(m_cachedHotspotX) * sx));
    const int hotY = static_cast<int>(std::lround(static_cast<float>(m_cachedHotspotY) * sy));
    const int originX = canvasX - hotX;
    const int originY = canvasY - hotY;

    const int minX = std::max(0, originX);
    const int maxX = std::min(canvas.width, originX + dstW);
    const int minY = std::max(0, originY);
    const int maxY = std::min(canvas.height, originY + dstH);
    if (minX >= maxX || minY >= maxY) {
        return false;
    }

    bool wroteAny = false;
    for (int y = minY; y < maxY; ++y) {
        const int srcY = std::clamp(static_cast<int>((y - originY) * m_cachedCursorH / dstH), 0,
                                    m_cachedCursorH - 1);
        std::uint8_t* dstRow =
            canvas.bgraData + static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas.stride);
        for (int x = minX; x < maxX; ++x) {
            const int srcX = std::clamp(static_cast<int>((x - originX) * m_cachedCursorW / dstW), 0,
                                        m_cachedCursorW - 1);
            std::uint8_t* dst = dstRow + static_cast<std::size_t>(x) * 4u;
            if (m_cachedIsMonochrome) {
                const std::uint8_t mode =
                    m_cachedCursorBgra[static_cast<std::size_t>(srcY) * static_cast<std::size_t>(m_cachedCursorW) +
                                       static_cast<std::size_t>(srcX)];
                if (mode == 0) {
                    continue;
                }
                if (mode == 1) {
                    dst[0] = 0;
                    dst[1] = 0;
                    dst[2] = 0;
                    dst[3] = 255;
                } else if (mode == 2) {
                    dst[0] = 255;
                    dst[1] = 255;
                    dst[2] = 255;
                    dst[3] = 255;
                } else {
                    // XOR 反色：背景亮则画深黑，背景暗则画亮白，确保 I-beam 清晰可读
                    dst[0] = static_cast<std::uint8_t>(255 - dst[0]);
                    dst[1] = static_cast<std::uint8_t>(255 - dst[1]);
                    dst[2] = static_cast<std::uint8_t>(255 - dst[2]);
                    dst[3] = 255;
                }
                wroteAny = true;
            } else {
                const std::size_t idx =
                    (static_cast<std::size_t>(srcY) * static_cast<std::size_t>(m_cachedCursorW) +
                     static_cast<std::size_t>(srcX)) *
                    4u;
                const int alpha = m_cachedCursorBgra[idx + 3];
                if (alpha <= 0) {
                    continue;
                }
                if (alpha >= 255) {
                    dst[0] = m_cachedCursorBgra[idx];
                    dst[1] = m_cachedCursorBgra[idx + 1];
                    dst[2] = m_cachedCursorBgra[idx + 2];
                    dst[3] = 255;
                } else {
                    // DrawIconEx 产出的彩色光标多为预乘 BGRA，按预乘公式混合并钳位防溢出
                    const int inv = 255 - alpha;
                    const int b = std::min(255, static_cast<int>(m_cachedCursorBgra[idx]) +
                                                    (static_cast<int>(dst[0]) * inv + 127) / 255);
                    const int g = std::min(255, static_cast<int>(m_cachedCursorBgra[idx + 1]) +
                                                    (static_cast<int>(dst[1]) * inv + 127) / 255);
                    const int r = std::min(255, static_cast<int>(m_cachedCursorBgra[idx + 2]) +
                                                    (static_cast<int>(dst[2]) * inv + 127) / 255);
                    dst[0] = static_cast<std::uint8_t>(b);
                    dst[1] = static_cast<std::uint8_t>(g);
                    dst[2] = static_cast<std::uint8_t>(r);
                    dst[3] = 255;
                }
                wroteAny = true;
            }
        }
    }
    return wroteAny;
}

bool CursorClickHighlightLayer::renderCursorHandleAt(CpuSurface& canvas, void* hcursor, int canvasX, int canvasY,
                                                     float scaleX, float scaleY) {
    if (!cacheCursorBitmap(hcursor)) {
        return false;
    }
    return drawCachedCursor(canvas, canvasX, canvasY, scaleX, scaleY);
}

bool CursorClickHighlightLayer::drawSystemCursor(CpuSurface& canvas) {
    if (m_srcWidth <= 0 || m_srcHeight <= 0 || !canvas.isValid()) {
        return false;
    }
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (::GetCursorInfo(&ci) == FALSE || (ci.flags & CURSOR_SHOWING) == 0 || ci.hCursor == nullptr) {
        return false;
    }
    if (ci.ptScreenPos.x < m_srcLeft - 64 || ci.ptScreenPos.x > m_srcLeft + m_srcWidth + 64 ||
        ci.ptScreenPos.y < m_srcTop - 64 || ci.ptScreenPos.y > m_srcTop + m_srcHeight + 64) {
        return false;
    }
    const float scaleX = static_cast<float>(canvas.width) / static_cast<float>(m_srcWidth);
    const float scaleY = static_cast<float>(canvas.height) / static_cast<float>(m_srcHeight);
    const int cx = static_cast<int>(std::lround(static_cast<float>(ci.ptScreenPos.x - m_srcLeft) * scaleX));
    const int cy = static_cast<int>(std::lround(static_cast<float>(ci.ptScreenPos.y - m_srcTop) * scaleY));
    return renderCursorHandleAt(canvas, ci.hCursor, cx, cy, scaleX, scaleY);
}

bool CursorClickHighlightLayer::renderCpu(CpuSurface& canvas, std::int64_t ptsMs) {
    if (!m_visible || !canvas.isValid()) {
        return false;
    }
    bool drawn = false;
    if (m_clickHighlightEnabled) {
        pollMouseClick(ptsMs);
        // 清理过期/未来时间戳脉冲（后者来自暂停恢复后的时间轴回退）
        m_pulses.erase(std::remove_if(m_pulses.begin(), m_pulses.end(),
                                      [ptsMs](const ClickPulse& pulse) {
                                          return ptsMs < pulse.startPtsMs ||
                                                 ptsMs - pulse.startPtsMs > kPulseDurationMs;
                                      }),
                       m_pulses.end());
        for (const ClickPulse& pulse : m_pulses) {
            const float progress = std::clamp(
                static_cast<float>(ptsMs - pulse.startPtsMs) / static_cast<float>(kPulseDurationMs), 0.0f, 1.0f);
            const float radius = kStartRadiusPx + (static_cast<float>(m_maxRadiusPx) - kStartRadiusPx) * progress;
            const float fade = 1.0f - progress;
            const float alphaScale = fade * fade;
            const int cx = static_cast<int>(std::lround(pulse.normX * static_cast<float>(canvas.width)));
            const int cy = static_cast<int>(std::lround(pulse.normY * static_cast<float>(canvas.height)));
            drawRing(canvas, cx, cy, radius, kRingThicknessPx, pulse.color, alphaScale);
            drawn = true;
        }
    }
    // 绘制顺序：先圆环，后鼠标指针，确保箭头锐利叠在光环中心之上
    if (m_drawCursor && drawSystemCursor(canvas)) {
        drawn = true;
    }
    return drawn;
}

CoreJson CursorClickHighlightLayer::serialize() const {
    CoreJson json =
        serializeLayerCommon(layerId(), layerType(), displayName(), m_zOrder, m_visible, normalizedBounds());
    json.set("color", writeColor(m_color));
    json.set("radius", CoreJson(m_maxRadiusPx));
    return json;
}

bool CursorClickHighlightLayer::deserialize(const CoreJson& json) {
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
    m_zOrder = zOrder;
    m_visible = visible;
    m_color = readColor(json, "color", ColorRgba{59, 130, 246, 220});
    const CoreJson* radiusValue = json.find("radius");
    if (radiusValue != nullptr && radiusValue->isNumber()) {
        m_maxRadiusPx = std::clamp(static_cast<int>(radiusValue->asInt64()), 8, 96);
    }
    return true;
}

}  // namespace wpsrecorder::core
