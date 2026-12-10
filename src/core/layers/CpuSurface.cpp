#include "layers/CpuSurface.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace wpsrecorder::core {
namespace {

inline std::uint8_t clampChannel(int value) {
    if (value <= 0) {
        return 0;
    }
    if (value >= 255) {
        return 255;
    }
    return static_cast<std::uint8_t>(value);
}

inline int blendChannel(int srcValue, int dstValue, int alpha) {
    return (srcValue * alpha + dstValue * (255 - alpha) + 127) / 255;
}

inline const std::uint8_t* pixelAt(const std::uint8_t* data, int stride, int x, int y) {
    return data + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) +
           static_cast<std::size_t>(x) * 4u;
}

}  // namespace

RectI normalizedRectToPixels(const RectF& bounds, int canvasWidth, int canvasHeight) {
    const auto roundToInt = [](float value) { return static_cast<int>(std::lround(value)); };
    RectI rect;
    rect.x = roundToInt(bounds.x * static_cast<float>(canvasWidth));
    rect.y = roundToInt(bounds.y * static_cast<float>(canvasHeight));
    rect.width = roundToInt(bounds.width * static_cast<float>(canvasWidth));
    rect.height = roundToInt(bounds.height * static_cast<float>(canvasHeight));
    return rect;
}

void CpuSurface::clear(const ColorRgba& color) {
    if (!isValid()) {
        return;
    }
    const std::uint32_t packed = static_cast<std::uint32_t>(color.b) |
                                 (static_cast<std::uint32_t>(color.g) << 8) |
                                 (static_cast<std::uint32_t>(color.r) << 16) |
                                 (static_cast<std::uint32_t>(color.a) << 24);
    for (int row = 0; row < height; ++row) {
        auto* rowData = reinterpret_cast<std::uint32_t*>(bgraData + static_cast<std::size_t>(row) *
                                                                       static_cast<std::size_t>(stride));
        for (int column = 0; column < width; ++column) {
            rowData[column] = packed;
        }
    }
}

void CpuSurface::fillRect(const RectI& rect, const ColorRgba& color) {
    if (!isValid() || rect.width <= 0 || rect.height <= 0) {
        return;
    }
    const int left = std::max(0, rect.x);
    const int top = std::max(0, rect.y);
    const int right = std::min(width, rect.x + rect.width);
    const int bottom = std::min(height, rect.y + rect.height);
    for (int row = top; row < bottom; ++row) {
        std::uint8_t* pixel = bgraData + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride) +
                              static_cast<std::size_t>(left) * 4u;
        for (int column = left; column < right; ++column) {
            pixel[0] = color.b;
            pixel[1] = color.g;
            pixel[2] = color.r;
            pixel[3] = color.a;
            pixel += 4;
        }
    }
}

