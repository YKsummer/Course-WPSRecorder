#include "layers/CameraPipLayer.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace wpsrecorder::core {
namespace {

// avicap32 动态绑定：Win7~Win11 均内置，但严禁进入静态导入表（GATE-03）
using CapGetDriverDescriptionWFn = BOOL(WINAPI*)(WORD, LPWSTR, INT, LPWSTR, INT);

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

inline int clampChannel(float value) {
    return static_cast<int>(std::clamp(value, 0.0f, 255.0f) + 0.5f);
}

inline void blendPixel(std::uint8_t* dst, int b, int g, int r, int alpha) {
    if (alpha <= 0) {
        return;
    }
    if (alpha >= 255) {
        dst[0] = static_cast<std::uint8_t>(b);
        dst[1] = static_cast<std::uint8_t>(g);
        dst[2] = static_cast<std::uint8_t>(r);
        dst[3] = 255;
        return;
    }
    const int inverse = 255 - alpha;
    dst[0] = static_cast<std::uint8_t>((b * alpha + dst[0] * inverse + 127) / 255);
    dst[1] = static_cast<std::uint8_t>((g * alpha + dst[1] * inverse + 127) / 255);
    dst[2] = static_cast<std::uint8_t>((r * alpha + dst[2] * inverse + 127) / 255);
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

CameraPipLayer::CameraPipLayer(const CameraPipConfig& config) : m_config(config) {}

void CameraPipLayer::setConfig(const CameraPipConfig& config) {
    std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
    m_config = config;
    m_config.normalizedBounds.width = std::clamp(m_config.normalizedBounds.width, 0.04f, 1.0f);
    m_config.normalizedBounds.height = std::clamp(m_config.normalizedBounds.height, 0.04f, 1.0f);
    m_config.opacity = std::clamp(m_config.opacity, 0.0f, 1.0f);
    m_config.borderWidthPx = std::clamp(m_config.borderWidthPx, 0, 24);
}

// 动态枚举：LoadLibraryW -> capGetDriverDescriptionW(0..9) -> FreeLibrary。
// 无设备/无 avicap32 一律返回空列表，绝不报错、绝不常驻 DLL。
std::vector<std::string> CameraPipLayer::enumeratePhysicalCameras() {
    std::vector<std::string> devices;
    const HMODULE module = ::LoadLibraryW(L"avicap32.dll");
    if (module == nullptr) {
        return devices;
    }
    const auto getDescription =
        reinterpret_cast<CapGetDriverDescriptionWFn>(::GetProcAddress(module, "capGetDriverDescriptionW"));
    if (getDescription != nullptr) {
        for (WORD index = 0; index < 10; ++index) {
            wchar_t name[128] = {};
            wchar_t version[64] = {};
            if (getDescription(index, name, static_cast<INT>(std::size(name)), version,
                               static_cast<INT>(std::size(version)))) {
                std::string label = wideToUtf8(name);
                if (label.empty()) {
                    label = "摄像头 " + std::to_string(index);
                }
                devices.push_back(label);
            }
        }
    }
    ::FreeLibrary(module);
    return devices;
}

// 无物理摄像头时的内置动态模拟摄像头窗口：深空蓝紫演播室 + 头肩剪影 + 呼吸圆环 + 扫描线 + REC 闪烁
void CameraPipLayer::renderSimulatedFrame(int w, int h, std::int64_t ptsMs, bool mirrorHorizontal) {
    const std::size_t needed = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
    if (m_frameBgra.size() < needed) {
        m_frameBgra.resize(needed);
    }
    m_frameW = w;
    m_frameH = h;

    const float width = static_cast<float>(w);
    const float height = static_cast<float>(h);
    const float centerX = width * 0.5f;
    const float centerY = height * 0.5f;
    const float headCenterY = height * 0.40f;
    const float headRadius = std::min(width, height) * 0.155f;
    const float shoulderCenterY = height * 0.94f;
    const float shoulderRadiusX = width * 0.30f;
    const float shoulderRadiusY = height * 0.34f;
    const float phase = static_cast<float>(ptsMs % 4000) / 4000.0f;
    const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ptsMs) / 380.0f);
    const float ringRadius = std::min(width, height) * (0.16f + 0.26f * phase);
    const float ringAlpha = (1.0f - phase) * 70.0f;
    const float scanY = phase * height;
    const bool recVisible = (ptsMs / 500) % 2 == 0;
    const float recRadius = std::max(2.0f, height * 0.032f);
    const float recCenterX = width * 0.10f;
    const float recCenterY = height * 0.12f;

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = m_frameBgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
        const float fy = static_cast<float>(y) / height;
        for (int x = 0; x < w; ++x) {
            const float fx = static_cast<float>(x) / width;
            // 深空蓝紫渐变底色：随 ptsMs 微幅平滑脉动
            float b = 30.0f + 16.0f * fy + 9.0f * pulse;
            float g = 20.0f + 10.0f * fx + 4.0f * pulse;
            float r = 56.0f + 26.0f * (1.0f - fy) + 11.0f * pulse;

            // 头肩剪影（圆头 + 椭圆肩），1.5px 边缘平滑
            const float dx = static_cast<float>(x) + 0.5f - centerX;
            const float headDistance = std::hypot(dx, static_cast<float>(y) + 0.5f - headCenterY);
            float headCoverage = 0.0f;
            if (headDistance <= headRadius) {
                headCoverage = 1.0f;
            } else if (headDistance <= headRadius + 1.5f) {
                headCoverage = (headRadius + 1.5f - headDistance) / 1.5f;
            }
            const float shoulderX = dx / shoulderRadiusX;
            const float shoulderY = (static_cast<float>(y) + 0.5f - shoulderCenterY) / shoulderRadiusY;
            const float shoulderDistance = shoulderX * shoulderX + shoulderY * shoulderY;
            float shoulderCoverage = 0.0f;
            if (shoulderDistance <= 1.0f) {
                shoulderCoverage = 1.0f;
            } else if (shoulderDistance <= 1.08f && shoulderDistance > 0.0f) {
                shoulderCoverage = (1.08f - shoulderDistance) / 0.08f;
            }
            const float bodyCoverage = std::max(headCoverage, shoulderCoverage * 0.92f);
            if (bodyCoverage > 0.0f) {
                const float alpha = 0.64f * bodyCoverage;
                r = r * (1.0f - alpha) + 228.0f * alpha;
                g = g * (1.0f - alpha) + 234.0f * alpha;
                b = b * (1.0f - alpha) + 246.0f * alpha;
            }

            // 呼吸圆环：由中心向外扩散并淡出
            const float ringDistance = std::hypot(static_cast<float>(x) + 0.5f - centerX,
                                                  static_cast<float>(y) + 0.5f - centerY);
            const float ringEdge = std::abs(ringDistance - ringRadius);
            if (ringEdge < 1.6f) {
                const float alpha = (1.0f - ringEdge / 1.6f) * ringAlpha / 255.0f;
                r = r * (1.0f - alpha) + 120.0f * alpha;
                g = g * (1.0f - alpha) + 214.0f * alpha;
                b = b * (1.0f - alpha) + 255.0f * alpha;
            }

            // 顶部动态扫描细线
            const float scanEdge = std::abs(static_cast<float>(y) - scanY);
            if (scanEdge < 1.2f) {
                const float alpha = (1.0f - scanEdge / 1.2f) * 0.34f;
                r = r * (1.0f - alpha) + 170.0f * alpha;
                g = g * (1.0f - alpha) + 240.0f * alpha;
                b = b * (1.0f - alpha) + 255.0f * alpha;
            }

            // 左上角鲜红录制指示圆点（每秒闪烁）
            const float recDistance = std::hypot(static_cast<float>(x) + 0.5f - recCenterX,
                                                 static_cast<float>(y) + 0.5f - recCenterY);
            if (recDistance <= recRadius + 1.0f) {
                const float coverage = recDistance <= recRadius ? 1.0f : (recRadius + 1.0f - recDistance);
                const float alpha = coverage * (recVisible ? 0.86f : 0.24f);
                r = r * (1.0f - alpha) + 235.0f * alpha;
                g = g * (1.0f - alpha) + 66.0f * alpha;
                b = b * (1.0f - alpha) + 64.0f * alpha;
            }

            std::uint8_t* pixel = row + static_cast<std::size_t>(x) * 4u;
            pixel[0] = static_cast<std::uint8_t>(clampChannel(b));
            pixel[1] = static_cast<std::uint8_t>(clampChannel(g));
            pixel[2] = static_cast<std::uint8_t>(clampChannel(r));
            pixel[3] = 255;
        }
    }

    if (mirrorHorizontal) {
        for (int y = 0; y < h; ++y) {
            std::uint8_t* row = m_frameBgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
            for (int x = 0; x < w / 2; ++x) {
                std::uint8_t* left = row + static_cast<std::size_t>(x) * 4u;
                std::uint8_t* right = row + static_cast<std::size_t>(w - 1 - x) * 4u;
                for (int channel = 0; channel < 4; ++channel) {
                    std::swap(left[channel], right[channel]);
                }
            }
        }
    }
}

