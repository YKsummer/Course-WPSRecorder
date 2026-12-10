#pragma once

#include <functional>

class QPushButton;
class QWidget;

namespace wpsrecorder::gui {

// 当前进程是否已提权（High 完整性级别）
bool isCurrentProcessElevated();

// 目标窗口所属进程是否高于当前进程权限（OpenProcess 被拒绝或完整性级别更高，即受 UIPI 隔离）
bool isWindowProcessElevated(void* window);

// 统一的“以管理员身份重启”入口（M2-S2）：
// - 以模态父窗口 HWND 发起 UAC，避免提权框藏到任务栏后台；
// - 原生路径 + lpDirectory，确保新实例工作目录正确；
// - 静态原子防重入 + 按钮禁用，杜绝连点造成多开；
// - 返回 true 表示新实例已拉起，调用方应在 onLaunchedForceQuit 中关闭对话框并强制退出旧进程；
// - 返回 false 表示用户取消 UAC 或启动失败（按钮状态已恢复）。
bool restartAsAdministrator(QWidget* parent, QPushButton* triggerButton,
                            const std::function<void()>& onLaunchedForceQuit);

}  // namespace wpsrecorder::gui
