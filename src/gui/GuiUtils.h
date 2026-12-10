#pragma once

#include <QColor>
#include <QString>

#include <string>

#include "common/CoreTypes.h"

// GUI 与零 Qt 核心之间的轻量转换工具（仅 src/gui 使用）
namespace wpsrecorder::gui {

QString fromWide(const std::wstring& text);
std::wstring toWide(const QString& text);

QColor toQColor(const core::ColorRgba& color);
core::ColorRgba toColorRgba(const QColor& color);

// HH:MM:SS（等宽字体显示）
QString formatDuration(double seconds);
// 100% / +3.4 dB / 静音
QString formatVolumeLabel(int sliderValue, bool muted);

QString containerExtension(core::ContainerFormat container);
QString containerDisplayName(core::ContainerFormat container);

// 在资源管理器中选中指定文件（优先主 STA 线程 SHOpenFolderAndSelectItems，低完整性受限目录自动防呆避免 explorer.exe 0xc0000142 并复制路径）
bool revealFileInExplorer(const QString& filePath, QString* hintOut = nullptr);

}  // namespace wpsrecorder::gui
