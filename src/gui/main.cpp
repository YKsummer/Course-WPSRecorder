// wpsrecorder.exe 主入口：启动期安全锁定 -> 高分屏分数倍透传 -> Qt 插件路径死锁
// -> 无头环境自检（--self-test-env）/ 不透明三段式主控台。

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#include <QApplication>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QPalette>
#include <QPainter>
#include <QPixmap>
#include <QPixmapCache>
#include <QString>
#include <QStringList>

#include "FloatingBallWidget.h"
#include "MainWindow.h"
#include "common/DiagnosticLogger.h"
#include "common/MinidumpHandler.h"
#include "common/SecureFileGuard.h"
#include "common/SystemProbe.h"

namespace {

// GUI 子系统程序无控制台：直接写标准输出句柄，重定向管道下可被门禁/单测读取
void writeStdout(const std::string& text) {
    HANDLE handle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

std::string jsonEscape(const std::string& text) {
    std::string escaped;
    escaped.reserve(text.size() + 8);
    for (const char rawChar : text) {
        switch (rawChar) {
            case '\\':
                escaped += "\\\\";
                break;
            case '"':
                escaped += "\\\"";
                break;
            default:
                escaped.push_back(rawChar);
                break;
        }
    }
    return escaped;
}

// 诊断日志根目录：优先 WPSRECORDER_DATA_DIR / WPSRECORDER_USER_DATA_DIR（便携/自动化），否则用户私有 AppData
std::wstring resolveLogDirectory() {
    const QString overrideDir = qEnvironmentVariable("WPSRECORDER_DATA_DIR");
    if (!overrideDir.isEmpty()) {
        const QString logDir = overrideDir + QStringLiteral("/logs");
        QDir().mkpath(logDir);
        return logDir.toStdWString();
    }
    const QString legacyDir = qEnvironmentVariable("WPSRECORDER_USER_DATA_DIR");
    if (!legacyDir.isEmpty()) {
        const QString logDir = legacyDir + QStringLiteral("/logs");
        QDir().mkpath(logDir);
        return logDir.toStdWString();
    }
    return wpsrecorder::common::SecureFileGuard::ensurePrivateAppDataSubdir(L"logs");
}

// 当前 exe 所在目录：便携数据目录 <exe_dir>\data 的根
std::wstring resolveExeDirectory() {
    wchar_t modulePath[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, static_cast<DWORD>(std::size(modulePath)));
    if (length == 0 || length >= std::size(modulePath)) {
        return std::wstring();
    }
    std::wstring fullPath(modulePath, length);
    const std::wstring::size_type slash = fullPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return std::wstring();
    }
    return fullPath.substr(0, slash);
}

// 全局深色 Fusion 调色板：内置样式不加载任何外部 DLL/OpenGL；
// 保证 QTabWidget 子页等未被 QSS 覆盖的原生控件也使用深色底与高对比文字
void applyGlobalDarkPalette(QApplication& app) {
    QApplication::setStyle(QStringLiteral("Fusion"));
    // 关闭弹出动画：下拉框/菜单开合即时响应，避免快速连点被动画延迟吞掉
    QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
    QApplication::setEffectEnabled(Qt::UI_AnimateMenu, false);
    QPalette palette;
    palette.setColor(QPalette::Window, QColor(0x1E, 0x22, 0x2B));
    palette.setColor(QPalette::WindowText, QColor(0xE2, 0xE8, 0xF0));
    palette.setColor(QPalette::Base, QColor(0x12, 0x16, 0x1D));
    palette.setColor(QPalette::AlternateBase, QColor(0x24, 0x2A, 0x35));
    palette.setColor(QPalette::ToolTipBase, QColor(0x1A, 0x1E, 0x26));
    palette.setColor(QPalette::ToolTipText, QColor(0xE7, 0xED, 0xF7));
    palette.setColor(QPalette::Text, QColor(0xE7, 0xED, 0xF7));
    palette.setColor(QPalette::PlaceholderText, QColor(0x8C, 0x97, 0xA8));
    palette.setColor(QPalette::Button, QColor(0x2A, 0x30, 0x3C));
    palette.setColor(QPalette::ButtonText, QColor(0xE7, 0xED, 0xF7));
    palette.setColor(QPalette::BrightText, QColor(0xFF, 0xFF, 0xFF));
    palette.setColor(QPalette::Highlight, QColor(0x2F, 0x6F, 0xDE));
    palette.setColor(QPalette::HighlightedText, QColor(0xFF, 0xFF, 0xFF));
    palette.setColor(QPalette::Disabled, QPalette::WindowText, QColor(0x8B, 0x97, 0xA8));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(0x8B, 0x97, 0xA8));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x8B, 0x97, 0xA8));
    app.setPalette(palette);
}

}  // namespace

