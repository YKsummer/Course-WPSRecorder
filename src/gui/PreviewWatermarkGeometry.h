#pragma once

#include <algorithm>
#include <cmath>

#include "PreviewFrameSlot.h"

// 预览画布水印编辑坐标映射（纯数学、零 Qt 依赖，便于单元测试）：
// 源视频归一化坐标 [0,1] ↔ 画布控件局部像素坐标，严格复用 AspectFit 等比居中矩形。
namespace wpsrecorder::gui {

struct PreviewRectF {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct PreviewPointF {
    float x = 0.0f;
    float y = 0.0f;
};

// 源视频归一化矩形 → 控件局部矩形（自动乘入 AspectFit 缩放与黑边偏移）
inline PreviewRectF mapNormalizedToWidget(float nx, float ny, float nw, float nh, int srcW, int srcH, int dstW,
                                          int dstH) {
    const PreviewRect fit = computeAspectFitRect(srcW, srcH, dstW, dstH);
    PreviewRectF rect;
    rect.x = static_cast<float>(fit.x) + std::clamp(nx, 0.0f, 1.0f) * static_cast<float>(fit.width);
    rect.y = static_cast<float>(fit.y) + std::clamp(ny, 0.0f, 1.0f) * static_cast<float>(fit.height);
    rect.width = std::clamp(nw, 0.0f, 1.0f) * static_cast<float>(fit.width);
    rect.height = std::clamp(nh, 0.0f, 1.0f) * static_cast<float>(fit.height);
    return rect;
}

// 控件局部点 → 源视频归一化坐标（越界钳位到 [0,1]，拖拽时天然贴边）
inline PreviewPointF widgetPointToNormalized(float px, float py, int srcW, int srcH, int dstW, int dstH) {
    const PreviewRect fit = computeAspectFitRect(srcW, srcH, dstW, dstH);
    PreviewPointF point;
    if (fit.width <= 0 || fit.height <= 0) {
        return point;
    }
    point.x = std::clamp((px - static_cast<float>(fit.x)) / static_cast<float>(fit.width), 0.0f, 1.0f);
    point.y = std::clamp((py - static_cast<float>(fit.y)) / static_cast<float>(fit.height), 0.0f, 1.0f);
    return point;
}

// 八向缩放手柄：4 顶点 + 4 边中点，None 表示未命中
enum class ResizeHandle {
    None = 0,
    TopLeft,
    Top,
    TopRight,
    Right,
    BottomRight,
    Bottom,
    BottomLeft,
    Left
};

inline bool isCornerResizeHandle(ResizeHandle handle) {
    return handle == ResizeHandle::TopLeft || handle == ResizeHandle::TopRight ||
           handle == ResizeHandle::BottomRight || handle == ResizeHandle::BottomLeft;
}

// 锁定纵横比缩放（仅响应 4 个角手柄）：在归一化坐标系内保持 normAspect = width / height 恒定，
// 碰 [0, 1] 四边界时双向回算另一边，绝不拉伸变形。
inline void applyAspectLockedResize(PreviewRectF& rect, ResizeHandle handle, float dx, float dy,
                                    float aspectRatio, float minSize = 0.04f) {
    if (!isCornerResizeHandle(handle)) {
        return;
    }
    const float ratio = (aspectRatio > 1e-4f)
                            ? aspectRatio
                            : (rect.height > 1e-6f ? (rect.width / rect.height) : 1.0f);
    const float left = rect.x;
    const float top = rect.y;
    const float right = rect.x + rect.width;
    const float bottom = rect.y + rect.height;

    const bool moveLeft = (handle == ResizeHandle::TopLeft || handle == ResizeHandle::BottomLeft);
    const bool moveTop = (handle == ResizeHandle::TopLeft || handle == ResizeHandle::TopRight);
    const float anchorX = moveLeft ? right : left;
    const float anchorY = moveTop ? bottom : top;

    const float rawW = moveLeft ? (rect.width - dx) : (rect.width + dx);
    const float rawH = moveTop ? (rect.height - dy) : (rect.height + dy);
    const float maxW = moveLeft ? anchorX : (1.0f - anchorX);
    const float maxH = moveTop ? anchorY : (1.0f - anchorY);

    const float capW = std::max(0.0f, std::min(maxW, maxH * ratio));
    const float minW = std::min(capW, std::max(minSize, minSize * ratio));

    // 取变化更显著的轴驱动目标尺寸，使对角线拖拽跟手
    const float desiredW = (std::fabs(dx) >= std::fabs(dy)) ? rawW : (rawH * ratio);
    const float newW = std::clamp(desiredW, minW, capW);
    const float newH = newW / ratio;

    rect.width = newW;
    rect.height = newH;
    rect.x = moveLeft ? (anchorX - newW) : anchorX;
    rect.y = moveTop ? (anchorY - newH) : anchorY;
}

// 八向缩放纯数学：只移动命中的边/角，对边固定；最小尺寸与 [0,1] 边界双重钳位
inline void applyEightWayResize(PreviewRectF& rect, ResizeHandle handle, float dx, float dy,
                                float minSize = 0.04f) {
    float left = rect.x;
    float top = rect.y;
    float right = rect.x + rect.width;
    float bottom = rect.y + rect.height;

    if (handle == ResizeHandle::TopLeft || handle == ResizeHandle::Left || handle == ResizeHandle::BottomLeft) {
        left = std::clamp(left + dx, 0.0f, right - minSize);
    }
    if (handle == ResizeHandle::TopRight || handle == ResizeHandle::Right ||
        handle == ResizeHandle::BottomRight) {
        right = std::clamp(right + dx, left + minSize, 1.0f);
    }
    if (handle == ResizeHandle::TopLeft || handle == ResizeHandle::Top || handle == ResizeHandle::TopRight) {
        top = std::clamp(top + dy, 0.0f, bottom - minSize);
    }
    if (handle == ResizeHandle::BottomLeft || handle == ResizeHandle::Bottom ||
        handle == ResizeHandle::BottomRight) {
        bottom = std::clamp(bottom + dy, top + minSize, 1.0f);
    }
    rect.x = left;
    rect.y = top;
    rect.width = right - left;
    rect.height = bottom - top;
}

// 手柄命中测试（控件局部像素坐标）：以 8 个锚点为中心、hitRadius 为半边长；cornersOnly 仅命中 4 角
inline ResizeHandle hitTestResizeHandle(const PreviewRectF& rect, float px, float py, float hitRadius = 8.0f,
                                        bool cornersOnly = false) {
    const float centerX = rect.x + rect.width * 0.5f;
    const float centerY = rect.y + rect.height * 0.5f;
    const float right = rect.x + rect.width;
    const float bottom = rect.y + rect.height;
    struct Anchor {
        ResizeHandle handle;
        float x;
        float y;
    };
    const Anchor anchors[] = {
        {ResizeHandle::TopLeft, rect.x, rect.y},     {ResizeHandle::Top, centerX, rect.y},
        {ResizeHandle::TopRight, right, rect.y},     {ResizeHandle::Right, right, centerY},
        {ResizeHandle::BottomRight, right, bottom},  {ResizeHandle::Bottom, centerX, bottom},
        {ResizeHandle::BottomLeft, rect.x, bottom},  {ResizeHandle::Left, rect.x, centerY}};
    for (const Anchor& anchor : anchors) {
        if (cornersOnly && !isCornerResizeHandle(anchor.handle)) {
            continue;
        }
        if (std::fabs(px - anchor.x) <= hitRadius && std::fabs(py - anchor.y) <= hitRadius) {
            return anchor.handle;
        }
    }
    return ResizeHandle::None;
}

}  // namespace wpsrecorder::gui
