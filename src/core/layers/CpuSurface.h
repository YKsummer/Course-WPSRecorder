#pragma once

#include <cstdint>

#include "common/CoreTypes.h"

namespace wpsrecorder::core {

// BGRA32 离屏画布视图：不持有内存，仅封装目标缓冲与步长；
// 合成热路径（清屏 / 缩放 / SrcOver 混合）全部在此完成，零堆分配。
struct CpuSurface {
    std::uint8_t* bgraData = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;

    bool isValid() const { return bgraData != nullptr && width > 0 && height > 0 && stride >= width * 4; }

    void clear(const ColorRgba& color);
    void fillRect(const RectI& rect, const ColorRgba& color);

    // 将源 BGRA 位图按双线性缩放绘制到 dstRect，并按 opacity 做 Porter-Duff SrcOver 混合；
    // 越界部分自动裁剪，函数内部不分配任何堆内存。
    bool blitBgraAlpha(const std::uint8_t* srcData, int srcWidth, int srcHeight, int srcStride,
                       const RectI& dstRect, float opacity);
};

// 归一化矩形 → 目标画布像素矩形（跨分辨率比例一致，满足 T-LYR-006）
RectI normalizedRectToPixels(const RectF& bounds, int canvasWidth, int canvasHeight);

}  // namespace wpsrecorder::core