int main(int argc, char* argv[]) {
    // 1. 进程首行锁定 DLL 搜索路径（必须在任何 Qt 对象构造之前）
    const bool dllLocked = wpsrecorder::common::SystemProbe::lockProcessDllSearchPaths();

    // 2. 清除外部可能注入的 Qt 插件与 Fontconfig 环境变量
    qunsetenv("QT_PLUGIN_PATH");
    qunsetenv("FONTCONFIG_FILE");
    qunsetenv("FONTCONFIG_PATH");

    // 3. 便携数据目录：默认 <exe_dir>\data（项目内 src/bin/data），彻底绕开 AppData 权限锁；
    //    解析结果显式注入 WPSRECORDER_DATA_DIR，并同步既有 WPSRECORDER_USER_DATA_DIR 约定，
    //    保证设置、水印历史与诊断日志全进程同源指向同一个已验证可写目录
    const std::wstring dataDir = wpsrecorder::common::SecureFileGuard::resolveWritableDataDir(resolveExeDirectory());
    if (!dataDir.empty()) {
        const QString dataDirPath = QString::fromStdWString(dataDir);
        qputenv("WPSRECORDER_DATA_DIR", dataDirPath.toUtf8());
        qputenv("WPSRECORDER_USER_DATA_DIR", dataDirPath.toUtf8());
        QDir().mkpath(dataDirPath);
    }

    // 4. 注册用户隔离崩溃转储与异步诊断日志
    wpsrecorder::common::MinidumpHandler::install(
        wpsrecorder::common::SecureFileGuard::ensurePrivateAppDataSubdir(L"crash"));
    wpsrecorder::common::DiagnosticLogger::instance().start(resolveLogDirectory());

    // 5. 高分屏分数倍透传（必须在 QApplication 构造前设置）
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    QApplication application(argc, argv);
    // 待机内存：图标/样式仅需少量 pixmap 缓存，限制 Qt 默认 10MB 上限，避免闲置缓存占用工作集
    QPixmapCache::setCacheLimit(2048);
    applyGlobalDarkPalette(application);
    QCoreApplication::setApplicationName(QStringLiteral("WPSRecorder"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    // 5. 立即将 Qt 插件搜索路径死锁至安装目录 plugins/
    const QString pluginDir = QCoreApplication::applicationDirPath() + QStringLiteral("/plugins");
    QCoreApplication::setLibraryPaths({pluginDir});

    // 6. 无头环境自检探针（供 GATE-05 与 T-SEC-002/003 自动化验证，不弹窗口）
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--self-test-env") != 0) {
            continue;
        }
        const QStringList paths = QCoreApplication::libraryPaths();
        const bool pluginLockOk = (paths.size() == 1 && paths.front() == pluginDir) &&
                                  qEnvironmentVariableIsEmpty("QT_PLUGIN_PATH") &&
                                  qEnvironmentVariableIsEmpty("FONTCONFIG_FILE") &&
                                  qEnvironmentVariableIsEmpty("FONTCONFIG_PATH");
        std::string json = "{\"dll_locked\":";
        json += dllLocked ? "true" : "false";
        json += ",\"plugin_lock_ok\":";
        json += pluginLockOk ? "true" : "false";
        json += ",\"library_path\":\"";
        json += paths.isEmpty() ? std::string() : jsonEscape(paths.front().toUtf8().constData());
        json += "\"}\n";
        writeStdout(json);
        return pluginLockOk ? 0 : 1;
    }

    // 6b. 悬浮球 4 按钮自绘自检探针（严禁弱化 WDA_EXCLUDEFROMCAPTURE，仅由进程内 QWidget::grab 渲染验收图）
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::strcmp(argv[index], "--self-test-ball") != 0) {
            continue;
        }
        const QString outPath = QString::fromLocal8Bit(argv[index + 1]);
        wpsrecorder::gui::FloatingBallWidget ball;
        ball.setExpandedImmediateForTest(true);
        const QPixmap grabbed = ball.grab();
        constexpr int kPad = 18;
        QPixmap canvas(grabbed.width() + 2 * kPad, grabbed.height() + 2 * kPad);
        canvas.fill(QColor(0x1C, 0x22, 0x2E));
        QPainter painter(&canvas);
        painter.drawPixmap(kPad, kPad, grabbed);
        painter.end();
        return canvas.save(outPath, "PNG") ? 0 : 1;
    }

    // 7. 正常启动不透明三段式主控台
    wpsrecorder::gui::MainWindow mainWindow;
    mainWindow.show();
    return application.exec();
}
