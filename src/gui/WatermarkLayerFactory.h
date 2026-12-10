#pragma once

#include <memory>

#include <QString>

#include "storage/WatermarkHistoryManager.h"

namespace wpsrecorder::core {
class ICompositorLayer;
}

// 水印预设 -> 零 Qt 合成图层的转换工厂（SVG 先光栅化为私有缓存 PNG）
namespace wpsrecorder::gui {

std::shared_ptr<core::ICompositorLayer> createTextWatermarkLayer(const core::TextWatermarkPreset& preset, int zOrder);

// 失败返回 nullptr 并填充 error（文件缺失、超过 10 MB、尺寸超限或安全校验未通过）
std::shared_ptr<core::ICompositorLayer> createImageWatermarkLayer(const core::ImageWatermarkPreset& preset,
                                                                   int zOrder, QString* error);

}  // namespace wpsrecorder::gui