// 遮罩 + 边框 + 透明混合：圆形取内切圆，圆角矩形取圆角 12% 的 SDF；
// 遮罩外像素一个都不写（底图 100% 透出），边缘 1px 平滑抗锯齿。
void CameraPipLayer::applyMaskAndComposite(CpuSurface& canvas, int dstX, int dstY, int dstW, int dstH,
                                           const CameraPipConfig& cfg) {
    const int left = std::max(0, dstX);
    const int top = std::max(0, dstY);
    const int right = std::min(canvas.width, dstX + dstW);
    const int bottom = std::min(canvas.height, dstY + dstH);
    if (right <= left || bottom <= top) {
        return;
    }
    const float centerX = static_cast<float>(dstX) + static_cast<float>(dstW) * 0.5f;
    const float centerY = static_cast<float>(dstY) + static_cast<float>(dstH) * 0.5f;
    const float halfWidth = static_cast<float>(dstW) * 0.5f;
    const float halfHeight = static_cast<float>(dstH) * 0.5f;
    const float circleRadius = std::min(halfWidth, halfHeight);
    const float cornerRadius = std::min(static_cast<float>(dstW), static_cast<float>(dstH)) * 0.12f;
    const float borderWidth = static_cast<float>(cfg.borderWidthPx);
    const int globalAlpha =
        static_cast<int>(std::lround(std::clamp(cfg.opacity, 0.0f, 1.0f) * 255.0f));
    if (globalAlpha <= 0) {
        return;
    }
    const bool circle = cfg.maskShape == CameraMaskShape::Circle;

    for (int y = top; y < bottom; ++y) {
        std::uint8_t* canvasRow =
            canvas.bgraData + static_cast<std::size_t>(y) * static_cast<std::size_t>(canvas.stride);
        const std::uint8_t* frameRow = m_frameBgra.data() +
                                       static_cast<std::size_t>(y - dstY) * static_cast<std::size_t>(m_frameW) * 4u;
        const float dy = static_cast<float>(y) + 0.5f - centerY;
        for (int x = left; x < right; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - centerX;
            float signedDistance = 0.0f;
            if (circle) {
                signedDistance = std::hypot(dx, dy) - circleRadius;
            } else {
                const float qx = std::abs(dx) - (halfWidth - cornerRadius);
                const float qy = std::abs(dy) - (halfHeight - cornerRadius);
                const float outsideX = std::max(qx, 0.0f);
                const float outsideY = std::max(qy, 0.0f);
                signedDistance =
                    std::hypot(outsideX, outsideY) + std::min(std::max(qx, qy), 0.0f) - cornerRadius;
            }
            // 外侧 1px 线性淡出，遮罩外完全跳过
            const float coverage = std::clamp(-signedDistance, 0.0f, 1.0f);
            if (coverage <= 0.0f) {
                continue;
            }
            int b = 0;
            int g = 0;
            int r = 0;
            if (borderWidth > 0.0f && cfg.borderColor.a > 0 && signedDistance > -borderWidth) {
                r = cfg.borderColor.r;
                g = cfg.borderColor.g;
                b = cfg.borderColor.b;
                const int borderAlpha = static_cast<int>(
                    static_cast<float>(globalAlpha) * coverage *
                    (static_cast<float>(cfg.borderColor.a) / 255.0f));
                blendPixel(canvasRow + static_cast<std::size_t>(x) * 4u, b, g, r, borderAlpha);
                continue;
            }
            const std::uint8_t* framePixel =
                frameRow + static_cast<std::size_t>(x - dstX) * 4u;
            b = framePixel[0];
            g = framePixel[1];
            r = framePixel[2];
            const int frameAlpha = static_cast<int>(static_cast<float>(globalAlpha) * coverage *
                                                    (static_cast<float>(framePixel[3]) / 255.0f));
            blendPixel(canvasRow + static_cast<std::size_t>(x) * 4u, b, g, r, frameAlpha);
        }
    }
}

