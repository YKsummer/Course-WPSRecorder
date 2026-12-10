#include "GuiUtils.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <QClipboard>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QStringLiteral>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

#include "VolumeCurve.h"
#include "common/DiagnosticLogger.h"
#include "common/IpcSecurity.h"

namespace wpsrecorder::gui {

QString fromWide(const std::wstring& text) {
    return QString::fromStdWString(text);
}

std::wstring toWide(const QString& text) {
    return text.toStdWString();
}

QColor toQColor(const core::ColorRgba& color) {
    return QColor(color.r, color.g, color.b, color.a);
}

core::ColorRgba toColorRgba(const QColor& color) {
    core::ColorRgba rgba;
    rgba.r = static_cast<std::uint8_t>(std::clamp(color.red(), 0, 255));
    rgba.g = static_cast<std::uint8_t>(std::clamp(color.green(), 0, 255));
    rgba.b = static_cast<std::uint8_t>(std::clamp(color.blue(), 0, 255));
    rgba.a = static_cast<std::uint8_t>(std::clamp(color.alpha(), 0, 255));
    return rgba;
}

QString formatDuration(double seconds) {
    const std::int64_t total = seconds > 0.0 ? static_cast<std::int64_t>(seconds) : 0;
    const std::int64_t hours = (total / 3600) % 100;
    const std::int64_t minutes = (total / 60) % 60;
    const std::int64_t remain = total % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(remain, 2, 10, QLatin1Char('0'));
}

QString formatVolumeLabel(int sliderValue, bool muted) {
    if (muted) {
        return QStringLiteral("静音");
    }
    const VolumeMapping mapping = mapSliderToVolume(sliderValue, false);
    if (!mapping.isBoost) {
        return QStringLiteral("%1%").arg(mapping.percent);
    }
    return QStringLiteral("+%1 dB").arg(mapping.dbValue, 0, 'f', 1);
}

QString containerExtension(core::ContainerFormat container) {
    switch (container) {
        case core::ContainerFormat::Mp4:
            return QStringLiteral("mp4");
        case core::ContainerFormat::Mov:
            return QStringLiteral("mov");
        case core::ContainerFormat::Avi:
            return QStringLiteral("avi");
        case core::ContainerFormat::Flv:
            return QStringLiteral("flv");
        case core::ContainerFormat::Wav:
            return QStringLiteral("wav");
        default:
            return QStringLiteral("mp4");
    }
}

QString containerDisplayName(core::ContainerFormat container) {
    return containerExtension(container).toUpper();
}

bool revealFileInExplorer(const QString& filePath, QString* hintOut) {
    if (hintOut != nullptr) {
        hintOut->clear();
    }
    if (filePath.isEmpty()) {
        return false;
    }
    const QFileInfo info(filePath);
    if (!info.exists()) {
        return false;
    }
    const QString nativeFilePath = QDir::toNativeSeparators(info.absoluteFilePath());
    const std::wstring widePath = nativeFilePath.toStdWString();
    const std::wstring dirPath = QDir::toNativeSeparators(info.absolutePath()).toStdWString();

    const auto tryShSelectOnCurrentThread = [&](const char* tag, HRESULT& hrOut) -> bool {
        PIDLIST_ABSOLUTE folderPidl = nullptr;
        PIDLIST_ABSOLUTE itemPidl = nullptr;
        const HRESULT hrFolder = ::SHParseDisplayName(dirPath.c_str(), nullptr, &folderPidl, 0, nullptr);
        const HRESULT hrItem = ::SHParseDisplayName(widePath.c_str(), nullptr, &itemPidl, 0, nullptr);
        bool ok = false;
        hrOut = FAILED(hrFolder) ? hrFolder : hrItem;
        if (SUCCEEDED(hrFolder) && SUCCEEDED(hrItem) && folderPidl != nullptr && itemPidl != nullptr) {
            PCUITEMID_CHILD child = ::ILFindLastID(itemPidl);
            if (child != nullptr) {
                hrOut = ::SHOpenFolderAndSelectItems(folderPidl, 1, &child, 0);
                ok = SUCCEEDED(hrOut);
            }
        }
        if (!ok && itemPidl != nullptr) {
            hrOut = ::SHOpenFolderAndSelectItems(itemPidl, 0, nullptr, 0);
            ok = SUCCEEDED(hrOut);
        }
        if (itemPidl != nullptr) {
            ::ILFree(itemPidl);
        }
        if (folderPidl != nullptr) {
            ::ILFree(folderPidl);
        }
        common::DiagnosticLogger::instance().logf(
            ok ? common::DiagnosticLogger::Level::Info : common::DiagnosticLogger::Level::Warning,
            "revealFileInExplorer[%s]: hrFolder=0x%08lX hrItem=0x%08lX hrSelect=0x%08lX ok=%d", tag,
            static_cast<unsigned long>(hrFolder), static_cast<unsigned long>(hrItem),
            static_cast<unsigned long>(hrOut), ok ? 1 : 0);
        return ok;
    };

    // 通道 1：直接在当前 Qt GUI 主 STA 线程（已由 OleInitialize 初始化并具备完整消息泵）调用 SHOpenFolderAndSelectItems
    HRESULT hrMain = E_FAIL;
    if (tryShSelectOnCurrentThread("main_sta", hrMain)) {
        return true;
    }

    // 通道 2：若当前线程非 STA，则使用独立纯 STA 线程（严禁 COINIT_DISABLE_OLE1DDE 以免阻断 Shell DDE）重试
    bool bgSuccess = false;
    HRESULT hrBg = E_FAIL;
    std::thread staThread([&]() {
        const HRESULT comHr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool needUninit = SUCCEEDED(comHr);
        bgSuccess = tryShSelectOnCurrentThread("bg_sta", hrBg);
        if (needUninit) {
            ::CoUninitialize();
        }
    });
    staThread.join();
    if (bgSuccess) {
        return true;
    }

    // 防呆门禁：若进程因所在目录继承 NTFS「Low Mandatory Level」标签而被内核降权为低完整性（Low Integrity），
    // Windows UIPI 会禁止低完整性进程激活中完整性桌面 Shell，继续强行派生 explorer.exe 必弹 0xc0000142 崩溃框；
    // 此时严禁再派生 explorer.exe，自动将文件路径复制到剪贴板并返回明确指引。
    if (common::IpcSecurity::currentProcessIntegrity() == common::IntegrityTier::LowOrBelow) {
        if (QClipboard* clipboard = QGuiApplication::clipboard()) {
            clipboard->setText(nativeFilePath);
        }
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            "revealFileInExplorer: 进程处于 Low Integrity（目录继承 Low Mandatory Level），禁止派生 explorer.exe 以杜绝 0xc0000142，已复制路径至剪贴板");
        if (hintOut != nullptr) {
            *hintOut = QStringLiteral(
                "当前程序目录带有低完整性受限标签，Windows 禁止直接唤起资源管理器；已复制路径到剪贴板，移至常规目录即可一键定位");
        }
        return false;
    }

    // 通道 3（仅中/高完整性）：从 %SystemRoot% 干净工作目录拉起 explorer.exe /select
    wchar_t winDirBuf[MAX_PATH] = {};
    const UINT winLen = ::GetWindowsDirectoryW(winDirBuf, MAX_PATH);
    std::wstring winDir = (winLen > 0 && winLen < MAX_PATH) ? std::wstring(winDirBuf, winLen) : L"C:\\Windows";
    const std::wstring explorerExe = winDir + L"\\explorer.exe";
    std::wstring cmd = L"\"" + explorerExe + L"\" /select,\"" + widePath + L"\"";
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(explorerExe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_DEFAULT_ERROR_MODE,
                         nullptr, winDir.c_str(), &si, &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return true;
    }

    // 通道 4（末级兜底）：以无系统弹窗标记打开所在目录
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = dirPath.c_str();
    sei.lpDirectory = winDir.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ::ShellExecuteExW(&sei) != FALSE;
}

}  // namespace wpsrecorder::gui
