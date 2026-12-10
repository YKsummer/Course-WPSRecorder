#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// 屏幕标注画板纯数学层（零 Qt 依赖，便于无头单测）：
// 笔迹结构 + 点到折线/矩形边距离 + 橡皮擦命中判定 + 箭头双翼几何。
namespace wpsrecorder::gui {

enum class AnnotationTool {
    Pen = 0,
    Highlighter = 1,
    Rectangle = 2,
    Arrow = 3,
    Eraser = 4,
};

struct AnnotationPointF {
    double x = 0.0;
    double y = 0.0;
};

struct AnnotationStroke {
    AnnotationTool tool = AnnotationTool::Pen;
    std::uint8_t r = 0xEF;
    std::uint8_t g = 0x44;
    std::uint8_t b = 0x44;
    std::uint8_t a = 255;
    int widthPx = 5;
    std::vector<AnnotationPointF> points;  // Pen/Highlighter 存路径点；Rect/Arrow 存 [start, end]
};

inline double annotationDistancePointToSegment(const AnnotationPointF& p, const AnnotationPointF& a,
                                               const AnnotationPointF& b) {
    const double vx = b.x - a.x;
    const double vy = b.y - a.y;
    const double wx = p.x - a.x;
    const double wy = p.y - a.y;
    const double lengthSq = vx * vx + vy * vy;
    if (lengthSq <= 1e-9) {
        return std::hypot(wx, wy);
    }
    const double t = std::clamp((wx * vx + wy * vy) / lengthSq, 0.0, 1.0);
    return std::hypot(p.x - (a.x + t * vx), p.y - (a.y + t * vy));
}

inline double annotationStrokeRenderWidth(const AnnotationStroke& stroke) {
    return stroke.tool == AnnotationTool::Highlighter ? static_cast<double>(stroke.widthPx) * 3.0
                                                      : static_cast<double>(stroke.widthPx);
}

// 橡皮擦命中：折线逐段、矩形四条边、箭头主线；阈值 = max(4, 橡皮半径) + 笔迹半宽
inline bool hitTestAnnotationStroke(const AnnotationStroke& stroke, const AnnotationPointF& pt,
                                    double eraserRadius) {
    if (stroke.points.empty()) {
        return false;
    }
    const double threshold = std::max(4.0, eraserRadius) + annotationStrokeRenderWidth(stroke) * 0.5;
    if (stroke.tool == AnnotationTool::Rectangle && stroke.points.size() >= 2) {
        const AnnotationPointF& first = stroke.points.front();
        const AnnotationPointF& last = stroke.points.back();
        const AnnotationPointF topLeft{std::min(first.x, last.x), std::min(first.y, last.y)};
        const AnnotationPointF bottomRight{std::max(first.x, last.x), std::max(first.y, last.y)};
        const AnnotationPointF topRight{bottomRight.x, topLeft.y};
        const AnnotationPointF bottomLeft{topLeft.x, bottomRight.y};
        return annotationDistancePointToSegment(pt, topLeft, topRight) <= threshold ||
               annotationDistancePointToSegment(pt, topRight, bottomRight) <= threshold ||
               annotationDistancePointToSegment(pt, bottomRight, bottomLeft) <= threshold ||
               annotationDistancePointToSegment(pt, bottomLeft, topLeft) <= threshold;
    }
    if (stroke.points.size() == 1) {
        return std::hypot(pt.x - stroke.points[0].x, pt.y - stroke.points[0].y) <= threshold;
    }
    for (std::size_t index = 1; index < stroke.points.size(); ++index) {
        if (annotationDistancePointToSegment(pt, stroke.points[index - 1], stroke.points[index]) <= threshold) {
            return true;
        }
    }
    return false;
}

struct AnnotationArrowHead {
    AnnotationPointF left;
    AnnotationPointF right;
    bool valid = false;
};

// 箭头双翼：由起点→终点计算单位方向，两侧各偏转 28°，翼长 clamp(len*0.28, 12, 26)
inline AnnotationArrowHead computeAnnotationArrowHead(const AnnotationPointF& from, const AnnotationPointF& to) {
    AnnotationArrowHead head;
    const double dx = to.x - from.x;
    const double dy = to.y - from.y;
    const double length = std::hypot(dx, dy);
    if (length < 1e-6) {
        return head;  // 零长度退化：不画箭头，避免除零
    }
    const double ux = dx / length;
    const double uy = dy / length;
    const double wing = std::clamp(length * 0.28, 12.0, 26.0);
    constexpr double kAngle = 28.0 * 3.14159265358979323846 / 180.0;
    const double cosAngle = std::cos(kAngle);
    const double sinAngle = std::sin(kAngle);
    head.left.x = to.x - (ux * cosAngle - uy * sinAngle) * wing;
    head.left.y = to.y - (uy * cosAngle + ux * sinAngle) * wing;
    head.right.x = to.x - (ux * cosAngle + uy * sinAngle) * wing;
    head.right.y = to.y - (uy * cosAngle - ux * sinAngle) * wing;
    head.valid = true;
    return head;
}

struct AnnotationRectF {
    double left = 0.0;
    double top = 0.0;
    double right = 0.0;
    double bottom = 0.0;
    bool valid = false;
};

// 笔迹外扩包围盒（纯数学，零 Qt）：箭头严格纳入左右双翼端点，彻底杜绝旋转/擦除残留
inline AnnotationRectF computeAnnotationStrokeBounds(const AnnotationStroke& stroke) {
    AnnotationRectF bounds;
    if (stroke.points.empty()) {
        return bounds;
    }
    double minX = stroke.points.front().x;
    double maxX = minX;
    double minY = stroke.points.front().y;
    double maxY = minY;
    const auto includePoint = [&](const AnnotationPointF& pt) {
        minX = std::min(minX, pt.x);
        maxX = std::max(maxX, pt.x);
        minY = std::min(minY, pt.y);
        maxY = std::max(maxY, pt.y);
    };
    for (const AnnotationPointF& pt : stroke.points) {
        includePoint(pt);
    }
    if (stroke.tool == AnnotationTool::Arrow && stroke.points.size() >= 2) {
        const AnnotationArrowHead head =
            computeAnnotationArrowHead(stroke.points.front(), stroke.points.back());
        if (head.valid) {
            includePoint(head.left);
            includePoint(head.right);
        }
    }
    const double pad = annotationStrokeRenderWidth(stroke) * 0.5 + 8.0;
    bounds.left = minX - pad;
    bounds.top = minY - pad;
    bounds.right = maxX + pad;
    bounds.bottom = maxY + pad;
    bounds.valid = true;
    return bounds;
}

// 3 档线宽与联动橡皮擦半径
inline int annotationWidthForLevel(int level) {
    constexpr int kWidths[3] = {3, 5, 8};
    return kWidths[std::clamp(level, 0, 2)];
}

inline int annotationEraserRadiusForLevel(int level) {
    constexpr int kRadii[3] = {12, 18, 26};
    return kRadii[std::clamp(level, 0, 2)];
}

// 撤销栈：快照上限 30 步；新增笔迹 / 擦除 / 清屏统一走同一套快照语义
inline void annotationPushUndo(std::vector<std::vector<AnnotationStroke>>& undoStack,
                               const std::vector<AnnotationStroke>& strokes, std::size_t maxSteps = 30) {
    undoStack.push_back(strokes);
    while (undoStack.size() > std::max<std::size_t>(1, maxSteps)) {
        undoStack.erase(undoStack.begin());
    }
}

inline bool annotationUndo(std::vector<std::vector<AnnotationStroke>>& undoStack,
                           std::vector<AnnotationStroke>& strokes) {
    if (undoStack.empty()) {
        return false;
    }
    strokes = std::move(undoStack.back());
    undoStack.pop_back();
    return true;
}

// 橡皮擦：返回删除条数；同一手势首次命中前只压一次快照（Ctrl+Z 一次恢复）
inline int annotationEraseAt(std::vector<AnnotationStroke>& strokes,
                             std::vector<std::vector<AnnotationStroke>>& undoStack, const AnnotationPointF& pt,
                             double eraserRadius, bool& snapshotPushed) {
    int removed = 0;
    for (std::size_t index = strokes.size(); index > 0; --index) {
        if (!hitTestAnnotationStroke(strokes[index - 1], pt, eraserRadius)) {
            continue;
        }
        if (!snapshotPushed) {
            annotationPushUndo(undoStack, strokes);
            snapshotPushed = true;
        }
        strokes.erase(strokes.begin() + static_cast<std::ptrdiff_t>(index - 1));
        ++removed;
    }
    return removed;
}

}  // namespace wpsrecorder::gui