bool CameraPipLayer::renderCpu(CpuSurface& canvas, std::int64_t ptsMs) {
    CameraPipConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex.mtx);
        cfg = m_config;
    }
    if (!cfg.enabled || !canvas.isValid()) {
        return false;
    }
    const RectI dstRect = normalizedRectToPixels(cfg.normalizedBounds, canvas.width, canvas.height);
    if (dstRect.width <= 0 || dstRect.height <= 0) {
        return false;
    }
    // 物理设备模式当前与模拟源共用同一套帧渲染：设备探测结果由主控台配置对话框呈现
    renderSimulatedFrame(dstRect.width, dstRect.height, ptsMs, cfg.mirrorHorizontal);
    applyMaskAndComposite(canvas, dstRect.x, dstRect.y, dstRect.width, dstRect.height, cfg);
    return true;
}

CoreJson CameraPipLayer::serialize() const {
    CoreJson json = serializeLayerCommon(layerId(), layerType(), displayName(), m_zOrder, m_config.enabled,
                                         m_config.normalizedBounds);
    json.set("sourceMode", CoreJson(static_cast<std::int64_t>(m_config.mode)));
    json.set("deviceIndex", CoreJson(static_cast<std::int64_t>(m_config.deviceIndex)));
    json.set("deviceName", CoreJson(m_config.deviceName));
    json.set("maskShape", CoreJson(static_cast<std::int64_t>(m_config.maskShape)));
    json.set("mirror", CoreJson(m_config.mirrorHorizontal));
    json.set("borderWidth", CoreJson(static_cast<std::int64_t>(m_config.borderWidthPx)));
    json.set("borderColor", writeColor(m_config.borderColor));
    json.set("opacity", CoreJson(static_cast<double>(m_config.opacity)));
    return json;
}

