#include "WindowPrivilege.h"

#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <string>

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QMessageBox>
#include <QPushButton>
#include <QString>
#include <QWidget>

#include "common/IpcSecurity.h"

namespace wpsrecorder::gui {

bool isCurrentProcessElevated() {
    return wpsrecorder::common::IpcSecurity::currentProcessIntegrity() ==
           wpsrecorder::common::IntegrityTier::HighOrAbove;
}

bool isWindowProcessElevated(void* window) {
    HWND hwnd = static_cast<HWND>(window);
    if (hwnd == nullptr) {
        return false;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        // 无法打开句柄通常意味着目标完整性级别更高（UIPI 隔离）
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const auto targetTier = wpsrecorder::common::IpcSecurity::queryProcessIntegrity(process);
    CloseHandle(process);
    return static_cast<int>(targetTier) >
           static_cast<int>(wpsrecorder::common::IpcSecurity::currentProcessIntegrity());
}

bool restartAsAdministrator(QWidget* parent, QPushButton* triggerButton,
                            const std::function<void()>& onLaunchedForceQuit) {
    static std::atomic<bool> restarting{false};
    bool expected = false;
    if (!restarting.compare_exchange_strong(expected, true)) {
        return false;  // 防重入/防连点：同一次提权流程只允许一个实例
    }

    QString originalText;
    if (triggerButton != nullptr) {
        originalText = triggerButton->text();
        triggerButton->setEnabled(false);
        triggerButton->setText(QStringLiteral("正在请求管理员权限..."));
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    // ShellExecute 需要 Windows 原生路径；显式 lpDirectory 保证新实例工作目录与旧实例一致
    const QString exeNative = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    const QString dirNative = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const std::wstring exeWide = exeNative.toStdWString();
    const std::wstring dirWide = dirNative.toStdWString();

    SHELLEXECUTEINFOW shellInfo = {};
    shellInfo.cbSize = sizeof(shellInfo);
    // 同步等待 UAC 确认/取消结果，避免调用立即返回后旧进程抢先退出或继续多开
    shellInfo.fMask = SEE_MASK_NOASYNC;
    shellInfo.hwnd = parent != nullptr ? reinterpret_cast<HWND>(parent->window()->winId()) : nullptr;
    shellInfo.lpVerb = L"runas";
    shellInfo.lpFile = exeWide.c_str();
    shellInfo.lpDirectory = dirWide.c_str();
    shellInfo.nShow = SW_SHOWNORMAL;

    const BOOL launched = ShellExecuteExW(&shellInfo);
    const DWORD error = launched ? ERROR_SUCCESS : GetLastError();

    if (!launched) {
        restarting.store(false, std::memory_order_release);
        if (triggerButton != nullptr) {
            triggerButton->setText(originalText);
            triggerButton->setEnabled(true);
        }
        if (error != ERROR_CANCELLED && parent != nullptr) {
            QMessageBox::warning(parent, QStringLiteral("提权启动失败"),
                                 QStringLiteral("无法以管理员身份重启程序（错误码：%1）。").arg(error));
        }
        return false;
    }

    // 提权实例已成功拉起：触发按钮保持禁用，由调用方关闭对话框并强制退出旧进程
    if (onLaunchedForceQuit) {
        onLaunchedForceQuit();
    }
    return true;
}

}  // namespace wpsrecorder::gui