bool CpuSurface::blitBgraAlpha(const std::uint8_t* srcData, int srcWidth, int srcHeight, int srcStride,
                               const RectI& dstRect, float opacity) {
    if (!isValid() || srcData == nullptr || srcWidth <= 0 || srcHeight <= 0 || srcStride < srcWidth * 4 ||
        dstRect.width <= 0 || dstRect.height <= 0) {
        return false;
    }
    const int opacityScale = static_cast<int>(std::lround(std::clamp(opacity, 0.0f, 1.0f) * 255.0f));
    if (opacityScale <= 0) {
        return true;  // 全透明：合法调用但无需绘制
    }

    const int left = std::max(0, dstRect.x);
    const int top = std::max(0, dstRect.y);
    const int right = std::min(width, dstRect.x + dstRect.width);
    const int bottom = std::min(height, dstRect.y + dstRect.height);
    if (right <= left || bottom <= top) {
        return true;  // 完全在画布外
    }

    // 1:1 整数快路径：水印未缩放时免去双线性插值的逐像素 4 通道浮点运算（提速 ~8~10 倍）
    if (srcWidth == dstRect.width && srcHeight == dstRect.height) {
        for (int dstY = top; dstY < bottom; ++dstY) {
            const std::uint8_t* srcPixel =
                srcData + static_cast<std::size_t>(dstY - dstRect.y) * static_cast<std::size_t>(srcStride) +
                static_cast<std::size_t>(left - dstRect.x) * 4u;
            std::uint8_t* dstPixel = bgraData + static_cast<std::size_t>(dstY) * static_cast<std::size_t>(stride) +
                                     static_cast<std::size_t>(left) * 4u;
            const int count = right - left;
            for (int index = 0; index < count; ++index, srcPixel += 4, dstPixel += 4) {
                const int alpha = srcPixel[3] * opacityScale / 255;
                if (alpha <= 0) {
                    continue;
                }
                if (alpha >= 255) {
                    dstPixel[0] = srcPixel[0];
                    dstPixel[1] = srcPixel[1];
                    dstPixel[2] = srcPixel[2];
                    dstPixel[3] = 255;
                    continue;
                }
                dstPixel[0] = clampChannel(blendChannel(srcPixel[0], dstPixel[0], alpha));
                dstPixel[1] = clampChannel(blendChannel(srcPixel[1], dstPixel[1], alpha));
                dstPixel[2] = clampChannel(blendChannel(srcPixel[2], dstPixel[2], alpha));
                dstPixel[3] = clampChannel(blendChannel(255, dstPixel[3], alpha));
            }
        }
        return true;
    }

    const float scaleX = static_cast<float>(srcWidth) / static_cast<float>(dstRect.width);
    const float scaleY = static_cast<float>(srcHeight) / static_cast<float>(dstRect.height);

    for (int dstY = top; dstY < bottom; ++dstY) {
        const float sourceY = (static_cast<float>(dstY - dstRect.y) + 0.5f) * scaleY - 0.5f;
        int y0 = static_cast<int>(std::floor(sourceY));
        const float ty = sourceY - static_cast<float>(y0);
        y0 = std::clamp(y0, 0, srcHeight - 1);
        const int y1 = std::min(y0 + 1, srcHeight - 1);
        std::uint8_t* dstPixel = bgraData + static_cast<std::size_t>(dstY) * static_cast<std::size_t>(stride) +
                                 static_cast<std::size_t>(left) * 4u;

        for (int dstX = left; dstX < right; ++dstX, dstPixel += 4) {
            const float sourceX = (static_cast<float>(dstX - dstRect.x) + 0.5f) * scaleX - 0.5f;
            int x0 = static_cast<int>(std::floor(sourceX));
            const float tx = sourceX - static_cast<float>(x0);
            x0 = std::clamp(x0, 0, srcWidth - 1);
            const int x1 = std::min(x0 + 1, srcWidth - 1);

            const std::uint8_t* p00 = pixelAt(srcData, srcStride, x0, y0);
            const std::uint8_t* p10 = pixelAt(srcData, srcStride, x1, y0);
            const std::uint8_t* p01 = pixelAt(srcData, srcStride, x0, y1);
            const std::uint8_t* p11 = pixelAt(srcData, srcStride, x1, y1);

            const float w00 = (1.0f - tx) * (1.0f - ty);
            const float w10 = tx * (1.0f - ty);
            const float w01 = (1.0f - tx) * ty;
            const float w11 = tx * ty;

            int channels[4] = {0, 0, 0, 0};
            for (int channel = 0; channel < 4; ++channel) {
                const float value = static_cast<float>(p00[channel]) * w00 + static_cast<float>(p10[channel]) * w10 +
                                    static_cast<float>(p01[channel]) * w01 + static_cast<float>(p11[channel]) * w11;
                channels[channel] = static_cast<int>(value + 0.5f);
            }

            const int alpha = clampChannel(channels[3] * opacityScale / 255);
            if (alpha == 0) {
                continue;
            }
            for (int channel = 0; channel < 3; ++channel) {
                dstPixel[channel] = clampChannel(blendChannel(channels[channel], dstPixel[channel], alpha));
            }
            dstPixel[3] = clampChannel(blendChannel(255, dstPixel[3], alpha));
        }
    }
    return true;
}

}  // namespace wpsrecorder::core
