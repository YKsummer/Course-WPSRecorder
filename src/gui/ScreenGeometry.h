#pragma once

#include <QRect>

#include "common/CoreTypes.h"

class QScreen;

// 多屏混合 DPI 物理/逻辑坐标换算（设计文档 2.4 节 B6）
// PassThrough 模式下 QScreen::geometry() 为逻辑坐标；Win32 采集需要物理桌面坐标，
// 必须按“所在显示器真实物理原点 + 相对逻辑偏移 × devicePixelRatio”换算，严禁整体乘 DPR。
namespace wpsrecorder::gui {

QRect virtualDesktopLogicalGeometry();

// 选区全局逻辑矩形 -> 物理桌面矩形（1 像素级对齐）
core::RectI logicalToPhysicalRect(const QRect& logicalGlobalRect);

// 物理桌面矩形 -> 全局逻辑矩形（截图高亮框绘制用）
QRect physicalToLogicalRect(const core::RectI& physicalRect);

}  // namespace wpsrecorder::gui