bool CameraPipLayer::deserialize(const CoreJson& json) {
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
    CameraPipConfig config;
    config.enabled = visible;
    config.normalizedBounds = bounds;
    const auto readNumber = [&json](const char* key, int fallback) {
        const CoreJson* value = json.find(key);
        return (value != nullptr && value->isNumber()) ? static_cast<int>(value->asInt64()) : fallback;
    };
    config.mode = readNumber("sourceMode", 0) == 1 ? CameraSourceMode::PhysicalDevice
                                                   : CameraSourceMode::SimulatedDemo;
    config.deviceIndex = readNumber("deviceIndex", 0);
    config.maskShape = readNumber("maskShape", 0) == 1 ? CameraMaskShape::Circle : CameraMaskShape::RoundedRect;
    const CoreJson* mirrorValue = json.find("mirror");
    config.mirrorHorizontal = mirrorValue != nullptr && mirrorValue->isBool() && mirrorValue->asBool();
    config.borderWidthPx = readNumber("borderWidth", 3);
    config.borderColor = readColor(json, "borderColor", ColorRgba{59, 130, 246, 255});
    const CoreJson* nameValue = json.find("deviceName");
    if (nameValue != nullptr && nameValue->isString()) {
        config.deviceName = nameValue->asString();
    }
    const CoreJson* opacityValue = json.find("opacity");
    if (opacityValue != nullptr && opacityValue->isNumber()) {
        config.opacity = std::clamp(static_cast<float>(opacityValue->asDouble()), 0.0f, 1.0f);
    }
    m_zOrder = zOrder;
    setConfig(config);
    return true;
}

}  // namespace wpsrecorder::core
