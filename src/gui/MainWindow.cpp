#include "MainWindow.h"

#include <windows.h>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCursor>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QCoreApplication>
#include <QEvent>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLayoutItem>
#include <QMouseEvent>
#include <QPixmap>
#include <QProcess>
#include <QPushButton>
#include <QShowEvent>
#include <QStringList>
#include <QScreen>
#include <QSettings>
#include <QShortcut>
#include <QSlider>
#include <QStandardPaths>
#include <QStringList>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QVBoxLayout>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "GuiUtils.h"
#include "CountdownOverlayWidget.h"
#include "DropdownComboBox.h"
#include "FloatingBallWidget.h"
#include "PlayerEditorDialog.h"
#include "PreviewCanvasWidget.h"
#include "RecorderEngine.h"
#include "RegionSelector.h"
#include "ScreenAnnotationOverlay.h"
#include "SettingsDialog.h"
#include "WatermarkLayerFactory.h"
#include "layers/CameraPipLayer.h"
#include "layers/CursorClickHighlightLayer.h"
#include "layers/ImageWatermarkLayer.h"
#include "layers/TextWatermarkLayer.h"
#include "WatermarkPanel.h"
#include "WindowInteractionPolicy.h"
#include "WindowPicker.h"
#include "WindowPrivilege.h"
#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"
#include "common/SystemProbe.h"
#include "source/WindowCaptureDiagnostics.h"

namespace wpsrecorder::gui {
namespace {

constexpr int kHotkeyIdBase = 0x6000;
constexpr int kMaxWatermarkLayers = 8;
constexpr int kTitleBarHeight = 36;
constexpr int kControlBarHeight = 64;
constexpr int kResizeBorder = 7;

// 一次性归还闲置物理页（Win7 原生 API）：仅在录制结束回 Idle 时调用，严禁启动期与定时轮询
void trimIdleWorkingSetOnce() {
    ::SetProcessWorkingSetSize(::GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

// 无边框主窗保留 WS_THICKFRAME：既是 Win32 命中的缩放边，也保证系统动画/贴靠正常
void ensureFramelessResizableStyle(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    // 只保留可缩放/系统控制位，显式剥离经典标题栏与厚边框，避免失焦时被绘制白色非客户区
    const LONG_PTR desired = (style & ~(WS_CAPTION | WS_DLGFRAME | WS_BORDER)) | WS_THICKFRAME |
                             WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    if (desired != style) {
        ::SetWindowLongPtrW(hwnd, GWL_STYLE, desired);
        ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

// 用户数据根目录：优先 WPSRECORDER_DATA_DIR（便携 <exe_dir>\data），兼容 WPSRECORDER_USER_DATA_DIR，
// 最后回退 %LOCALAPPDATA%\WPSRecorder（绿色包 / 自动化验收沿用既有约定）
QString userDataDirectory() {
    const QString portableDir = qEnvironmentVariable("WPSRECORDER_DATA_DIR");
    if (!portableDir.isEmpty()) {
        QDir().mkpath(portableDir);
        return portableDir;
    }
    const QString overrideDir = qEnvironmentVariable("WPSRECORDER_USER_DATA_DIR");
    if (!overrideDir.isEmpty()) {
        QDir().mkpath(overrideDir);
        return overrideDir;
    }
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (localAppData.isEmpty()) {
        return QString();
    }
    const QString directory = localAppData + QStringLiteral("/WPSRecorder");
    QDir().mkpath(directory);
    return directory;
}

QString settingsFilePath() {
    const QString directory = userDataDirectory();
    return directory.isEmpty() ? QString() : directory + QStringLiteral("/settings.ini");
}

const char* const kHotkeyKeys[kHotkeyActionCount] = {"hotkeys/startStop", "hotkeys/pauseResume",
                                                     "hotkeys/toggleAnnotation", "hotkeys/showHideMain"};

QToolButton* makeIconButton(QWidget* parent, const QString& iconPath, const QString& tooltip,
                            const QSize& iconSize = QSize(18, 18)) {
    auto* button = new QToolButton(parent);
    button->setObjectName(QStringLiteral("titleButton"));
    button->setIcon(QIcon(iconPath));
    button->setIconSize(iconSize);
    button->setToolTip(tooltip);
    button->setAutoRaise(true);
    button->setCursor(Qt::PointingHandCursor);
    return button;
}

// 预览画布可编辑项哨兵：与 m_watermarks 下标（0..n-1）不冲突的摄像头画中画槽位
constexpr int kCameraPipEditableIndex = 1000;

core::ColorRgba cameraBorderColorForIndex(int index) {
    switch (index) {
        case 1:
            return core::ColorRgba{239, 68, 68, 255};  // 珊瑚红
        case 2:
            return core::ColorRgba{245, 158, 11, 255};  // 琥珀金
        case 3:
            return core::ColorRgba{16, 185, 129, 255};  // 翠绿
        case 4:
            return core::ColorRgba{255, 255, 255, 255};  // 纯白
        case 5:
            return core::ColorRgba{15, 18, 24, 255};  // 纯黑
        case 6:
            return core::ColorRgba{0, 0, 0, 0};  // 无边框
        default:
            return core::ColorRgba{59, 130, 246, 255};  // 科技蓝
    }
}

int cameraBorderWidthForIndex(int index) {
    return index == 6 ? 0 : 3;
}

int cameraBorderColorIndex(const core::ColorRgba& color, int borderWidthPx = 3) {
    if (borderWidthPx <= 0 || color.a == 0) {
        return 6;
    }
    if (color.r == 239 && color.g == 68 && color.b == 68) {
        return 1;
    }
    if (color.r == 245 && color.g == 158 && color.b == 11) {
        return 2;
    }
    if (color.r == 16 && color.g == 185 && color.b == 129) {
        return 3;
    }
    if (color.r == 255 && color.g == 255 && color.b == 255) {
        return 4;
    }
    if (color.r == 15 && color.g == 18 && color.b == 24) {
        return 5;
    }
    return 0;
}

// 轻量深色摄像头画中画配置对话框：开关 / 设备（含模拟源首项）/ 形状 / 边框色 / 镜像
class CameraPipDialog : public QDialog {
public:
    CameraPipDialog(const core::CameraPipConfig& config, const std::vector<std::string>& devices,
                    QWidget* parent)
        : QDialog(parent) {
        setWindowTitle(QStringLiteral("嵌入摄像头画中画"));
        setModal(true);
        setAttribute(Qt::WA_StyledBackground, true);
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(18, 16, 18, 14);
        root->setSpacing(10);

        auto* form = new QFormLayout();
        form->setHorizontalSpacing(12);
        form->setVerticalSpacing(9);

        m_enabled = new QCheckBox(QStringLiteral("启用摄像头画中画"), this);
        m_enabled->setChecked(config.enabled);
        form->addRow(QString(), m_enabled);

        m_device = new DropdownComboBox(this);
        m_device->addItem(QStringLiteral("模拟摄像头（无物理设备可用）"), -1);
        for (std::size_t index = 0; index < devices.size(); ++index) {
            m_device->addItem(QString::fromStdString(devices[index]), static_cast<int>(index));
        }
        const int deviceValue =
            config.mode == core::CameraSourceMode::PhysicalDevice ? config.deviceIndex : -1;
        const int deviceIndex = m_device->findData(deviceValue);
        m_device->setCurrentIndex(deviceIndex >= 0 ? deviceIndex : 0);
        form->addRow(QStringLiteral("视频源"), m_device);

        m_shape = new DropdownComboBox(this);
        m_shape->addItem(QStringLiteral("圆角矩形"), static_cast<int>(core::CameraMaskShape::RoundedRect));
        m_shape->addItem(QStringLiteral("圆形"), static_cast<int>(core::CameraMaskShape::Circle));
        const int shapeIndex = m_shape->findData(static_cast<int>(config.maskShape));
        m_shape->setCurrentIndex(shapeIndex >= 0 ? shapeIndex : 0);
        form->addRow(QStringLiteral("遮罩形状"), m_shape);

        m_borderColor = new DropdownComboBox(this);
        m_borderColor->addItem(QStringLiteral("科技蓝"), 0);
        m_borderColor->addItem(QStringLiteral("珊瑚红"), 1);
        m_borderColor->addItem(QStringLiteral("琥珀金"), 2);
        m_borderColor->addItem(QStringLiteral("翠绿"), 3);
        m_borderColor->addItem(QStringLiteral("纯白"), 4);
        m_borderColor->addItem(QStringLiteral("纯黑"), 5);
        m_borderColor->addItem(QStringLiteral("无边框"), 6);
        const int colorIndex = m_borderColor->findData(cameraBorderColorIndex(config.borderColor, config.borderWidthPx));
        m_borderColor->setCurrentIndex(colorIndex >= 0 ? colorIndex : 0);
        form->addRow(QStringLiteral("边框颜色"), m_borderColor);

        m_mirror = new QCheckBox(QStringLiteral("水平镜像翻转"), this);
        m_mirror->setChecked(config.mirrorHorizontal);
        form->addRow(QString(), m_mirror);
        root->addLayout(form);

        auto* hint = new QLabel(
            QStringLiteral("无物理摄像头时使用内置动态模拟画面（头肩剪影 + 呼吸圆环 + REC 指示）。"
                           "开启后可在预览画布上拖拽移动、4 角等比缩放、滚轮调透明度、右键隐藏或移除。"),
            this);
        hint->setWordWrap(true);
        hint->setObjectName(QStringLiteral("cameraHint"));
        root->addWidget(hint);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("应用"));
        buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(buttons);

        setStyleSheet(QStringLiteral(
            "QDialog { background-color: #1E222B; color: #D7DEEA; }"
            "QLabel { color: #D7DEEA; }"
            "QRadioButton, QCheckBox { padding: 3px; color: #D7DEEA; }"
            "QPushButton { background-color: #2A303C; border: none; border-radius: 4px; padding: 5px 12px;"
            " color: #E7EDF7; }"
            "QPushButton:hover { background-color: #34404F; }"
            "QComboBox { combobox-popup: 0; background-color: #151A22; color: #E7EDF7;"
            " border: 1px solid #2A303C; border-radius: 4px; padding: 4px 8px; min-height: 22px; }"
            "QComboBox QAbstractItemView { background-color: #181D26; color: #E2E8F0;"
            " selection-background-color: #274B87; selection-color: #FFFFFF; }"
            "#cameraHint { color: #B3BECD; }"));
        resize(460, 260);
    }

    core::CameraPipConfig config(const core::CameraPipConfig& base) const {
        core::CameraPipConfig result = base;
        result.enabled = m_enabled->isChecked();
        const int device = m_device->currentData().toInt();
        if (device < 0) {
            result.mode = core::CameraSourceMode::SimulatedDemo;
            result.deviceIndex = 0;
            result.deviceName = "模拟摄像头（无物理设备可用）";
        } else {
            result.mode = core::CameraSourceMode::PhysicalDevice;
            result.deviceIndex = device;
            result.deviceName = m_device->currentText().toStdString();
        }
        result.maskShape = static_cast<core::CameraMaskShape>(m_shape->currentData().toInt());
        const int borderIdx = m_borderColor->currentData().toInt();
        result.borderColor = cameraBorderColorForIndex(borderIdx);
        result.borderWidthPx = cameraBorderWidthForIndex(borderIdx);
        result.mirrorHorizontal = m_mirror->isChecked();
        return result;
    }

private:
    QCheckBox* m_enabled = nullptr;
    DropdownComboBox* m_device = nullptr;
    DropdownComboBox* m_shape = nullptr;
    DropdownComboBox* m_borderColor = nullptr;
    QCheckBox* m_mirror = nullptr;
};

}  // namespace

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QStringLiteral("WPSRecorder"));
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowMinimizeButtonHint);
    // 铁律：不透明无边框主窗体，绝不启用 Qt 半透明背景属性（DWM 黑屏根因）
    resize(1073, 663);
    setMinimumSize(900, 560);
    // 小屏/混合 DPI 环境防越界：按主屏可用区域收敛并居中，避免窗口部分落在屏幕外
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect available = screen->availableGeometry();
        resize(size().boundedTo(available.size()));
        move(available.x() + std::max(0, (available.width() - width()) / 2),
             available.y() + std::max(0, (available.height() - height()) / 2));
    }

    m_hotkeys = HotkeyConflictArbiter::defaultBindings();
    loadSettings();
    ensureDefaultOutputDirectory();
    buildUi();
    applyTheme();
    rebuildLayerBar();
    if (m_titleBar != nullptr) {
        m_titleBar->installEventFilter(this);  // 标题栏原生拖动（startSystemMove / WM_NCLBUTTONDOWN）
    }

    m_durationTimer = new QTimer(this);
    m_durationTimer->setInterval(200);
    connect(m_durationTimer, &QTimer::timeout, this, &MainWindow::updateDurationLabel);
    // 待机不空转：定时器仅在录制/暂停期间由 setSessionState 启停

    m_warningTimer = new QTimer(this);
    m_warningTimer->setSingleShot(true);
    m_warningTimer->setInterval(4200);
    connect(m_warningTimer, &QTimer::timeout, this, [this]() {
        if (m_warningBanner != nullptr) {
            m_warningBanner->hide();
        }
        if (m_locateFileBtn != nullptr) {
            m_locateFileBtn->hide();
        }
    });

    setSessionState(SessionState::Idle);
    applyLoadedState();
    updateVolumeLabel(false);
    updateVolumeLabel(true);
    updateDurationLabel();

    // 桌面悬浮球：跨代隐身策略（Win10 2004+ 排除捕获；低版本录制期间退避托盘）
    m_floatingBallDecision = FloatingBallPolicy::decide(wpsrecorder::common::SystemProbe::detectOsVersion());
    m_floatingBall = new FloatingBallWidget(nullptr);
    m_floatingBall->applyPolicy(m_floatingBallDecision);
    connect(m_floatingBall, &FloatingBallWidget::showMainRequested, this,
            &MainWindow::restoreAndActivateMainWindow);
    connect(m_floatingBall, &FloatingBallWidget::startRequested, this, [this]() {
        if (m_sessionState == SessionState::Idle) {
            startRecording();
        }
    });
    connect(m_floatingBall, &FloatingBallWidget::pauseResumeRequested, this, &MainWindow::onPrimaryActionClicked);
    connect(m_floatingBall, &FloatingBallWidget::stopRequested, this, &MainWindow::onStopClicked);
    connect(m_floatingBall, &FloatingBallWidget::annotationToggleRequested, this,
            &MainWindow::toggleScreenAnnotation);
    connect(m_floatingBall, &FloatingBallWidget::screenshotRequested, this,
            &MainWindow::captureQuickScreenshot);
    connect(m_floatingBall, &FloatingBallWidget::hideBallRequested, this, [this]() {
        // 右键「隐藏悬浮球」：立即隐藏并持久化，托盘/热键仍可唤回主控台重新开启
        setFloatingBallVisibleByUser(false);
        saveSettings();
    });
    connect(m_floatingBall, &FloatingBallWidget::quitRequested, this, [this]() {
        saveSettings();  // 从悬浮球右键退出也必须落盘，禁止丢失本轮设置
        if (m_engine) {
            m_engine->stop();
            m_engine.reset();
        }
        qApp->quit();
    });
    m_floatingBall->setUserVisible(m_showFloatingBall);  // 仅在设置开启时显示桌面悬浮球
    refreshToolkitAndBallLabels();

    // 辅助工具快捷键：无需展开下拉即可打开水印与历史资产库
    auto* watermarkShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+W")), this);
    connect(watermarkShortcut, &QShortcut::activated, this, &MainWindow::openWatermarkPanel);

    // 应用级鼠标过滤：点击画布外区域取消水印选中（仅处理 MouseButtonPress，开销可忽略）
    qApp->installEventFilter(this);

    applyHotkeys();
}

MainWindow::~MainWindow() {
    // 析构期先摘掉应用级过滤器：qApp 生命周期长于本窗，避免后续事件回调悬空 this
    if (qApp != nullptr) {
        qApp->removeEventFilter(this);
    }
    if (m_annotationOverlay != nullptr) {
        m_annotationOverlay->hide();
        delete m_annotationOverlay;
        m_annotationOverlay = nullptr;
    }
    if (m_countdownOverlay != nullptr) {
        m_countdownOverlay->hide();
        delete m_countdownOverlay;
        m_countdownOverlay = nullptr;
    }
    if (m_playerEditorDialog != nullptr) {
        m_playerEditorDialog->close();
        delete m_playerEditorDialog;
        m_playerEditorDialog = nullptr;
    }
    stopIdlePreview();
    if (m_floatingBall != nullptr) {
        m_floatingBall->hide();
        delete m_floatingBall;
        m_floatingBall = nullptr;
    }
    releaseHotkeys();
    if (m_operationThread.joinable()) {
        m_operationThread.join();
    }
    if (m_engine) {
        m_engine->stop();
        m_engine.reset();
    }
}

void MainWindow::buildUi() {
    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    root->addWidget(createTitleBar());

    // 1px 实体暗色分割槽（严禁物理像素镂空透明）
    auto* groove = new QFrame(central);
    groove->setObjectName(QStringLiteral("titleGroove"));
    groove->setFixedHeight(1);
    groove->setFrameShape(QFrame::NoFrame);
    root->addWidget(groove);

    auto* content = new QWidget(central);
    auto* contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(16, 12, 16, 8);
    contentLayout->setSpacing(10);

    // 状态横幅 + 「定位文件」：录制/截图完成后可一键在资源管理器中选中产物
    auto* bannerRow = new QWidget(content);
    auto* bannerLayout = new QHBoxLayout(bannerRow);
    bannerLayout->setContentsMargins(0, 0, 0, 0);
    bannerLayout->setSpacing(8);
    m_warningBanner = new QLabel(bannerRow);
    m_warningBanner->setObjectName(QStringLiteral("warningBanner"));
    m_warningBanner->setWordWrap(true);
    m_warningBanner->hide();
    m_locateFileBtn = new QPushButton(QStringLiteral("定位文件"), bannerRow);
    m_locateFileBtn->setObjectName(QStringLiteral("locateFileButton"));
    m_locateFileBtn->setToolTip(QStringLiteral("在资源管理器中选中最近的录制文件或截图"));
    m_locateFileBtn->setCursor(Qt::PointingHandCursor);
    m_locateFileBtn->setFixedHeight(28);
    m_locateFileBtn->hide();
    bannerLayout->addWidget(m_warningBanner, 1);
    bannerLayout->addWidget(m_locateFileBtn, 0);
    contentLayout->addWidget(bannerRow);
    connect(m_locateFileBtn, &QPushButton::clicked, this, &MainWindow::locateLastArtifact);

    contentLayout->addWidget(createSettingsRow());
    contentLayout->addWidget(createLayerBar());

    m_previewPanel = new QFrame(content);
    m_previewPanel->setObjectName(QStringLiteral("previewPlaceholder"));
    m_previewPanel->setMinimumHeight(220);
    m_previewPanel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    auto* previewLayout = new QVBoxLayout(m_previewPanel);
    previewLayout->setContentsMargins(0, 0, 0, 0);
    m_previewCanvas = new PreviewCanvasWidget(m_previewPanel);
    previewLayout->addWidget(m_previewCanvas, 1);
    // 预览画布交互式水印编辑：拖拽移动/拉柄缩放/滚轮透明度，实时回写图层与待机取景合成器
    connect(m_previewCanvas, &PreviewCanvasWidget::watermarkBoundsEdited, this,
            [this](int index, float x, float y, float width, float height) {
                if (index == kCameraPipEditableIndex) {
                    m_cameraPipConfig.normalizedBounds = core::RectF{x, y, width, height};
                    if (m_idlePreview) {
                        m_idlePreview->updateLayers(buildLayers(false));
                    }
                    pushLayersToActiveEngine();
                    return;
                }
                if (index < 0 || index >= static_cast<int>(m_watermarks.size())) {
                    return;
                }
                WatermarkEntry& entry = m_watermarks[static_cast<std::size_t>(index)];
                const core::RectF bounds{x, y, width, height};
                if (entry.isText) {
                    entry.textPreset.normalizedBounds = bounds;
                } else {
                    entry.imagePreset.normalizedBounds = bounds;
                }
                if (m_idlePreview) {
                    m_idlePreview->updateLayers(buildLayers(false));
                }
                pushLayersToActiveEngine();
                // 覆盖层本地已持有最新矩形：高频拖拽不再回灌刷新，避免重入抖动
            });
    connect(m_previewCanvas, &PreviewCanvasWidget::watermarkOpacityEdited, this,
            [this](int index, int transparencyPercent) {
                if (index == kCameraPipEditableIndex) {
                    m_cameraPipConfig.opacity = core::transparencyPercentToOpacity(transparencyPercent);
                    if (m_idlePreview) {
                        m_idlePreview->updateLayers(buildLayers(false));
                    }
                    pushLayersToActiveEngine();
                    return;
                }
                if (index < 0 || index >= static_cast<int>(m_watermarks.size())) {
                    return;
                }
                WatermarkEntry& entry = m_watermarks[static_cast<std::size_t>(index)];
                if (entry.isText) {
                    const auto alpha = static_cast<std::uint8_t>(
                        std::clamp((100 - transparencyPercent) * 255 / 100, 0, 255));
                    entry.textPreset.textColor.a = alpha;
                } else {
                    entry.imagePreset.opacity = core::transparencyPercentToOpacity(transparencyPercent);
                }
                if (m_idlePreview) {
                    m_idlePreview->updateLayers(buildLayers(false));
                }
                if (m_watermarkPanel != nullptr) {
                    m_watermarkPanel->setImageTransparencyPercent(transparencyPercent);
                }
                pushLayersToActiveEngine();
                // 滚轮调透明度同属高频路径：覆盖层本地状态已同步，不回灌刷新
            });
    // 覆盖层右键菜单：隐藏 / 删除水印直接落到场景图层
    connect(m_previewCanvas, &PreviewCanvasWidget::watermarkVisibilityToggled, this,
            [this](int index, bool visible) {
                if (index == kCameraPipEditableIndex) {
                    m_cameraPipConfig.enabled = visible;
                    saveSettings();
                    rebuildLayerBar();
                    if (m_idlePreview) {
                        m_idlePreview->updateLayers(buildLayers(false));
                    }
                    pushLayersToActiveEngine();
                    refreshEditableWatermarks();
                    return;
                }
                if (index < 0 || index >= static_cast<int>(m_watermarks.size())) {
                    return;
                }
                m_watermarks[static_cast<std::size_t>(index)].visible = visible;
                rebuildLayerBar();
                if (m_idlePreview) {
                    m_idlePreview->updateLayers(buildLayers(false));
                }
                pushLayersToActiveEngine();
                refreshEditableWatermarks();
            });
    connect(m_previewCanvas, &PreviewCanvasWidget::watermarkDeleted, this, [this](int index) {
        if (index == kCameraPipEditableIndex) {
            m_cameraPipConfig.enabled = false;
            m_cameraPipConfigured = false;
            saveSettings();
            rebuildLayerBar();
            if (m_idlePreview) {
                m_idlePreview->updateLayers(buildLayers(false));
            }
            pushLayersToActiveEngine();
            refreshEditableWatermarks();
            showInfo(QStringLiteral("已移除摄像头画中画"));
            return;
        }
        if (index < 0 || index >= static_cast<int>(m_watermarks.size())) {
            return;
        }
        removeWatermark(static_cast<std::size_t>(index));
    });
    m_previewPanel->hide();
    contentLayout->addWidget(m_previewPanel, 1);

    m_idleSpacer = new QWidget(content);
    m_idleSpacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    contentLayout->addWidget(m_idleSpacer, 1);
    root->addWidget(content, 1);
    root->addWidget(createControlBar());

    setCentralWidget(central);
}

QWidget* MainWindow::createTitleBar() {
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("titleBar"));
    bar->setFixedHeight(kTitleBarHeight);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(12, 0, 8, 0);
    layout->setSpacing(8);

    auto* logo = new QLabel(bar);
    logo->setPixmap(QIcon(QStringLiteral(":/icons/logo.svg")).pixmap(20, 20));
    // 静态展示控件不参与命中：点击 Logo/标题文字等同标题栏空白，交由 WM_NCHITTEST 走 HTCAPTION
    logo->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    layout->addWidget(logo);

    auto* title = new QLabel(QStringLiteral("WPSRecorder"), bar);
    title->setObjectName(QStringLiteral("titleText"));
    title->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    layout->addWidget(title);
    layout->addStretch(1);

    auto* settingsButton = makeIconButton(bar, QStringLiteral(":/icons/settings.svg"), QStringLiteral("设置"));
    auto* minimizeButton = makeIconButton(bar, QStringLiteral(":/icons/minimize.svg"), QStringLiteral("最小化"));
    auto* closeButton = makeIconButton(bar, QStringLiteral(":/icons/close.svg"), QStringLiteral("关闭"));
    layout->addWidget(settingsButton);
    layout->addWidget(minimizeButton);
    layout->addWidget(closeButton);

    connect(settingsButton, &QToolButton::clicked, this, &MainWindow::openSettings);
    connect(minimizeButton, &QToolButton::clicked, this, &QWidget::showMinimized);
    connect(closeButton, &QToolButton::clicked, this, &QWidget::close);

    m_titleBar = bar;
    return bar;
}

QWidget* MainWindow::createSettingsRow() {
    auto* row = new QWidget(this);
    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);

    const auto addField = [row, layout](const QString& labelText, QComboBox* combo) {
        auto* label = new QLabel(labelText, row);
        label->setObjectName(QStringLiteral("fieldLabel"));
        layout->addWidget(label);
        layout->addWidget(combo, 1);
    };

    m_captureCombo = new DropdownComboBox(row);
    m_captureCombo->addItem(QStringLiteral("全屏"), static_cast<int>(CaptureMode::FullScreen));
    m_captureCombo->addItem(QStringLiteral("窗口"), static_cast<int>(CaptureMode::Window));
    m_captureCombo->addItem(QStringLiteral("区域"), static_cast<int>(CaptureMode::Region));
    m_captureCombo->addItem(QStringLiteral("不录屏"), static_cast<int>(CaptureMode::None));

    m_audioCombo = new DropdownComboBox(row);
    m_audioCombo->addItem(QStringLiteral("仅系统声"), static_cast<int>(AudioMode::SystemOnly));
    m_audioCombo->addItem(QStringLiteral("仅麦克风"), static_cast<int>(AudioMode::MicrophoneOnly));
    m_audioCombo->addItem(QStringLiteral("混合录制"), static_cast<int>(AudioMode::Mixed));
    m_audioCombo->addItem(QStringLiteral("混合录制（双轨）"), static_cast<int>(AudioMode::MixedDualTrack));
    m_audioCombo->addItem(QStringLiteral("不录音频"), static_cast<int>(AudioMode::None));

    m_resolutionCombo = new DropdownComboBox(row);
    m_resolutionCombo->addItem(QStringLiteral("跟随源尺寸"), QSize(0, 0));
    m_resolutionCombo->addItem(QStringLiteral("360p"), QSize(640, 360));
    m_resolutionCombo->addItem(QStringLiteral("480p"), QSize(854, 480));
    m_resolutionCombo->addItem(QStringLiteral("720p"), QSize(1280, 720));
    m_resolutionCombo->addItem(QStringLiteral("1080p"), QSize(1920, 1080));
    m_resolutionCombo->addItem(QStringLiteral("2K"), QSize(2560, 1440));
    m_resolutionCombo->addItem(QStringLiteral("4K"), QSize(3840, 2160));

    m_containerCombo = new DropdownComboBox(row);
    m_containerCombo->addItem(QStringLiteral("MP4"), static_cast<int>(core::ContainerFormat::Mp4));
    m_containerCombo->addItem(QStringLiteral("MOV"), static_cast<int>(core::ContainerFormat::Mov));
    m_containerCombo->addItem(QStringLiteral("AVI"), static_cast<int>(core::ContainerFormat::Avi));
    m_containerCombo->addItem(QStringLiteral("WAV"), static_cast<int>(core::ContainerFormat::Wav));
    m_containerCombo->addItem(QStringLiteral("FLV"), static_cast<int>(core::ContainerFormat::Flv));

    m_toolkitCombo = new DropdownComboBox(row);
    m_toolkitCombo->addItem(QStringLiteral("辅助工具…"));
    m_toolkitCombo->addItem(QStringLiteral("水印与历史资产库…"));
    m_toolkitCombo->addItem(QStringLiteral("截屏（保存 PNG）"));
    m_toolkitCombo->addItem(QStringLiteral("嵌入摄像头画中画…"));
    m_toolkitCombo->addItem(QStringLiteral("视频列表与剪辑工作台…"));

    addField(QStringLiteral("录制选区"), m_captureCombo);
    addField(QStringLiteral("音频选择"), m_audioCombo);
    addField(QStringLiteral("分辨率"), m_resolutionCombo);
    addField(QStringLiteral("输出格式"), m_containerCombo);
    layout->addWidget(m_toolkitCombo);

    // 紧凑宽度策略：为 4 个参数下拉与辅助工具设置宽度上下界，
    // 避免小屏/高缩放下按最长条目撑宽导致“辅助工具”被挤出窗口
    for (QComboBox* combo : {m_captureCombo, m_audioCombo, m_resolutionCombo, m_containerCombo}) {
        combo->setMinimumWidth(100);
        combo->setMaximumWidth(160);
    }
    m_toolkitCombo->setMinimumWidth(110);
    m_toolkitCombo->setMaximumWidth(150);

    // 使用 activated（选中同项也触发）：区域模式下再次点「区域」可重新拉起框选器重选
    connect(m_captureCombo, QOverload<int>::of(&QComboBox::activated), this,
            &MainWindow::onCaptureModeChanged);
    connect(m_audioCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onAudioModeChanged);
    connect(m_containerCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &MainWindow::onContainerChanged);
    connect(m_toolkitCombo, QOverload<int>::of(&QComboBox::activated), this, &MainWindow::onToolkitActivated);

    m_captureCombo->setCurrentIndex(0);
    m_audioCombo->setCurrentIndex(static_cast<int>(AudioMode::Mixed));
    m_containerCombo->setCurrentIndex(0);
    return row;
}

QWidget* MainWindow::createLayerBar() {
    auto* bar = new QWidget(this);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(10);

    m_previewToggle = new QPushButton(QStringLiteral("实时预览：OFF"), bar);
    m_previewToggle->setObjectName(QStringLiteral("previewToggle"));
    m_previewToggle->setCheckable(true);
    m_previewToggle->setFixedHeight(26);
    m_previewToggle->setToolTip(QStringLiteral("实时 D3D11 画布预览将在 M2 硬件管线阶段开放"));

    auto* layerLabel = new QLabel(QStringLiteral("图层："), bar);
    layerLabel->setObjectName(QStringLiteral("fieldLabel"));

    m_layerPills = new QWidget(bar);
    m_layerPillLayout = new QHBoxLayout(m_layerPills);
    m_layerPillLayout->setContentsMargins(0, 0, 0, 0);
    m_layerPillLayout->setSpacing(8);

    m_videoListBtn = new QPushButton(QStringLiteral("视频列表"), bar);
    m_videoListBtn->setObjectName(QStringLiteral("videoListButton"));
    m_videoListBtn->setFixedHeight(26);
    m_videoListBtn->setCursor(Qt::PointingHandCursor);
    m_videoListBtn->setToolTip(QStringLiteral("打开录制视频列表、全格式内置播放器与剪辑工作台"));

    layout->addWidget(m_previewToggle);
    layout->addWidget(layerLabel);
    layout->addWidget(m_layerPills, 1);
    layout->addWidget(m_videoListBtn);

    connect(m_previewToggle, &QPushButton::toggled, this, &MainWindow::onPreviewToggled);
    connect(m_videoListBtn, &QPushButton::clicked, this, &MainWindow::openPlayerEditorDialog);
    return bar;
}

QWidget* MainWindow::createControlBar() {
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("controlBar"));
    bar->setFixedHeight(kControlBarHeight);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(16, 8, 16, 8);
    layout->setSpacing(10);

    m_primaryButton = new QToolButton(bar);
    m_primaryButton->setObjectName(QStringLiteral("primaryControl"));
    m_primaryButton->setIcon(QIcon(QStringLiteral(":/icons/record.svg")));
    m_primaryButton->setIconSize(QSize(28, 28));
    m_primaryButton->setFixedSize(44, 44);
    m_primaryButton->setToolTip(QStringLiteral("开始录制"));
    m_primaryButton->setCursor(Qt::PointingHandCursor);

    m_stopButton = new QToolButton(bar);
    m_stopButton->setObjectName(QStringLiteral("stopControl"));
    m_stopButton->setIcon(QIcon(QStringLiteral(":/icons/stop.svg")));
    m_stopButton->setIconSize(QSize(22, 22));
    m_stopButton->setFixedSize(44, 44);
    m_stopButton->setToolTip(QStringLiteral("停止录制并保存"));
    m_stopButton->setCursor(Qt::PointingHandCursor);

    m_durationLabel = new QLabel(QStringLiteral("00:00:00"), bar);
    m_durationLabel->setObjectName(QStringLiteral("durationLabel"));
    m_durationLabel->setMinimumWidth(120);

    const auto createVolumeGroup = [bar](QToolButton*& muteButton, QSlider*& slider, QLabel*& valueLabel,
                                         const QString& iconPath, const QString& mutedIconPath,
                                         const QString& tooltip) {
        auto* group = new QWidget(bar);
        auto* layout = new QHBoxLayout(group);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(6);

        muteButton = new QToolButton(group);
        muteButton->setObjectName(QStringLiteral("muteButton"));
        muteButton->setCheckable(true);
        muteButton->setIcon(QIcon(iconPath));
        muteButton->setProperty("mutedIcon", mutedIconPath);
        muteButton->setProperty("normalIcon", iconPath);
        muteButton->setIconSize(QSize(18, 18));
        muteButton->setToolTip(tooltip);
        muteButton->setAutoRaise(true);

        slider = new QSlider(Qt::Horizontal, group);
        slider->setRange(0, 1000);
        slider->setValue(500);
        slider->setFixedWidth(150);

        valueLabel = new QLabel(QStringLiteral("100%"), group);
        valueLabel->setObjectName(QStringLiteral("volumeLabel"));

        layout->addWidget(muteButton);
        layout->addWidget(slider);
        layout->addWidget(valueLabel);
        return group;
    };

    QWidget* systemGroup = createVolumeGroup(m_systemMuteButton, m_systemVolumeSlider, m_systemVolumeLabel,
                                             QStringLiteral(":/icons/volume.svg"),
                                             QStringLiteral(":/icons/volume-muted.svg"),
                                             QStringLiteral("系统声音（点击静音）"));
    QWidget* micGroup = createVolumeGroup(m_micMuteButton, m_micVolumeSlider, m_micVolumeLabel,
                                          QStringLiteral(":/icons/mic.svg"), QStringLiteral(":/icons/mic-muted.svg"),
                                          QStringLiteral("麦克风（点击静音）"));

    layout->addWidget(m_primaryButton);
    layout->addWidget(m_stopButton);
    layout->addSpacing(6);
    layout->addWidget(m_durationLabel);
    layout->addStretch(1);
    layout->addWidget(systemGroup);
    layout->addSpacing(12);
    layout->addWidget(micGroup);

    connect(m_primaryButton, &QToolButton::clicked, this, &MainWindow::onPrimaryActionClicked);
    connect(m_stopButton, &QToolButton::clicked, this, &MainWindow::onStopClicked);
    connect(m_systemVolumeSlider, &QSlider::valueChanged, this, [this](int) { onVolumeChanged(false); });
    connect(m_micVolumeSlider, &QSlider::valueChanged, this, [this](int) { onVolumeChanged(true); });
    connect(m_systemVolumeSlider, &QSlider::sliderReleased, this, [this]() { onVolumeSliderReleased(false); });
    connect(m_micVolumeSlider, &QSlider::sliderReleased, this, [this]() { onVolumeSliderReleased(true); });
    connect(m_systemMuteButton, &QToolButton::toggled, this, [this](bool) { onMuteToggled(false); });
    connect(m_micMuteButton, &QToolButton::toggled, this, [this](bool) { onMuteToggled(true); });
    return bar;
}

void MainWindow::applyTheme() {
    setStyleSheet(QStringLiteral(
        "QMainWindow { background-color: #1E222B; }"
        "#titleBar { background-color: #1A1E26; }"
        "#titleGroove { background-color: #0F1115; }"
        "#titleText { color: #E7EDF7; font-size: 13px; font-weight: 600; }"
        "QToolButton#titleButton { border: none; background: transparent; border-radius: 4px; padding: 4px; }"
        "QToolButton#titleButton:hover { background-color: #2A303C; }"
        "QComboBox { combobox-popup: 0; background-color: #151A22; color: #E7EDF7;"
        " border: 1px solid #2F3848; border-radius: 6px; padding: 5px 26px 5px 10px; min-height: 22px; }"
        "QComboBox:hover { border-color: #4A5A75; background-color: #1A202B; }"
        "QComboBox:on, QComboBox:focus { border-color: #3B82F6; }"
        "QComboBox::drop-down { subcontrol-origin: padding; subcontrol-position: top right; width: 24px;"
        " border: none; background: transparent; }"
        "QComboBox::down-arrow { width: 0px; height: 0px; border-left: 4px solid transparent;"
        " border-right: 4px solid transparent; border-top: 5px solid #9AA8BD; }"
        "QComboBox::down-arrow:on { border-top-color: #3B82F6; }"
        "QComboBox QAbstractItemView { background-color: #181D26; color: #E2E8F0; border: 1px solid #354154;"
        " border-radius: 6px; padding: 4px; outline: none; selection-background-color: #274B87;"
        " selection-color: #FFFFFF; }"
        "QComboBox QAbstractItemView::item { min-height: 28px; padding: 4px 10px; border-radius: 4px; }"
        "QComboBox QAbstractItemView::item:hover { background-color: #232C3B; color: #FFFFFF; }"
        "QComboBox QAbstractItemView::item:selected { background-color: #274B87; color: #FFFFFF; }"
        "QLabel#fieldLabel { color: #AEB9C9; font-size: 12px; }"
        "#warningBanner { background-color: #453615; color: #F5B942; border: 1px solid #7A5F1E;"
        " border-radius: 6px; padding: 6px 10px; }"
        "#infoBanner { background-color: #1D3A2A; color: #7BD8A6; border: 1px solid #2F6B49;"
        " border-radius: 6px; padding: 6px 10px; }"
        "#controlBar { background-color: #1A1E26; border-top: 1px solid #0F1115; }"
        "#durationLabel { color: #E7EDF7; font-family: Consolas, 'Courier New', monospace; font-size: 22px;"
        " font-weight: 600; }"
        "#volumeLabel { color: #AEB9C9; font-size: 11px; min-width: 48px; }"
        "QToolButton#primaryControl, QToolButton#stopControl { border: none; background-color: #242A35;"
        " border-radius: 22px; }"
        "QToolButton#primaryControl:hover, QToolButton#stopControl:hover { background-color: #2F3745; }"
        "QToolButton#primaryControl:disabled, QToolButton#stopControl:disabled { background-color: #1F242E; }"
        "QToolButton#muteButton { border: none; background: transparent; }"
        "QPushButton#previewToggle { background-color: #242A35; border: 1px solid #2A303C; border-radius: 6px;"
        " color: #AEB9C9; padding: 2px 10px; }"
        "QPushButton#previewToggle:checked { border-color: #3C82F6; color: #9FC0FF; }"
        "QPushButton#videoListButton { background-color: #242A35; border: 1px solid #35445E; border-radius: 6px;"
        " color: #DCE6F5; padding: 2px 12px; font-weight: 500; }"
        "QPushButton#videoListButton:hover { background-color: #2E384A; border-color: #3B82F6; color: #FFFFFF; }"
        "QPushButton#locateFileButton { background-color: #242A35; border: 1px solid #2A303C; border-radius: 6px;"
        " color: #AEB9C9; padding: 2px 10px; }"
        "QPushButton#locateFileButton:hover { background-color: #2F3947; color: #FFFFFF; }"
        "QFrame#layerPill { background-color: #242A35; border: 1px solid #2A303C; border-radius: 12px; }"
        "QToolButton#pillButton { border: none; background: transparent; }"
        "QSlider::groove:horizontal { height: 4px; background: #2A303C; border-radius: 2px; }"
        "QSlider::sub-page:horizontal { background: #2F6FDE; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: #E7EDF7; width: 12px; margin: -5px 0; border-radius: 6px; }"
        "#previewPlaceholder { background-color: #12161D; border: 1px dashed #2A303C; border-radius: 8px;"
        " color: #AEB9C9; }"
        "#layerEmpty { color: #8B97A8; font-size: 12px; }"));
}

void MainWindow::showWarning(const QString& message) {
    if (m_warningBanner == nullptr) {
        return;
    }
    if (m_locateFileBtn != nullptr) {
        m_locateFileBtn->hide();
    }
    m_warningBanner->setStyleSheet(QStringLiteral(
        "background-color: #453615; color: #F5B942; border: 1px solid #7A5F1E; border-radius: 6px; padding: 6px 10px;"));
    m_warningBanner->setText(message);
    m_warningBanner->show();
    if (m_warningTimer != nullptr) {
        m_warningTimer->setInterval(4200);
        m_warningTimer->start();
    }
}

void MainWindow::showInfo(const QString& message) {
    if (m_warningBanner == nullptr) {
        return;
    }
    if (m_locateFileBtn != nullptr) {
        m_locateFileBtn->hide();
    }
    m_warningBanner->setStyleSheet(QStringLiteral(
        "background-color: #1D3A2A; color: #7BD8A6; border: 1px solid #2F6B49; border-radius: 6px; padding: 6px 10px;"));
    m_warningBanner->setText(message);
    m_warningBanner->show();
    if (m_warningTimer != nullptr) {
        m_warningTimer->setInterval(4200);
        m_warningTimer->start();
    }
}

void MainWindow::onCaptureModeChanged(int index) {
    const auto next = static_cast<CaptureMode>(m_captureCombo->itemData(index).toInt());
    const ConfigChangeResult result = RecordingConfigValidator::applyCaptureMode(m_configState, next);
    if (!result.accepted) {
        showWarning(QString::fromStdString(result.warning));
        const int previousIndex = m_captureCombo->findData(static_cast<int>(m_configState.captureMode));
        const QSignalBlocker blocker(m_captureCombo);
        m_captureCombo->setCurrentIndex(std::max(0, previousIndex));
        return;
    }
    if (next == CaptureMode::Region) {
        startRegionSelection();
        return;
    }
    if (next == CaptureMode::Window) {
        startWindowSelection();
        return;
    }
    m_configState = result.state;
    m_selectedRegion = core::RectI{};
    m_selectedWindowTitle.clear();
    m_selectedWindowHwnd = nullptr;
    if (!result.warning.empty()) {
        showWarning(QString::fromStdString(result.warning));
    }
    restartIdlePreview();
}

// 选区/窗口选择取消后回退全屏（移交文档 17 任务 3/4 规范）
void MainWindow::revertCaptureModeToFullScreen() {
    m_configState.captureMode = CaptureMode::FullScreen;
    m_selectedRegion = core::RectI{};
    m_selectedWindowTitle.clear();
    m_selectedWindowHwnd = nullptr;
    const int fullScreenIndex = m_captureCombo->findData(static_cast<int>(CaptureMode::FullScreen));
    if (fullScreenIndex >= 0) {
        const QSignalBlocker blocker(m_captureCombo);
        m_captureCombo->setCurrentIndex(fullScreenIndex);
    }
}

void MainWindow::startRegionSelection() {
    stopIdlePreview();  // 选区遮罩与待机取景互斥，避免抢桌面资源
    const bool wasVisible = isVisible();
    if (wasVisible) {
        hide();
    }
    QTimer::singleShot(60, this, [this, wasVisible]() {
        auto* selector = new RegionSelector(this);
        connect(selector, &RegionSelector::recordRequested, this,
                [this, wasVisible](const core::RectI& physicalRect) {
                    if (physicalRect.width <= 0 || physicalRect.height <= 0) {
                        revertCaptureModeToFullScreen();
                        if (wasVisible) {
                            restoreAndActivateMainWindow();
                        }
                        return;
                    }
                    m_selectedRegion = physicalRect;
                    m_selectedWindowTitle.clear();
                    m_selectedWindowHwnd = nullptr;
                    m_configState.captureMode = CaptureMode::Region;
                    const int regionIndex = m_captureCombo->findData(static_cast<int>(CaptureMode::Region));
                    if (regionIndex >= 0) {
                        const QSignalBlocker blocker(m_captureCombo);
                        m_captureCombo->setCurrentIndex(regionIndex);
                    }
                    // 区域模式只确认框选，严禁自动开录：回主控台由用户显式点击开始录制或悬浮球开始
                    restoreAndActivateMainWindow();  // 内含 applyPreviewState()：实时预览 ON 时立刻展示新区域
                    showInfo(QStringLiteral("已确认录制区域：%1×%2（点击开始录制或悬浮球开始）")
                                 .arg(physicalRect.width)
                                 .arg(physicalRect.height));
                });
        connect(selector, &RegionSelector::selectionCanceled, this, [this, wasVisible]() {
            revertCaptureModeToFullScreen();
            if (wasVisible) {
                restoreAndActivateMainWindow();
            }
        });
        selector->begin();
    });
}

void MainWindow::startWindowSelection() {
    WindowPickerDialog dialog(this);
    if (dialog.exec() != QDialog::Accepted) {
        revertCaptureModeToFullScreen();
        return;
    }
    const core::RectI physicalRect = dialog.selectedRect();
    if (physicalRect.width <= 0 || physicalRect.height <= 0) {
        revertCaptureModeToFullScreen();
        return;
    }
    m_selectedRegion = physicalRect;
    m_selectedWindowTitle = dialog.selectedTitle();
    m_selectedWindowHwnd = dialog.selectedWindow();
    m_configState.captureMode = CaptureMode::Window;
    const int windowIndex = m_captureCombo->findData(static_cast<int>(CaptureMode::Window));
    if (windowIndex >= 0) {
        const QSignalBlocker blocker(m_captureCombo);
        m_captureCombo->setCurrentIndex(windowIndex);
    }
    showInfo(QStringLiteral("已选择窗口：%1（%2 × %3）")
                 .arg(dialog.selectedTitle())
                 .arg(physicalRect.width)
                 .arg(physicalRect.height));
    restartIdlePreview();  // 立即切到新窗口画面，杜绝窗口模式预览不同步
}

void MainWindow::onAudioModeChanged(int index) {
    const auto next = static_cast<AudioMode>(m_audioCombo->itemData(index).toInt());
    const ConfigChangeResult result = RecordingConfigValidator::applyAudioMode(m_configState, next);
    if (!result.accepted) {
        showWarning(QString::fromStdString(result.warning));
        const int previousIndex = m_audioCombo->findData(static_cast<int>(m_configState.audioMode));
        const QSignalBlocker blocker(m_audioCombo);
        m_audioCombo->setCurrentIndex(std::max(0, previousIndex));
        return;
    }
    m_configState = result.state;
}

void MainWindow::onContainerChanged(int index) {
    const auto next = static_cast<core::ContainerFormat>(m_containerCombo->itemData(index).toInt());
    const ConfigChangeResult result = RecordingConfigValidator::applyContainer(m_configState, next);
    m_configState = result.state;
    // WAV 会自动把“不录音频”改为系统声，静默同步音频下拉框
    const int audioIndex = m_audioCombo->findData(static_cast<int>(m_configState.audioMode));
    if (audioIndex >= 0 && audioIndex != m_audioCombo->currentIndex()) {
        const QSignalBlocker blocker(m_audioCombo);
        m_audioCombo->setCurrentIndex(audioIndex);
    }
    if (!result.warning.empty()) {
        showWarning(QString::fromStdString(result.warning));
    }
    restartIdlePreview();
}

void MainWindow::onToolkitActivated(int index) {
    if (index == 1) {
        openWatermarkPanel();
    } else if (index == 2) {
        captureQuickScreenshot();
    } else if (index == 3) {
        openCameraPipDialog();
    } else if (index == 4) {
        openPlayerEditorDialog();
    }
    const QSignalBlocker blocker(m_toolkitCombo);
    m_toolkitCombo->setCurrentIndex(0);
}

void MainWindow::onPrimaryActionClicked() {
    switch (m_sessionState) {
        case SessionState::Idle:
            startRecording();
            break;
        case SessionState::Recording:
            if (m_engine && m_engine->pause()) {
                setSessionState(SessionState::Paused);
            }
            break;
        case SessionState::Paused:
            if (m_engine && m_engine->resume()) {
                setSessionState(SessionState::Recording);
            }
            break;
        default:
            break;
    }
}

void MainWindow::onStopClicked() {
    if (m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused) {
        stopRecording();
    }
}

void MainWindow::onPreviewToggled(bool enabled) {
    m_previewUserEnabled = enabled;
    m_previewToggle->setText(enabled ? QStringLiteral("实时预览：ON") : QStringLiteral("实时预览：OFF"));
    m_previewToggle->setToolTip(enabled ? QStringLiteral("实时 D3D11 画布预览已开启（录制中可随时关闭）")
                                        : QStringLiteral("开启后录制中显示实时 D3D11 画布预览"));
    applyPreviewState();
    if (enabled && m_sessionState == SessionState::Idle) {
        showInfo(QStringLiteral("实时预览已开启（D3D11 硬件加速）"));
    }
}

void MainWindow::restoreAndActivateMainWindow() {
    if (isMinimized()) {
        setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
        showNormal();
    } else {
        show();
    }
    raise();
    activateWindow();
    if (m_floatingBall != nullptr) {
        m_floatingBall->setMainWindowHidden(false);
    }
    applyPreviewState();
}

void MainWindow::setFloatingBallVisibleByUser(bool visible) {
    m_showFloatingBall = visible;
    if (m_floatingBall != nullptr) {
        m_floatingBall->setUserVisible(visible);
    }
}

void MainWindow::applyPreviewState() {
    const bool recordingActive =
        m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused;
    const bool visibleAndNormal = isVisible() && !isMinimized();
    // 录制中由引擎推帧；Idle 态由独立取景控制器推帧（零 FFmpeg 依赖）
    const bool recordPreview = m_previewUserEnabled && recordingActive && visibleAndNormal;
    const bool idlePreview = m_previewUserEnabled && m_sessionState == SessionState::Idle && visibleAndNormal;
    if (m_previewPanel != nullptr) {
        m_previewPanel->setVisible(m_previewUserEnabled);
    }
    if (m_idleSpacer != nullptr) {
        m_idleSpacer->setVisible(!m_previewUserEnabled);
    }
    if (m_previewCanvas != nullptr) {
        m_previewCanvas->setPreviewActive(recordPreview || idlePreview);
    }
    if (m_engine != nullptr) {
        m_engine->setPreviewEnabled(recordPreview);
    }
    if (idlePreview) {
        startIdlePreviewIfNeeded();
    } else {
        stopIdlePreview();
    }
    refreshEditableWatermarks();
}

void MainWindow::refreshEditableWatermarks() {
    if (m_previewCanvas == nullptr) {
        return;
    }
    std::vector<EditableWatermark> items;
    items.reserve(m_watermarks.size());
    for (std::size_t index = 0; index < m_watermarks.size(); ++index) {
        const WatermarkEntry& entry = m_watermarks[index];
        if (!entry.visible) {
            continue;
        }
        const core::RectF& bounds =
            entry.isText ? entry.textPreset.normalizedBounds : entry.imagePreset.normalizedBounds;
        EditableWatermark item;
        item.index = static_cast<int>(index);
        item.isImage = !entry.isText;
        item.x = bounds.x;
        item.y = bounds.y;
        item.width = bounds.width;
        item.height = bounds.height;
        if (entry.isText) {
            item.transparencyPercent =
                100 - static_cast<int>(std::lround(static_cast<double>(entry.textPreset.textColor.a) * 100.0 / 255.0));
        } else {
            item.transparencyPercent =
                core::opacityToTransparencyPercent(static_cast<float>(entry.imagePreset.opacity));
        }
        items.push_back(item);
    }
    // 摄像头画中画作为可编辑项追加在最后：强制 4 角等比缩放，拖拽/滚轮透明度/右键隐藏移除复用同一套交互
    if (m_cameraPipConfig.enabled) {
        EditableWatermark item;
        item.index = kCameraPipEditableIndex;
        item.isImage = true;
        item.isCamera = true;
        item.lockAspectRatio = true;
        item.x = m_cameraPipConfig.normalizedBounds.x;
        item.y = m_cameraPipConfig.normalizedBounds.y;
        item.width = m_cameraPipConfig.normalizedBounds.width;
        item.height = m_cameraPipConfig.normalizedBounds.height;
        item.transparencyPercent = core::opacityToTransparencyPercent(m_cameraPipConfig.opacity);
        items.push_back(item);
    }
    m_previewCanvas->setEditableWatermarks(items);
}

void MainWindow::startIdlePreviewIfNeeded() {
    if (m_idlePreview && m_idlePreview->isRunning()) {
        return;
    }
    if (m_previewCanvas == nullptr) {
        return;
    }
    if (m_configState.captureMode == CaptureMode::None ||
        m_configState.container == core::ContainerFormat::Wav) {
        m_previewCanvas->setPreviewActive(false);  // 先销毁裸 Win32 宿主，提示文字才不会被黑窗遮挡
        m_previewCanvas->setIdleHintText(QStringLiteral("当前为纯音频模式，无视频画面"));
        return;
    }
    if (m_configState.captureMode == CaptureMode::Window &&
        (m_selectedWindowHwnd == nullptr || !::IsWindow(static_cast<HWND>(m_selectedWindowHwnd)))) {
        m_previewCanvas->setPreviewActive(false);
        m_previewCanvas->setIdleHintText(QStringLiteral("请先选择目标窗口"));
        return;
    }

    core::SourceConfig sourceConfig;
    sourceConfig.targetFps = 20;
    if (m_configState.captureMode == CaptureMode::Region && m_selectedRegion.width > 0 &&
        m_selectedRegion.height > 0) {
        sourceConfig.region = m_selectedRegion;
    } else if (m_configState.captureMode == CaptureMode::Window) {
        sourceConfig.targetWindow = m_selectedWindowHwnd;
    }
    m_previewCanvas->setIdleHintText(QString());
    auto controller = std::make_unique<IdlePreviewController>();
    PreviewCanvasWidget* canvas = m_previewCanvas;
    const bool started = controller->start(
        sourceConfig, buildLayers(false),
        [canvas](const std::uint8_t* bgra, int width, int height, int stride) {
            if (canvas != nullptr) {
                canvas->submitFrameBgra(bgra, width, height, stride);
            }
        },
        [this](const QString& hint) {
            QMetaObject::invokeMethod(
                this, [this, hint]() {
                    if (m_previewCanvas != nullptr) {
                        m_previewCanvas->setPreviewActive(false);  // 宿主窗口先销毁再显示提示
                        m_previewCanvas->setIdleHintText(hint);
                    }
                },
                Qt::QueuedConnection);
        });
    if (started) {
        m_idlePreview = std::move(controller);
    }
}

void MainWindow::stopIdlePreview() {
    if (m_idlePreview) {
        m_idlePreview->stop();
        m_idlePreview.reset();
    }
}

void MainWindow::restartIdlePreview() {
    if (!m_idlePreview) {
        applyPreviewState();
        return;
    }
    stopIdlePreview();
    applyPreviewState();
}

void MainWindow::hideEvent(QHideEvent* event) {
    QMainWindow::hideEvent(event);
    applyPreviewState();
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    ensureFramelessResizableStyle(reinterpret_cast<HWND>(winId()));
    // 区域选区 hide()→show() 后 Qt5 backing store 偶发停滞，强制整窗重绘兜底
    QTimer::singleShot(0, this, [this]() {
        if (isVisible()) {
            ::RedrawWindow(reinterpret_cast<HWND>(winId()), nullptr, nullptr,
                           RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        }
    });
    applyPreviewState();
}

void MainWindow::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    if (event != nullptr && event->type() == QEvent::WindowStateChange) {
        applyPreviewState();
    }
}

void MainWindow::onVolumeChanged(bool microphone) {
    if (microphone) {
        m_micVolumeValue = m_micVolumeSlider->value();
    } else {
        m_systemVolumeValue = m_systemVolumeSlider->value();
    }
    updateVolumeLabel(microphone);
    if (m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused) {
        applyAudioParametersToEngine();
    }
}

void MainWindow::onVolumeSliderReleased(bool microphone) {
    QSlider* slider = microphone ? m_micVolumeSlider : m_systemVolumeSlider;
    if (slider == nullptr) {
        return;
    }
    const int snapped = snapVolumeSlider(slider->value());
    if (snapped != slider->value()) {
        slider->setValue(snapped);  // 中点磁吸：仅释放瞬间吸附 100% (0.0 dB)
    }
}

void MainWindow::updateVolumeLabel(bool microphone) {
    QSlider* slider = microphone ? m_micVolumeSlider : m_systemVolumeSlider;
    QLabel* label = microphone ? m_micVolumeLabel : m_systemVolumeLabel;
    const bool muted = microphone ? m_micMuted : m_systemMuted;
    if (slider != nullptr && label != nullptr) {
        label->setText(formatVolumeLabel(slider->value(), muted));
    }
}

void MainWindow::onMuteToggled(bool microphone) {
    QToolButton* button = microphone ? m_micMuteButton : m_systemMuteButton;
    if (button == nullptr) {
        return;
    }
    const bool muted = button->isChecked();
    if (microphone) {
        m_micMuted = muted;
    } else {
        m_systemMuted = muted;
    }
    button->setIcon(QIcon(button->property(muted ? "mutedIcon" : "normalIcon").toString()));
    updateVolumeLabel(microphone);
    if (m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused) {
        applyAudioParametersToEngine();
    }
}

// 将双段音量滑块与静音开关折算为线性增益，热更新到录制引擎的混音器（原子写，无锁）
void MainWindow::applyAudioParametersToEngine() {
    if (!m_engine) {
        return;
    }
    const int systemSlider = m_systemVolumeSlider != nullptr ? m_systemVolumeSlider->value() : m_systemVolumeValue;
    const int micSlider = m_micVolumeSlider != nullptr ? m_micVolumeSlider->value() : m_micVolumeValue;
    const VolumeMapping systemMapping = mapSliderToVolume(systemSlider, m_systemMuted);
    const VolumeMapping micMapping = mapSliderToVolume(micSlider, m_micMuted);
    m_engine->setSystemGain(static_cast<float>(systemMapping.linearGain));
    m_engine->setMicGain(static_cast<float>(micMapping.linearGain));
    m_engine->setSystemMuted(m_systemMuted);
    m_engine->setMicMuted(m_micMuted);
}

void MainWindow::updateDurationLabel() {
    if (m_durationLabel == nullptr) {
        return;
    }
    if ((m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused) && m_engine) {
        m_lastDurationSec = m_engine->stats().durationSec;
    }
    m_durationLabel->setText(formatDuration(m_lastDurationSec));
    if (m_floatingBall != nullptr && m_sessionState != SessionState::Idle) {
        m_floatingBall->setElapsedSeconds(static_cast<int>(m_lastDurationSec));
    }
}

void MainWindow::setSessionState(SessionState state) {
    m_sessionState = state;
    if (m_durationTimer != nullptr) {
        const bool active = state == SessionState::Recording || state == SessionState::Paused;
        if (active) {
            if (!m_durationTimer->isActive()) {
                m_durationTimer->start(200);
            }
        } else {
            m_durationTimer->stop();
        }
    }
    refreshControlState();
    updateFloatingBallState();
}

void MainWindow::updateFloatingBallState() {
    if (m_floatingBall == nullptr) {
        return;
    }
    const bool active = m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused;
    m_floatingBall->setRecordingState(active, m_sessionState == SessionState::Paused);
    m_floatingBall->setElapsedSeconds(static_cast<int>(m_lastDurationSec));

    if (!m_floatingBallDecision.hideDuringRecording) {
        return;
    }
    if (active && !m_trayFallbackActive) {
        m_floatingBall->setTrayFallbackActive(true);
        m_trayFallbackActive = true;
    } else if (!active && m_trayFallbackActive) {
        m_floatingBall->setTrayFallbackActive(false);
        m_trayFallbackActive = false;
    }
}

void MainWindow::refreshControlState() {
    const bool idle = m_sessionState == SessionState::Idle;
    for (QComboBox* combo : {m_captureCombo, m_audioCombo, m_resolutionCombo, m_containerCombo, m_toolkitCombo}) {
        if (combo != nullptr) {
            combo->setEnabled(idle);
        }
    }
    if (m_previewToggle != nullptr) {
        // 录制中允许热切换预览；仅启动/停止的过渡态禁用
        m_previewToggle->setEnabled(m_sessionState != SessionState::Starting &&
                                    m_sessionState != SessionState::Stopping);
    }
    if (m_primaryButton != nullptr) {
        m_primaryButton->setEnabled(m_sessionState != SessionState::Starting &&
                                    m_sessionState != SessionState::Stopping);
        switch (m_sessionState) {
            case SessionState::Recording:
                m_primaryButton->setIcon(QIcon(QStringLiteral(":/icons/pause.svg")));
                m_primaryButton->setToolTip(QStringLiteral("暂停录制"));
                break;
            case SessionState::Paused:
                m_primaryButton->setIcon(QIcon(QStringLiteral(":/icons/play.svg")));
                m_primaryButton->setToolTip(QStringLiteral("继续录制"));
                break;
            default:
                m_primaryButton->setIcon(QIcon(QStringLiteral(":/icons/record.svg")));
                m_primaryButton->setToolTip(QStringLiteral("开始录制"));
                break;
        }
    }
    if (m_stopButton != nullptr) {
        m_stopButton->setEnabled(m_sessionState == SessionState::Recording ||
                                 m_sessionState == SessionState::Paused);
    }
}

namespace {
// 校验并创建输出目录：先校验最近存在祖先，再 mkpath，最后复检目标目录本身
bool prepareOutputDirectory(const QString& directory) {
    if (directory.isEmpty()) {
        return false;
    }
    const QString probePath = directory + QStringLiteral("/.wpsrecorder_probe.mp4");
    QString ancestor = directory;
    while (ancestor.size() > QDir::rootPath().size() && !QFileInfo(ancestor).exists()) {
        ancestor = QFileInfo(ancestor).path();
    }
    if (!QFileInfo(ancestor).isDir()) {
        return false;
    }
    const std::wstring wideAncestorProbe =
        toWide(QDir::toNativeSeparators(ancestor + QStringLiteral("/.wpsrecorder_probe.mp4")));
    if (!common::SecureFileGuard::validateOutputParentDirectory(wideAncestorProbe)) {
        return false;
    }
    if (!QDir().mkpath(directory)) {
        return false;
    }
    return common::SecureFileGuard::validateOutputParentDirectory(
        toWide(QDir::toNativeSeparators(probePath)));
}
}  // namespace

QString MainWindow::fallbackOutputDirectory() const {
    // 默认落盘到“项目根目录/WPSRecorder”：exe 位于 src/bin，向上最多 3 级查找 CMakeLists.txt
    QDir projectRoot(QCoreApplication::applicationDirPath());
    for (int depth = 0; depth < 4; ++depth) {
        if (QFileInfo::exists(projectRoot.filePath(QStringLiteral("CMakeLists.txt")))) {
            return projectRoot.filePath(QStringLiteral("WPSRecorder"));
        }
        if (!projectRoot.cdUp()) {
            break;
        }
    }
    // 绿色包/独立部署：exe 同级 WPSRecorder
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("WPSRecorder"));
}

// 开箱即录：启动时自动在项目目录创建 WPSRecorder；旧版“系统视频目录”默认值视为未配置并迁移
void MainWindow::ensureDefaultOutputDirectory() {
    const QString movies = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    const QString legacyDefault =
        movies.isEmpty() ? QString() : QDir(movies).filePath(QStringLiteral("WPSRecorder"));

    QStringList candidates;
    const bool configuredUsable = !m_outputDirectory.isEmpty() && QFileInfo(m_outputDirectory).isDir();
    const bool isLegacyDefault =
        !legacyDefault.isEmpty() &&
        QDir::cleanPath(m_outputDirectory).compare(QDir::cleanPath(legacyDefault), Qt::CaseInsensitive) == 0;
    if (configuredUsable && !isLegacyDefault) {
        candidates << m_outputDirectory;
    } else {
        candidates << fallbackOutputDirectory();
        if (!legacyDefault.isEmpty()) {
            candidates << legacyDefault;
        }
        const QString localAppData = QString::fromLocal8Bit(qgetenv("LOCALAPPDATA"));
        if (!localAppData.isEmpty()) {
            candidates << QDir(localAppData).filePath(QStringLiteral("WPSRecorder/Recordings"));
        }
    }

    for (const QString& directory : candidates) {
        if (!prepareOutputDirectory(directory)) {
            continue;
        }
        m_outputDirectory = directory;
        const QString path = settingsFilePath();
        if (!path.isEmpty()) {
            QSettings settings(path, QSettings::IniFormat);
            settings.setValue(QStringLiteral("output/directory"), directory);
            settings.sync();
        }
        return;
    }
}

QString MainWindow::defaultOutputDirectory() const {
    if (!m_outputDirectory.isEmpty()) {
        QDir configured(m_outputDirectory);
        if (configured.exists() || configured.mkpath(m_outputDirectory)) {
            return m_outputDirectory;
        }
    }
    // 兜底：设置缺失或目录被删除时仍按设计默认路径自动重建，绝不强迫用户先选目录
    const QString fallback = fallbackOutputDirectory();
    if (!fallback.isEmpty()) {
        QDir().mkpath(fallback);
        return fallback;
    }
    QString directory = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (directory.isEmpty()) {
        directory = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    }
    if (directory.isEmpty()) {
        directory = QDir::homePath();
    }
    QDir().mkpath(directory);
    return directory;
}

QString MainWindow::makeOutputFilePath(const QString& directory, core::ContainerFormat container) const {
    const QString base = QStringLiteral("WPSRecorder_%1").arg(
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    const QString extension = containerExtension(container);
    QString path = QStringLiteral("%1/%2.%3").arg(directory, base, extension);
    int suffix = 1;
    while (QFileInfo::exists(path)) {
        path = QStringLiteral("%1/%2_%3.%4").arg(directory, base).arg(suffix++).arg(extension);
    }
    return path;
}

bool MainWindow::buildRecordingConfig(core::RecordingConfig& config, std::wstring& outputPath,
                                      QString& error) {
    const QString directory = defaultOutputDirectory();
    if (directory.isEmpty()) {
        error = QStringLiteral("无法定位视频输出目录");
        return false;
    }
    const QString filePath = makeOutputFilePath(directory, m_configState.container);
    const std::wstring widePath = toWide(QDir::toNativeSeparators(filePath));
    if (!common::SecureFileGuard::validateOutputParentDirectory(widePath)) {
        error = QStringLiteral("输出目录未通过安全校验，请更换保存位置");
        return false;
    }

    config = core::RecordingConfig{};
    config.container = m_configState.container;
    config.outputPath = widePath;
    outputPath = widePath;
    config.fps = m_captureFps;
    config.audioOnly = (m_configState.captureMode == CaptureMode::None) ||
                       (m_configState.container == core::ContainerFormat::Wav);
    config.enableAudio = m_configState.audioMode != AudioMode::None;
    config.useTestToneAudio = false;  // 真实 WASAPI 采集（M2-S1），单测另用 tone/silent 源
    switch (m_configState.audioMode) {
        case AudioMode::SystemOnly:
            config.audioCaptureMode = core::AudioCaptureMode::SystemOnly;
            break;
        case AudioMode::MicrophoneOnly:
            config.audioCaptureMode = core::AudioCaptureMode::MicrophoneOnly;
            break;
        case AudioMode::Mixed:
            config.audioCaptureMode = core::AudioCaptureMode::Mixed;
            break;
        case AudioMode::MixedDualTrack:
            // 「混合录制（双轨）」：系统声/麦克风各一条 AAC 轨（容器不支持时由 muxer 回退单轨）
            config.audioCaptureMode = core::AudioCaptureMode::Mixed;
            config.separateAudioTracks = true;
            break;
        case AudioMode::None:
            config.audioCaptureMode = core::AudioCaptureMode::None;
            break;
    }
    config.audioSampleRate = m_audioSampleRate;
    config.audioChannels = 2;
    // 设置页码率档位：0 = 自动档（libx264 走 CRF 23），>0 显式透传至软/硬编
    config.videoBitrate = m_videoBitrateKbps > 0 ? m_videoBitrateKbps * 1000 : 0;
    config.encoderPreference = m_encoderPreference;
    config.captureCursor = m_recordCursor;

    const QSize size = m_resolutionCombo->currentData().toSize();
    config.outputSize = core::Size2i{size.width(), size.height()};

    if (!config.audioOnly && m_configState.captureMode == CaptureMode::Region) {
        if (m_selectedRegion.width <= 0 || m_selectedRegion.height <= 0) {
            error = QStringLiteral("请先选择录制区域");
            return false;
        }
        config.source.region = m_selectedRegion;
    } else if (!config.audioOnly && m_configState.captureMode == CaptureMode::Window) {
        if (m_selectedWindowHwnd == nullptr || m_selectedRegion.width <= 0 || m_selectedRegion.height <= 0) {
            error = QStringLiteral("请先选择目标窗口");
            return false;
        }
        config.source.targetWindow = m_selectedWindowHwnd;
        config.source.region = m_selectedRegion;
    }
    config.layers = buildLayers();
    return true;
}

void MainWindow::pushLayersToActiveEngine() {
    if (m_engine == nullptr) {
        return;
    }
    if (m_sessionState != SessionState::Recording && m_sessionState != SessionState::Paused) {
        return;
    }
    // 录制线程在下一次合成前原子替换图层快照：拖拽/缩放/隐藏/删除当帧即可见
    m_engine->updateLayers(buildLayers(true));
}

void MainWindow::refreshToolkitAndBallLabels() {
    const QString upper = m_screenshotFormat.trimmed().toUpper();
    m_screenshotFormat = (upper == QStringLiteral("JPG") || upper == QStringLiteral("BMP"))
                             ? upper
                             : QStringLiteral("PNG");
    if (m_toolkitCombo != nullptr && m_toolkitCombo->count() > 2) {
        m_toolkitCombo->setItemText(2, QStringLiteral("截屏（保存 %1）").arg(m_screenshotFormat));
    }
    if (m_floatingBall != nullptr) {
        m_floatingBall->setScreenshotFormatLabel(m_screenshotFormat);
    }
}

void MainWindow::calibrateCameraPipAspect(core::CameraMaskShape targetShape) {
    // 计算当前画布像素宽高比：优先使用选中区域/窗口，全屏取主显示器物理尺寸
    int canvasW = ::GetSystemMetrics(SM_CXSCREEN);
    int canvasH = ::GetSystemMetrics(SM_CYSCREEN);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const HMONITOR primary = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (primary != nullptr && ::GetMonitorInfoW(primary, &mi) != FALSE) {
        canvasW = mi.rcMonitor.right - mi.rcMonitor.left;
        canvasH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    }
    if ((m_configState.captureMode == CaptureMode::Region || m_configState.captureMode == CaptureMode::Window) &&
        m_selectedRegion.width > 0 && m_selectedRegion.height > 0) {
        canvasW = m_selectedRegion.width;
        canvasH = m_selectedRegion.height;
    }
    const float canvasAspect = (canvasW > 0 && canvasH > 0)
                                   ? (static_cast<float>(canvasW) / static_cast<float>(canvasH))
                                   : (16.0f / 9.0f);
    const float desiredPixelAspect =
        (targetShape == core::CameraMaskShape::Circle) ? 1.0f : (16.0f / 9.0f);
    const float normAspect = desiredPixelAspect / canvasAspect;
    float h = std::clamp(m_cameraPipConfig.normalizedBounds.height, 0.14f, 0.45f);
    float w = h * normAspect;
    if (w > 0.45f) {
        w = 0.45f;
        h = w / normAspect;
    }
    if (w < 0.08f) {
        w = 0.08f;
        h = w / normAspect;
    }
    const float x = std::clamp(m_cameraPipConfig.normalizedBounds.x, 0.0f, std::max(0.0f, 1.0f - w));
    const float y = std::clamp(m_cameraPipConfig.normalizedBounds.y, 0.0f, std::max(0.0f, 1.0f - h));
    m_cameraPipConfig.normalizedBounds = core::RectF{x, y, w, h};
}

std::vector<std::shared_ptr<core::ICompositorLayer>> MainWindow::buildLayers(bool forRecording) {
    std::vector<std::shared_ptr<core::ICompositorLayer>> layers;
    int zOrder = 10;
    for (WatermarkEntry& entry : m_watermarks) {
        if (!entry.visible) {
            zOrder += 10;
            continue;
        }
        if (entry.isText) {
            // 文字图层：复用缓存对象，仅就地同步文本/颜色/透明度/边界，拖拽期零重建
            if (!entry.cachedLayer) {
                entry.cachedLayer = createTextWatermarkLayer(entry.textPreset, zOrder);
            }
            if (auto* textLayer = dynamic_cast<core::TextWatermarkLayer*>(entry.cachedLayer.get())) {
                textLayer->setTextTemplate(entry.textPreset.text);
                textLayer->setTextColor(entry.textPreset.textColor);
                // 不额外 setOpacity：TextWatermarkLayer 已按 textColor.a 输出 Alpha，二次乘算会让透明度平方衰减
                textLayer->setNormalizedBounds(entry.textPreset.normalizedBounds);
                textLayer->setZOrder(zOrder);
                textLayer->setVisible(true);
            }
            if (entry.cachedLayer) {
                layers.push_back(entry.cachedLayer);
            }
        } else {
            // 图片图层：仅在首次创建时做磁盘安全校验与 WIC 解码，后续原地改边界/透明度
            if (!entry.cachedLayer) {
                QString layerError;
                entry.cachedLayer = createImageWatermarkLayer(entry.imagePreset, zOrder, &layerError);
            }
            if (auto* imageLayer = dynamic_cast<core::ImageWatermarkLayer*>(entry.cachedLayer.get())) {
                imageLayer->setOpacity(entry.imagePreset.opacity);
                imageLayer->setNormalizedBounds(entry.imagePreset.normalizedBounds);
                imageLayer->setZOrder(zOrder);
                imageLayer->setVisible(true);
            }
            if (entry.cachedLayer) {
                layers.push_back(entry.cachedLayer);
            }
        }
        zOrder += 10;
    }
    // 真实鼠标指针 + 点击高亮：非纯音频模式下，录制期只要任一开启即挂载；待机预览仅挂载点击高亮避免双光标重影
    const bool hasVideoSurface = m_configState.captureMode != CaptureMode::None &&
                                 m_configState.container != core::ContainerFormat::Wav;
    const bool drawCursorNow = forRecording && m_recordCursor;
    if (hasVideoSurface && (drawCursorNow || m_clickHighlightEnabled)) {
        if (!m_cursorClickLayer) {
            m_cursorClickLayer = std::make_shared<core::CursorClickHighlightLayer>();
        }
        if (auto* clickLayer = dynamic_cast<core::CursorClickHighlightLayer*>(m_cursorClickLayer.get())) {
            clickLayer->setDrawCursor(drawCursorNow);
            clickLayer->setClickHighlightEnabled(m_clickHighlightEnabled);
            clickLayer->setHighlightStyle(cursorClickHighlightColor(m_clickHighlightColor),
                                          m_clickHighlightRadius);
            // 全屏模式严格取主显示器物理矩形（双屏下不再因 SM_XVIRTUALSCREEN 偏移）
            int left = 0;
            int top = 0;
            int width = ::GetSystemMetrics(SM_CXSCREEN);
            int height = ::GetSystemMetrics(SM_CYSCREEN);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            const HMONITOR primary = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            if (primary != nullptr && ::GetMonitorInfoW(primary, &mi) != FALSE) {
                left = mi.rcMonitor.left;
                top = mi.rcMonitor.top;
                width = mi.rcMonitor.right - mi.rcMonitor.left;
                height = mi.rcMonitor.bottom - mi.rcMonitor.top;
            }
            if (m_configState.captureMode == CaptureMode::Region && m_selectedRegion.width > 0 &&
                m_selectedRegion.height > 0) {
                left = m_selectedRegion.x;
                top = m_selectedRegion.y;
                width = m_selectedRegion.width;
                height = m_selectedRegion.height;
            } else if (m_configState.captureMode == CaptureMode::Window) {
                RECT wr{};
                if (m_selectedWindowHwnd != nullptr &&
                    ::GetWindowRect(static_cast<HWND>(m_selectedWindowHwnd), &wr) != FALSE &&
                    wr.right > wr.left && wr.bottom > wr.top) {
                    left = wr.left;
                    top = wr.top;
                    width = wr.right - wr.left;
                    height = wr.bottom - wr.top;
                } else if (m_selectedRegion.width > 0 && m_selectedRegion.height > 0) {
                    left = m_selectedRegion.x;
                    top = m_selectedRegion.y;
                    width = m_selectedRegion.width;
                    height = m_selectedRegion.height;
                }
            }
            clickLayer->setSourceDesktopRect(left, top, width, height);
            clickLayer->setZOrder(900);
            clickLayer->setVisible(true);
        }
        if (m_cursorClickLayer) {
            layers.push_back(m_cursorClickLayer);
        }
    }
    // 摄像头画中画：最顶层图层，预览拖拽期间原地改配置，录制引擎当帧热更新
    if (m_cameraPipConfig.enabled) {
        if (!m_cameraPipLayer) {
            m_cameraPipLayer = std::make_shared<core::CameraPipLayer>(m_cameraPipConfig);
        } else {
            m_cameraPipLayer->setConfig(m_cameraPipConfig);
        }
        m_cameraPipLayer->setZOrder(950);
        layers.push_back(m_cameraPipLayer);
    }
    return layers;
}

void MainWindow::startRecording() {
    if (m_sessionState != SessionState::Idle) {
        return;
    }
    if (m_countdownOverlay != nullptr && m_countdownOverlay->isRunning()) {
        return;  // 倒计时进行中：忽略重复触发，避免叠两次开录
    }
    core::RecordingConfig config;
    std::wstring outputPath;
    QString error;
    if (!buildRecordingConfig(config, outputPath, error)) {
        showWarning(error);
        // 区域选择后主控台可能仍处于隐藏态：异常路径必须呼出，避免停留在不可见状态
        if (!isVisible()) {
            restoreMainWindowAfterRecording();
        }
        return;
    }
    // 3/5 秒倒计时：到点才真正拉起录制线程（倒计时窗排除捕获，不会录入成片）
    if (m_countdownSec > 0) {
        if (m_countdownOverlay == nullptr) {
            m_countdownOverlay = new CountdownOverlayWidget(nullptr);
            connect(m_countdownOverlay, &CountdownOverlayWidget::countdownFinished, this, [this]() {
                auto pending = m_pendingRecording;
                const std::wstring pendingPath = m_pendingOutputPath;
                m_pendingRecording.reset();
                m_pendingOutputPath.clear();
                if (pending) {
                    beginRecording(*pending, pendingPath);
                }
            });
            connect(m_countdownOverlay, &CountdownOverlayWidget::countdownCancelled, this, [this]() {
                m_pendingRecording.reset();
                m_pendingOutputPath.clear();
                showInfo(QStringLiteral("已取消录制倒计时"));
            });
        }
        m_pendingRecording = std::make_shared<core::RecordingConfig>(config);
        m_pendingOutputPath = outputPath;
        m_countdownOverlay->startCountdown(m_countdownSec);
        return;
    }
    beginRecording(config, outputPath);
}

void MainWindow::beginRecording(const core::RecordingConfig& config, const std::wstring& outputPath) {
    if (m_operationThread.joinable()) {
        m_operationThread.join();
    }

    m_lastDurationSec = 0.0;
    m_lastOutputPath = outputPath;
    updateDurationLabel();
    setSessionState(SessionState::Starting);
    // 与待机取景互斥：先彻底释放 DXGI Duplication，避免与录制源双重占用
    stopIdlePreview();

    auto engine = std::make_shared<core::RecorderEngine>();
    m_engine = engine;
    // 预览回调在录制线程启动前一次性注入；是否真正递交由原子开关控制，关闭时零锁零拷贝
    engine->setPreviewCallback(
        [canvas = m_previewCanvas](const std::uint8_t* bgra, int width, int height, int stride) {
            if (canvas != nullptr) {
                canvas->submitFrameBgra(bgra, width, height, stride);
            }
        });
    m_operationThread = std::thread([this, engine, config]() {
        const bool ok = engine->start(config);
        const std::string message = engine->lastError();
        QMetaObject::invokeMethod(
            this, [this, ok, message]() { onStartFinished(ok, QString::fromStdString(message)); },
            Qt::QueuedConnection);
    });
}

void MainWindow::stopRecording() {
    // 倒计时尚未结束时按停止：撤销待启动配置，不产生任何录制文件
    if (m_countdownOverlay != nullptr && m_countdownOverlay->isRunning()) {
        m_countdownOverlay->cancel();
        return;
    }
    if (!m_engine) {
        setSessionState(SessionState::Idle);
        return;
    }
    if (m_operationThread.joinable()) {
        m_operationThread.join();
    }
    auto engine = m_engine;
    setSessionState(SessionState::Stopping);
    applyPreviewState();  // Stopping 状态下预览立即停推并释放 GPU 资源
    m_operationThread = std::thread([this, engine]() {
        const bool ok = engine->stop();
        const std::string message = engine->lastError();
        QMetaObject::invokeMethod(
            this, [this, ok, message]() { onStopFinished(ok, QString::fromStdString(message)); },
            Qt::QueuedConnection);
    });
}

void MainWindow::onStartFinished(bool ok, const QString& error) {
    if (ok) {
        setSessionState(SessionState::Recording);
        applyAudioParametersToEngine();
        applyPreviewState();
        applyAutoMinimizeOnRecordStart();
        // 轻量提示实际编码器；硬编回退只改文案，不弹窗打断
        QString encoderName = QString::fromStdString(m_engine != nullptr ? m_engine->activeVideoEncoderName()
                                                                        : std::string());
        if (encoderName.isEmpty()) {
            encoderName = QStringLiteral("编码器");
        }
        if (m_engine != nullptr && m_engine->didFallbackToSoftwareEncoder()) {
            encoderName += QStringLiteral("（硬编不可用已回退）");
        }
        showInfo(QStringLiteral("录制中 · %1\n%2")
                     .arg(encoderName, QDir::toNativeSeparators(fromWide(m_lastOutputPath))));
        // 窗口模式首帧持续失败（WGC 被安全软件拦截 / 目标窗口受保护 / PrintWindow 不支持）时给出明确处置建议
        if (m_configState.captureMode == CaptureMode::Window) {
            QTimer::singleShot(2500, this, [this]() {
                if (!m_engine || m_configState.captureMode != CaptureMode::Window) {
                    return;
                }
                // DXGI 窗口跟随兜底已生效：按失败原因区分“目标窗口权限更高”与“环境限制防遮挡捕获”
                if (m_engine->videoSourceKind() == core::VideoSourceKind::DxgiWindowFollow) {
                    const bool elevated =
                        core::WindowCaptureDiagnostics::lastFailure() ==
                            core::WindowCaptureFailure::TargetElevated ||
                        isWindowProcessElevated(m_selectedWindowHwnd);
                    showInfo(elevated
                                 ? QStringLiteral("目标窗口为管理员权限，已自动启用桌面跟随模式"
                                                  "（如需防遮挡请以管理员身份运行）")
                                 : QStringLiteral("当前环境限制了防遮挡捕获，已自动启用桌面跟随模式"
                                                  "（如需防遮挡请以管理员身份运行）"));
                    return;
                }
                if (m_engine->stats().framesWritten > 0) {
                    return;
                }
                common::DiagnosticLogger::instance().log(
                    common::DiagnosticLogger::Level::Warning,
                    "窗口录制首帧持续失败：目标窗口可能受保护或 WGC 被安全软件拦截；"
                    "请以管理员身份运行、在安全软件中放行，或改用区域录制");
                showWarning(QStringLiteral("未能捕获目标窗口画面，请尝试以管理员身份运行、在安全软件中放行，"
                                           "或改用区域录制"));
            });
        }
        return;
    }
    m_engine.reset();
    setSessionState(SessionState::Idle);
    restoreMainWindowAfterRecording();
    showWarning(error.isEmpty() ? QStringLiteral("录制启动失败") : error);
}

void MainWindow::onStopFinished(bool ok, const QString& error) {
    if (m_engine) {
        m_lastDurationSec = m_engine->stats().durationSec;
    }
    m_engine.reset();
    setSessionState(SessionState::Idle);
    applyPreviewState();  // 停止后立即释放 D3D11 纹理/交换链并收起活动画布
    // 录制会话彻底结束后归还编码器/采集线程留下的闲置物理页（仅此一次，不轮询）
    trimIdleWorkingSetOnce();
    restoreMainWindowAfterRecording();
    updateDurationLabel();
    if (ok) {
        setLastArtifact(fromWide(m_lastOutputPath), QStringLiteral("录制已保存"));
    } else {
        showWarning(error.isEmpty() ? QStringLiteral("录制停止时封装失败") : error);
    }
}

// 顶部绿条 + 「定位文件」：产物路径绑定后按钮才出现，横幅计时延长至 8000ms 方便点击，定时到期联动收起
void MainWindow::setLastArtifact(const QString& path, const QString& infoMessage) {
    m_lastArtifactPath = path;
    const bool usable = !path.isEmpty() && QFileInfo::exists(path);
    showInfo(usable ? QStringLiteral("%1：%2").arg(infoMessage, QDir::toNativeSeparators(path)) : infoMessage);
    if (m_locateFileBtn != nullptr) {
        m_locateFileBtn->setVisible(usable);
    }
    if (usable && m_warningTimer != nullptr) {
        m_warningTimer->setInterval(8000);
        m_warningTimer->start();
    }
}

void MainWindow::locateLastArtifact() {
    if (m_lastArtifactPath.isEmpty() || !QFileInfo::exists(m_lastArtifactPath)) {
        if (m_locateFileBtn != nullptr) {
            m_locateFileBtn->hide();
        }
        showWarning(QStringLiteral("文件已不存在，无法定位"));
        return;
    }
    QString hint;
    if (!revealFileInExplorer(m_lastArtifactPath, &hint)) {
        if (!hint.isEmpty()) {
            showInfo(hint);
        } else {
            showWarning(QStringLiteral("打开资源管理器失败：%1").arg(QDir::toNativeSeparators(m_lastArtifactPath)));
        }
    }
}

// 任意时刻一键截图：主屏整屏抓取并按设置页格式（PNG/JPG/BMP）落盘，落盘前过 SecureFileGuard 目录校验
void MainWindow::captureQuickScreenshot() {
    QScreen* screen = QGuiApplication::primaryScreen();
    if (screen == nullptr) {
        showWarning(QStringLiteral("未找到可用屏幕，截图失败"));
        return;
    }
    const QPixmap pixmap = screen->grabWindow(0);
    if (pixmap.isNull()) {
        showWarning(QStringLiteral("屏幕抓取失败（可能被安全软件拦截）"));
        return;
    }
    const QString directory = defaultOutputDirectory();
    if (directory.isEmpty()) {
        showWarning(QStringLiteral("无法定位截图输出目录"));
        return;
    }
    const QString upperFmt = m_screenshotFormat.trimmed().toUpper();
    const bool isJpg = (upperFmt == QStringLiteral("JPG"));
    const bool isBmp = (upperFmt == QStringLiteral("BMP"));
    const QString ext = isJpg ? QStringLiteral("jpg") : (isBmp ? QStringLiteral("bmp") : QStringLiteral("png"));
    const char* qtFormat = isJpg ? "JPG" : (isBmp ? "BMP" : "PNG");

    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    QString filePath = QStringLiteral("%1/WPSRecorder_Shot_%2.%3").arg(directory, stamp, ext);
    int suffix = 1;
    while (QFileInfo::exists(filePath)) {
        filePath = QStringLiteral("%1/WPSRecorder_Shot_%2_%3.%4").arg(directory, stamp).arg(suffix++).arg(ext);
    }
    const std::wstring widePath = toWide(QDir::toNativeSeparators(filePath));
    if (!common::SecureFileGuard::validateOutputParentDirectory(widePath)) {
        showWarning(QStringLiteral("截图目录未通过安全校验，请更换保存位置"));
        return;
    }
    const int quality = isJpg ? 92 : -1;
    if (!pixmap.save(filePath, qtFormat, quality)) {
        showWarning(QStringLiteral("截图保存失败：%1").arg(QDir::toNativeSeparators(filePath)));
        return;
    }
    setLastArtifact(filePath, QStringLiteral("截图已保存"));
}

// 开始录制成功后按设置隐藏主控台到系统托盘；四条入口（按钮/悬浮球/托盘菜单/热键）共用
void MainWindow::applyAutoMinimizeOnRecordStart() {
    if (!shouldHideMainOnRecordStart(m_minimizeMainOnRecord)) {
        m_autoMinimizedForRecording = false;
        return;
    }
    m_autoMinimizedForRecording = true;
    if (m_floatingBall != nullptr) {
        m_floatingBall->setMainWindowHidden(true);
    }
    if (isMinimized()) {
        setWindowState(windowState() & ~Qt::WindowMinimized);
    }
    hide();
}

// 结束录制或启动失败回退空闲后呼出主控台；保证悬浮球/托盘/热键停止后都能看到主控台
void MainWindow::restoreMainWindowAfterRecording() {
    const bool shouldRestore = shouldRestoreMainOnRecordStop(m_autoMinimizedForRecording, isVisible());
    m_autoMinimizedForRecording = false;
    if (m_floatingBall != nullptr) {
        m_floatingBall->setMainWindowHidden(false);
    }
    if (!shouldRestore) {
        return;
    }
    if (isMinimized()) {
        showNormal();
    } else {
        show();
    }
    raise();
    activateWindow();
}

void MainWindow::toggleScreenAnnotation() {
    if (m_annotationOverlay != nullptr) {
        m_annotationOverlay->closeAnnotation();
        return;
    }
    m_annotationOverlay = new ScreenAnnotationOverlay(nullptr);
    connect(m_annotationOverlay, &ScreenAnnotationOverlay::closed, this, [this]() {
        if (m_annotationOverlay != nullptr) {
            m_annotationOverlay->deleteLater();
            m_annotationOverlay = nullptr;
        }
        if (m_floatingBall != nullptr) {
            m_floatingBall->setAnnotationActive(false);
        }
    });
    // 画幕每次抬升都把悬浮球重新顶回 TOPMOST：悬浮球是画板之上唯一可点控件
    connect(m_annotationOverlay, &ScreenAnnotationOverlay::overlayRaised, this, [this]() {
        if (m_floatingBall != nullptr && m_floatingBall->isVisible()) {
            const HWND ballHwnd = reinterpret_cast<HWND>(m_floatingBall->winId());
            if (ballHwnd != nullptr) {
                ::SetWindowPos(ballHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
    });
    // 严禁此处 raise()/activateWindow()：会打破 Owned 层级导致工具条被画幕盖住
    m_annotationOverlay->show();
    m_annotationOverlay->setFocus();
    if (m_floatingBall != nullptr) {
        m_floatingBall->setAnnotationActive(true);
    }
}

void MainWindow::openWatermarkPanel() {
    if (m_watermarkPanel == nullptr) {
        m_watermarkPanel = new WatermarkPanel(this);
        connect(m_watermarkPanel, &WatermarkPanel::textWatermarkRequested, this, &MainWindow::addTextWatermark);
        connect(m_watermarkPanel, &WatermarkPanel::imageWatermarkRequested, this, &MainWindow::addImageWatermark);
        connect(m_watermarkPanel, &WatermarkPanel::imageTransparencyEdited, this, [this](int percent) {
            const int index =
                m_previewCanvas != nullptr ? m_previewCanvas->selectedWatermarkIndex() : -1;
            if (index < 0 || index >= static_cast<int>(m_watermarks.size())) {
                return;
            }
            WatermarkEntry& entry = m_watermarks[static_cast<std::size_t>(index)];
            if (entry.isText) {
                return;  // 面板透明度滑块仅服务图片水印，文字透明度由画布滚轮调整
            }
            entry.imagePreset.opacity = core::transparencyPercentToOpacity(percent);
            if (m_idlePreview) {
                m_idlePreview->updateLayers(buildLayers(false));
            }
            pushLayersToActiveEngine();
            refreshEditableWatermarks();
        });
    }
    m_watermarkPanel->show();
    m_watermarkPanel->raise();
    m_watermarkPanel->activateWindow();
}

void MainWindow::openSettings() {
    SettingsDialog dialog(m_hotkeys, m_closeBehavior, m_minimizeMainOnRecord, m_showFloatingBall,
                          m_outputDirectory, m_captureFps, m_audioSampleRate,
                          static_cast<int>(m_encoderPreference), m_videoBitrateKbps, m_countdownSec, m_recordCursor,
                          m_clickHighlightEnabled, m_clickHighlightColor, m_clickHighlightRadius, m_screenshotFormat,
                          this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_hotkeys = dialog.bindings();
    m_closeBehavior = dialog.closeBehavior();
    m_minimizeMainOnRecord = dialog.minimizeMainOnRecord();
    setFloatingBallVisibleByUser(dialog.showFloatingBall());
    m_outputDirectory = dialog.outputDirectory();
    const CaptureProfile profile = normalizeCaptureProfile(
        dialog.captureFps(), dialog.audioSampleRate(), dialog.encoderPreference());
    m_captureFps = profile.fps;
    m_audioSampleRate = profile.audioSampleRate;
    m_encoderPreference = profile.encoderPreference;
    m_videoBitrateKbps = normalizeVideoBitrateKbps(dialog.videoBitrateKbps());
    m_countdownSec = normalizeCountdownSeconds(dialog.countdownSec());
    m_recordCursor = dialog.recordCursorEnabled();
    m_clickHighlightEnabled = dialog.clickHighlightEnabled();
    m_clickHighlightColor = normalizeClickHighlightColor(dialog.clickHighlightColor());
    m_clickHighlightRadius = normalizeClickHighlightRadius(dialog.clickHighlightRadius());
    m_screenshotFormat = dialog.screenshotFormat();
    refreshToolkitAndBallLabels();
    saveSettings();
    applyHotkeys();
    // 鼠标指针/点击高亮开关即时生效：待机预览与录制中图层都要同步刷新
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    showInfo(QStringLiteral("设置已保存"));
}

// 摄像头画中画配置：动态枚举物理设备（失败一律回退模拟源），应用后自动校准正圆/矩形比例并持久化
void MainWindow::openCameraPipDialog() {
    const std::vector<std::string> devices = core::CameraPipLayer::enumeratePhysicalCameras();
    const core::CameraMaskShape prevShape = m_cameraPipConfig.maskShape;
    const bool prevEnabled = m_cameraPipConfig.enabled;
    CameraPipDialog dialog(m_cameraPipConfig, devices, this);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_cameraPipConfig = dialog.config(m_cameraPipConfig);
    if (m_cameraPipConfig.enabled) {
        m_cameraPipConfigured = true;
        if (!prevEnabled || m_cameraPipConfig.maskShape != prevShape ||
            m_cameraPipConfig.maskShape == core::CameraMaskShape::Circle) {
            calibrateCameraPipAspect(m_cameraPipConfig.maskShape);
        }
    }
    if (m_cameraPipLayer) {
        m_cameraPipLayer->setConfig(m_cameraPipConfig);
    }
    saveSettings();
    rebuildLayerBar();
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    refreshEditableWatermarks();
    if (m_cameraPipConfig.enabled) {
        const QString sourceName = QString::fromStdString(m_cameraPipConfig.deviceName);
        showInfo(QStringLiteral("摄像头画中画已启用（%1）。可在预览画布拖拽/4 角等比缩放/滚轮调透明度。")
                     .arg(sourceName));
    } else {
        showInfo(QStringLiteral("已关闭摄像头画中画"));
    }
}

void MainWindow::openPlayerEditorDialog() {
    if (m_sessionState != SessionState::Idle) {
        showWarning(QStringLiteral("请先停止当前录制，再打开视频列表与剪辑工作台"));
        return;
    }
    if (m_playerEditorDialog != nullptr) {
        if (m_playerEditorDialog->isMinimized()) {
            m_playerEditorDialog->setWindowState(
                (m_playerEditorDialog->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
        }
        m_playerEditorDialog->show();
        m_playerEditorDialog->raise();
        m_playerEditorDialog->activateWindow();
        return;
    }
    const QString outDir = defaultOutputDirectory();
    QString initialFile;
    if (!m_lastOutputPath.empty()) {
        const QString lastRec = fromWide(m_lastOutputPath);
        if (QFileInfo::exists(lastRec)) {
            initialFile = lastRec;
        }
    }
    auto* dialog = new PlayerEditorDialog(outDir, initialFile, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose, true);
    connect(dialog, &QObject::destroyed, this, []() { trimIdleWorkingSetOnce(); });
    m_playerEditorDialog = dialog;
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void MainWindow::addTextWatermark(const core::TextWatermarkPreset& preset) {
    if (m_watermarks.size() >= static_cast<std::size_t>(kMaxWatermarkLayers)) {
        showWarning(QStringLiteral("图层数量已达上限（%1）").arg(kMaxWatermarkLayers));
        return;
    }
    WatermarkEntry entry;
    entry.isText = true;
    entry.textPreset = preset;
    if (entry.textPreset.id.empty()) {
        entry.textPreset.id =
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    }
    m_watermarks.push_back(entry);
    rebuildLayerBar();
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    refreshEditableWatermarks();
    showInfo(QStringLiteral("已添加文字水印图层"));
}

void MainWindow::addImageWatermark(const core::ImageWatermarkPreset& preset) {
    if (m_watermarks.size() >= static_cast<std::size_t>(kMaxWatermarkLayers)) {
        showWarning(QStringLiteral("图层数量已达上限（%1）").arg(kMaxWatermarkLayers));
        return;
    }
    WatermarkEntry entry;
    entry.isText = false;
    entry.imagePreset = preset;
    if (entry.imagePreset.id.empty()) {
        entry.imagePreset.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    }
    QString layerError;
    auto layer = createImageWatermarkLayer(entry.imagePreset, 10, &layerError);
    if (!layer) {
        showWarning(layerError.isEmpty() ? QStringLiteral("图片水印加载失败") : layerError);
        return;
    }
    m_watermarks.push_back(entry);
    rebuildLayerBar();
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    refreshEditableWatermarks();
    showInfo(QStringLiteral("已添加图片水印图层"));
}

void MainWindow::removeWatermark(std::size_t index) {
    if (index >= m_watermarks.size()) {
        return;
    }
    m_watermarks.erase(m_watermarks.begin() + static_cast<std::ptrdiff_t>(index));
    rebuildLayerBar();
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    refreshEditableWatermarks();
}

void MainWindow::toggleWatermarkVisibility(std::size_t index) {
    if (index >= m_watermarks.size()) {
        return;
    }
    m_watermarks[index].visible = !m_watermarks[index].visible;
    rebuildLayerBar();
    if (m_idlePreview) {
        m_idlePreview->updateLayers(buildLayers(false));
    }
    pushLayersToActiveEngine();
    refreshEditableWatermarks();
}

void MainWindow::rebuildLayerBar() {
    if (m_layerPillLayout == nullptr) {
        return;
    }
    while (QLayoutItem* item = m_layerPillLayout->takeAt(0)) {
        if (item->widget() != nullptr) {
            item->widget()->deleteLater();
        }
        delete item;
    }

    const bool showCameraPill = m_cameraPipConfigured || m_cameraPipConfig.enabled;
    if (m_watermarks.empty() && !showCameraPill) {
        auto* empty = new QLabel(QStringLiteral("尚未添加水印图层（辅助工具 → 水印与历史资产库）"), m_layerPills);
        empty->setObjectName(QStringLiteral("layerEmpty"));
        m_layerPillLayout->addWidget(empty);
        m_layerPillLayout->addStretch(1);
        return;
    }

    for (std::size_t index = 0; index < m_watermarks.size(); ++index) {
        const WatermarkEntry& entry = m_watermarks[index];
        auto* pill = new QFrame(m_layerPills);
        pill->setObjectName(QStringLiteral("layerPill"));
        auto* layout = new QHBoxLayout(pill);
        layout->setContentsMargins(10, 2, 4, 2);
        layout->setSpacing(4);

        QString name;
        if (entry.isText) {
            name = QStringLiteral("文字：%1").arg(QString::fromStdString(entry.textPreset.text));
        } else {
            const QFileInfo info(fromWide(entry.imagePreset.imagePath));
            name = QStringLiteral("图片：%1").arg(info.fileName().isEmpty() ? QStringLiteral("未命名")
                                                                           : info.fileName());
        }
        auto* label = new QLabel(name, pill);
        layout->addWidget(label);

        auto* eyeButton = new QToolButton(pill);
        eyeButton->setObjectName(QStringLiteral("pillButton"));
        eyeButton->setIcon(QIcon(entry.visible ? QStringLiteral(":/icons/eye.svg")
                                               : QStringLiteral(":/icons/eye-off.svg")));
        eyeButton->setIconSize(QSize(15, 15));
        eyeButton->setToolTip(entry.visible ? QStringLiteral("隐藏图层") : QStringLiteral("显示图层"));
        eyeButton->setAutoRaise(true);

        auto* deleteButton = new QToolButton(pill);
        deleteButton->setObjectName(QStringLiteral("pillButton"));
        deleteButton->setIcon(QIcon(QStringLiteral(":/icons/trash.svg")));
        deleteButton->setIconSize(QSize(15, 15));
        deleteButton->setToolTip(QStringLiteral("删除图层"));
        deleteButton->setAutoRaise(true);

        layout->addWidget(eyeButton);
        layout->addWidget(deleteButton);

        connect(eyeButton, &QToolButton::clicked, this, [this, index]() { toggleWatermarkVisibility(index); });
        connect(deleteButton, &QToolButton::clicked, this, [this, index]() { removeWatermark(index); });

        m_layerPillLayout->addWidget(pill);
    }

    if (showCameraPill) {
        auto* pill = new QFrame(m_layerPills);
        pill->setObjectName(QStringLiteral("layerPill"));
        auto* layout = new QHBoxLayout(pill);
        layout->setContentsMargins(10, 2, 4, 2);
        layout->setSpacing(4);

        auto* label = new QLabel(QStringLiteral("摄像头"), pill);
        label->setObjectName(QStringLiteral("cameraLayerPillLabel"));
        layout->addWidget(label);

        auto* eyeButton = new QToolButton(pill);
        eyeButton->setObjectName(QStringLiteral("pillButton"));
        eyeButton->setIcon(QIcon(m_cameraPipConfig.enabled ? QStringLiteral(":/icons/eye.svg")
                                                           : QStringLiteral(":/icons/eye-off.svg")));
        eyeButton->setIconSize(QSize(15, 15));
        eyeButton->setToolTip(m_cameraPipConfig.enabled ? QStringLiteral("隐藏摄像头画中画")
                                                        : QStringLiteral("显示摄像头画中画"));
        eyeButton->setAutoRaise(true);

        auto* deleteButton = new QToolButton(pill);
        deleteButton->setObjectName(QStringLiteral("pillButton"));
        deleteButton->setIcon(QIcon(QStringLiteral(":/icons/trash.svg")));
        deleteButton->setIconSize(QSize(15, 15));
        deleteButton->setToolTip(QStringLiteral("移除摄像头画中画"));
        deleteButton->setAutoRaise(true);

        layout->addWidget(eyeButton);
        layout->addWidget(deleteButton);

        connect(eyeButton, &QToolButton::clicked, this, [this]() {
            m_cameraPipConfig.enabled = !m_cameraPipConfig.enabled;
            saveSettings();
            rebuildLayerBar();
            if (m_idlePreview) {
                m_idlePreview->updateLayers(buildLayers(false));
            }
            pushLayersToActiveEngine();
            refreshEditableWatermarks();
        });
        connect(deleteButton, &QToolButton::clicked, this, [this]() {
            m_cameraPipConfig.enabled = false;
            m_cameraPipConfigured = false;
            saveSettings();
            rebuildLayerBar();
            if (m_idlePreview) {
                m_idlePreview->updateLayers(buildLayers(false));
            }
            pushLayersToActiveEngine();
            refreshEditableWatermarks();
            showInfo(QStringLiteral("已移除摄像头画中画"));
        });
        m_layerPillLayout->addWidget(pill);
    }

    m_layerPillLayout->addStretch(1);
}

void MainWindow::loadSettings() {
    m_hotkeys = HotkeyConflictArbiter::defaultBindings();
    const QString path = settingsFilePath();
    if (path.isEmpty()) {
        return;
    }
    QSettings settings(path, QSettings::IniFormat);
    settings.setIniCodec("UTF-8");  // 与 saveSettings() 严格同源，避免中文输出目录读写乱码
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        const unsigned int fallback =
            HotkeyConflictArbiter::encodeBinding(m_hotkeys[static_cast<std::size_t>(index)]);
        const unsigned int encoded =
            settings.value(QString::fromLatin1(kHotkeyKeys[index]), fallback).toUInt();
        m_hotkeys[static_cast<std::size_t>(index)] = HotkeyConflictArbiter::decodeBinding(encoded);
    }
    m_closeBehavior = settings.value(QStringLiteral("behavior/close"), 0).toInt() == 1
                          ? CloseBehavior::MinimizeToFloatingBall
                          : CloseBehavior::Quit;
    m_minimizeMainOnRecord = settings.value(QStringLiteral("General/MinimizeMainOnRecord"), true).toBool();
    m_outputDirectory = settings.value(QStringLiteral("output/directory"), QString()).toString();
    const CaptureProfile profile = normalizeCaptureProfile(
        settings.value(QStringLiteral("recording/fps"), 30).toInt(),
        settings.value(QStringLiteral("recording/audioSampleRate"), 48000).toInt(),
        settings.value(QStringLiteral("recording/encoder"), static_cast<int>(core::VideoEncoderPreference::Auto))
            .toInt());
    m_captureFps = profile.fps;
    m_audioSampleRate = profile.audioSampleRate;
    m_encoderPreference = profile.encoderPreference;
    m_systemVolumeValue = settings.value(QStringLiteral("volume/system"), 500).toInt();
    m_micVolumeValue = settings.value(QStringLiteral("volume/mic"), 500).toInt();
    m_systemMuted = settings.value(QStringLiteral("volume/systemMuted"), false).toBool();
    m_micMuted = settings.value(QStringLiteral("volume/micMuted"), false).toBool();
    m_showFloatingBall = settings.value(QStringLiteral("ui/showFloatingBall"), true).toBool();
    m_videoBitrateKbps = normalizeVideoBitrateKbps(settings.value(QStringLiteral("video/bitrateKbps"), 0).toInt());
    m_countdownSec = normalizeCountdownSeconds(settings.value(QStringLiteral("record/countdownSec"), 0).toInt());
    m_recordCursor = settings.value(QStringLiteral("capture/recordCursor"), true).toBool();
    const QString savedShotFmt =
        settings.value(QStringLiteral("capture/screenshotFormat"), QStringLiteral("PNG")).toString().trimmed().toUpper();
    m_screenshotFormat = (savedShotFmt == QStringLiteral("JPG") || savedShotFmt == QStringLiteral("BMP"))
                             ? savedShotFmt
                             : QStringLiteral("PNG");
    m_clickHighlightEnabled = settings.value(QStringLiteral("cursor/clickHighlight"), false).toBool();
    m_clickHighlightColor =
        normalizeClickHighlightColor(settings.value(QStringLiteral("cursor/clickColor"), 0).toInt());
    m_clickHighlightRadius =
        normalizeClickHighlightRadius(settings.value(QStringLiteral("cursor/clickRadius"), 38).toInt());
    // 摄像头画中画配置持久化：仅读取 INI，严禁启动期调用 enumeratePhysicalCameras()（守住零加载 avicap32 红线）
    m_cameraPipConfig.enabled = settings.value(QStringLiteral("camera/enabled"), false).toBool();
    m_cameraPipConfigured = settings.value(QStringLiteral("camera/configured"), m_cameraPipConfig.enabled).toBool();
    m_cameraPipConfig.mode =
        settings.value(QStringLiteral("camera/mode"), 0).toInt() == 1 ? core::CameraSourceMode::PhysicalDevice
                                                                      : core::CameraSourceMode::SimulatedDemo;
    m_cameraPipConfig.deviceIndex = std::max(0, settings.value(QStringLiteral("camera/deviceIndex"), 0).toInt());
    const QString savedCamName = settings.value(QStringLiteral("camera/deviceName")).toString();
    if (!savedCamName.isEmpty()) {
        m_cameraPipConfig.deviceName = savedCamName.toStdString();
    }
    m_cameraPipConfig.maskShape =
        settings.value(QStringLiteral("camera/maskShape"), 0).toInt() == 1 ? core::CameraMaskShape::Circle
                                                                           : core::CameraMaskShape::RoundedRect;
    m_cameraPipConfig.mirrorHorizontal = settings.value(QStringLiteral("camera/mirror"), false).toBool();
    const int savedBorderIdx = settings.value(QStringLiteral("camera/borderColor"), 0).toInt();
    m_cameraPipConfig.borderColor = cameraBorderColorForIndex(savedBorderIdx);
    m_cameraPipConfig.borderWidthPx =
        settings.value(QStringLiteral("camera/borderWidth"), cameraBorderWidthForIndex(savedBorderIdx)).toInt();
    if (savedBorderIdx == 6) {
        m_cameraPipConfig.borderWidthPx = 0;
    }
    m_cameraPipConfig.opacity =
        std::clamp(static_cast<float>(settings.value(QStringLiteral("camera/opacity"), 1.0).toDouble()), 0.1f, 1.0f);
    const float camX = static_cast<float>(settings.value(QStringLiteral("camera/boundsX"), 0.74).toDouble());
    const float camY = static_cast<float>(settings.value(QStringLiteral("camera/boundsY"), 0.68).toDouble());
    const float camW = static_cast<float>(settings.value(QStringLiteral("camera/boundsW"), 0.22).toDouble());
    const float camH = static_cast<float>(settings.value(QStringLiteral("camera/boundsH"), 0.26).toDouble());
    m_cameraPipConfig.normalizedBounds =
        core::RectF{std::clamp(camX, 0.0f, 0.96f), std::clamp(camY, 0.0f, 0.96f),
                    std::clamp(camW, 0.04f, 1.0f), std::clamp(camH, 0.04f, 1.0f)};
    // 主控台下拉框：区域/窗口选区需要用户当场框选，启动期一律安全回退全屏，避免开机弹遮罩
    const int savedMode =
        settings.value(QStringLiteral("capture/mode"), static_cast<int>(CaptureMode::FullScreen)).toInt();
    m_savedCaptureMode = (savedMode == static_cast<int>(CaptureMode::Region) ||
                          savedMode == static_cast<int>(CaptureMode::Window))
                             ? static_cast<int>(CaptureMode::FullScreen)
                             : savedMode;
    m_savedResolution = settings.value(QStringLiteral("capture/resolution"), QSize(0, 0)).toSize();
    m_savedAudioMode =
        settings.value(QStringLiteral("capture/audioMode"), static_cast<int>(AudioMode::Mixed)).toInt();
    m_savedContainer =
        settings.value(QStringLiteral("capture/format"), static_cast<int>(core::ContainerFormat::Mp4)).toInt();
}

// 控件构造完成后回填已加载的设置（滑块/静音按钮/音量标签）
void MainWindow::applyLoadedState() {
    if (m_systemVolumeSlider != nullptr) {
        const QSignalBlocker blocker(m_systemVolumeSlider);
        m_systemVolumeSlider->setValue(std::clamp(m_systemVolumeValue, 0, 1000));
    }
    if (m_micVolumeSlider != nullptr) {
        const QSignalBlocker blocker(m_micVolumeSlider);
        m_micVolumeSlider->setValue(std::clamp(m_micVolumeValue, 0, 1000));
    }
    if (m_systemMuteButton != nullptr) {
        m_systemMuteButton->setChecked(m_systemMuted);
        m_systemMuteButton->setIcon(
            QIcon(m_systemMuted ? QStringLiteral(":/icons/volume-muted.svg") : QStringLiteral(":/icons/volume.svg")));
    }
    if (m_micMuteButton != nullptr) {
        m_micMuteButton->setChecked(m_micMuted);
        m_micMuteButton->setIcon(
            QIcon(m_micMuted ? QStringLiteral(":/icons/mic-muted.svg") : QStringLiteral(":/icons/mic.svg")));
    }
    // 主控台四参数下拉框回填：全程阻塞信号，绝不在启动期拉起区域/窗口选择器
    if (m_captureCombo != nullptr) {
        const QSignalBlocker blocker(m_captureCombo);
        const int index = m_captureCombo->findData(m_savedCaptureMode);
        m_captureCombo->setCurrentIndex(index >= 0 ? index : 0);
        m_configState.captureMode = static_cast<CaptureMode>(m_captureCombo->currentData().toInt());
    }
    if (m_resolutionCombo != nullptr) {
        const QSignalBlocker blocker(m_resolutionCombo);
        const int index = m_resolutionCombo->findData(m_savedResolution);
        m_resolutionCombo->setCurrentIndex(index >= 0 ? index : 0);
    }
    if (m_audioCombo != nullptr) {
        const QSignalBlocker blocker(m_audioCombo);
        int index = m_audioCombo->findData(m_savedAudioMode);
        if (index < 0) {
            index = m_audioCombo->findData(static_cast<int>(AudioMode::Mixed));
        }
        m_audioCombo->setCurrentIndex(index >= 0 ? index : 0);
        m_configState.audioMode = static_cast<AudioMode>(m_audioCombo->currentData().toInt());
        // 「不录屏 + 不录音频」非法组合：安全回退混合录音
        if (m_configState.captureMode == CaptureMode::None && m_configState.audioMode == AudioMode::None) {
            const QSignalBlocker audioBlocker(m_audioCombo);
            const int fallback = m_audioCombo->findData(static_cast<int>(AudioMode::Mixed));
            m_audioCombo->setCurrentIndex(fallback >= 0 ? fallback : 0);
            m_configState.audioMode = AudioMode::Mixed;
        }
    }
    if (m_containerCombo != nullptr) {
        const QSignalBlocker blocker(m_containerCombo);
        const int index = m_containerCombo->findData(m_savedContainer);
        m_containerCombo->setCurrentIndex(index >= 0 ? index : 0);
        m_configState.container = static_cast<core::ContainerFormat>(m_containerCombo->currentData().toInt());
    }
    refreshToolkitAndBallLabels();
}

void MainWindow::saveSettings() {
    const QString path = settingsFilePath();
    if (path.isEmpty()) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning,
                                                 "设置保存失败：用户数据目录不可用（LOCALAPPDATA 缺失）");
        return;
    }
    // 全新机器/绿色包重启：settings.ini 的父目录可能整体不存在，落盘前必须显式补齐
    const QString parentDir = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(parentDir)) {
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            QStringLiteral("设置保存失败：目录创建失败 %1").arg(parentDir).toUtf8().constData());
        return;
    }
    QSettings settings(path, QSettings::IniFormat);
    settings.setIniCodec("UTF-8");
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        settings.setValue(QString::fromLatin1(kHotkeyKeys[index]),
                          HotkeyConflictArbiter::encodeBinding(m_hotkeys[static_cast<std::size_t>(index)]));
    }
    settings.setValue(QStringLiteral("behavior/close"),
                      m_closeBehavior == CloseBehavior::MinimizeToFloatingBall ? 1 : 0);
    settings.setValue(QStringLiteral("General/MinimizeMainOnRecord"), m_minimizeMainOnRecord);
    settings.setValue(QStringLiteral("ui/showFloatingBall"), m_showFloatingBall);
    settings.setValue(QStringLiteral("output/directory"), m_outputDirectory);
    settings.setValue(QStringLiteral("recording/fps"), m_captureFps);
    settings.setValue(QStringLiteral("recording/audioSampleRate"), m_audioSampleRate);
    settings.setValue(QStringLiteral("recording/encoder"), static_cast<int>(m_encoderPreference));
    settings.setValue(QStringLiteral("video/bitrateKbps"), m_videoBitrateKbps);
    settings.setValue(QStringLiteral("record/countdownSec"), m_countdownSec);
    settings.setValue(QStringLiteral("capture/recordCursor"), m_recordCursor);
    settings.setValue(QStringLiteral("capture/screenshotFormat"), m_screenshotFormat);
    settings.setValue(QStringLiteral("cursor/clickHighlight"), m_clickHighlightEnabled);
    settings.setValue(QStringLiteral("cursor/clickColor"), m_clickHighlightColor);
    settings.setValue(QStringLiteral("cursor/clickRadius"), m_clickHighlightRadius);
    settings.setValue(QStringLiteral("camera/enabled"), m_cameraPipConfig.enabled);
    settings.setValue(QStringLiteral("camera/configured"), m_cameraPipConfigured);
    settings.setValue(QStringLiteral("camera/mode"), static_cast<int>(m_cameraPipConfig.mode));
    settings.setValue(QStringLiteral("camera/deviceIndex"), m_cameraPipConfig.deviceIndex);
    settings.setValue(QStringLiteral("camera/deviceName"), QString::fromStdString(m_cameraPipConfig.deviceName));
    settings.setValue(QStringLiteral("camera/maskShape"), static_cast<int>(m_cameraPipConfig.maskShape));
    settings.setValue(QStringLiteral("camera/mirror"), m_cameraPipConfig.mirrorHorizontal);
    settings.setValue(QStringLiteral("camera/borderColor"),
                      cameraBorderColorIndex(m_cameraPipConfig.borderColor, m_cameraPipConfig.borderWidthPx));
    settings.setValue(QStringLiteral("camera/borderWidth"), m_cameraPipConfig.borderWidthPx);
    settings.setValue(QStringLiteral("camera/opacity"), static_cast<double>(m_cameraPipConfig.opacity));
    settings.setValue(QStringLiteral("camera/boundsX"), static_cast<double>(m_cameraPipConfig.normalizedBounds.x));
    settings.setValue(QStringLiteral("camera/boundsY"), static_cast<double>(m_cameraPipConfig.normalizedBounds.y));
    settings.setValue(QStringLiteral("camera/boundsW"), static_cast<double>(m_cameraPipConfig.normalizedBounds.width));
    settings.setValue(QStringLiteral("camera/boundsH"), static_cast<double>(m_cameraPipConfig.normalizedBounds.height));
    // 主控台四参数下拉框全持久化（重启后原样回填，仅区域/窗口回退全屏）
    settings.setValue(QStringLiteral("capture/mode"), static_cast<int>(m_configState.captureMode));
    settings.setValue(QStringLiteral("capture/resolution"),
                      m_resolutionCombo != nullptr ? m_resolutionCombo->currentData().toSize() : QSize(0, 0));
    settings.setValue(QStringLiteral("capture/audioMode"), static_cast<int>(m_configState.audioMode));
    settings.setValue(QStringLiteral("capture/format"), static_cast<int>(m_configState.container));
    settings.setValue(QStringLiteral("volume/system"),
                      m_systemVolumeSlider != nullptr ? m_systemVolumeSlider->value() : m_systemVolumeValue);
    settings.setValue(QStringLiteral("volume/mic"),
                      m_micVolumeSlider != nullptr ? m_micVolumeSlider->value() : m_micVolumeValue);
    settings.setValue(QStringLiteral("volume/systemMuted"), m_systemMuted);
    settings.setValue(QStringLiteral("volume/micMuted"), m_micMuted);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        // 落盘失败必须留下明确路径与状态码，杜绝“重启不记设置”无处定位
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            QStringLiteral("设置保存失败：path=%1 status=%2")
                .arg(path)
                .arg(static_cast<int>(settings.status()))
                .toUtf8()
                .constData());
    }
}

void MainWindow::applyHotkeys() {
    releaseHotkeys();
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    QStringList failures;
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        const HotkeyBinding& binding = m_hotkeys[static_cast<std::size_t>(index)];
        if (binding.isEmpty() || !HotkeyConflictArbiter::isLegalBinding(binding)) {
            continue;
        }
        UINT modifiers = 0;
        if (binding.ctrl) {
            modifiers |= MOD_CONTROL;
        }
        if (binding.alt) {
            modifiers |= MOD_ALT;
        }
        if (binding.shift) {
            modifiers |= MOD_SHIFT;
        }
        if (binding.win) {
            modifiers |= MOD_WIN;
        }
        if (!RegisterHotKey(hwnd, kHotkeyIdBase + index, modifiers | MOD_NOREPEAT, binding.virtualKey)) {
            failures << QString::fromStdWString(binding.toDisplayString());
        }
    }
    if (!failures.isEmpty()) {
        showWarning(QStringLiteral("以下全局热键未能注册（可能被其他程序占用）：%1").arg(failures.join(QStringLiteral("、"))));
    }
}

void MainWindow::releaseHotkeys() {
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        UnregisterHotKey(hwnd, kHotkeyIdBase + index);
    }
}

void MainWindow::handleGlobalHotkey(int hotkeyId) {
    const int index = hotkeyId - kHotkeyIdBase;
    if (index < 0 || index >= kHotkeyActionCount) {
        return;
    }
    switch (static_cast<HotkeyAction>(index)) {
        case HotkeyAction::StartStop:
            if (m_sessionState == SessionState::Recording || m_sessionState == SessionState::Paused) {
                stopRecording();
            } else if (m_sessionState == SessionState::Idle) {
                startRecording();
            }
            break;
        case HotkeyAction::PauseResume:
            onPrimaryActionClicked();
            break;
        case HotkeyAction::ToggleAnnotation:
            toggleScreenAnnotation();
            break;
        case HotkeyAction::ShowHideMain:
            if (isVisible()) {
                if (m_floatingBall != nullptr) {
                    m_floatingBall->setMainWindowHidden(true);
                }
                hide();
            } else {
                restoreAndActivateMainWindow();
            }
            break;
        default:
            break;
    }
}

// 标题栏拖动：Qt 原生 startSystemMove（Win10/11 高分屏与贴边）优先，Win32 经典兜底（Win7 SP1）
bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    // 点击主控台内预览画布以外区域：立即取消水印蓝框选中（应用级过滤，子控件吞事件也生效）
    if (event->type() == QEvent::MouseButtonPress && m_previewCanvas != nullptr) {
        auto* widget = qobject_cast<QWidget*>(watched);
        if (widget != nullptr && widget->window() == this && widget != m_previewCanvas &&
            !m_previewCanvas->isAncestorOf(widget)) {
            m_previewCanvas->clearWatermarkSelection();
        }
    }
    if (watched == m_titleBar && event->type() == QEvent::MouseButtonPress) {
        auto* mouseEvent = static_cast<QMouseEvent*>(event);
        if (mouseEvent->button() == Qt::LeftButton) {
            QWidget* child = m_titleBar->childAt(mouseEvent->pos());
            if (child == nullptr || qobject_cast<QAbstractButton*>(child) == nullptr) {
                if (windowHandle() != nullptr && windowHandle()->startSystemMove()) {
                    event->accept();
                    return true;
                }
                ReleaseCapture();
                SendMessageW(reinterpret_cast<HWND>(winId()), WM_NCLBUTTONDOWN, HTCAPTION, 0);
                event->accept();
                return true;
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

bool MainWindow::nativeEvent(const QByteArray& eventType, void* message, long* result) {
    // Qt 5.15 的事件类型字面量区分大小写：windows_generic_MSG / windows_dispatcher_MSG
    if (eventType != QByteArrayLiteral("windows_generic_MSG") &&
        eventType != QByteArrayLiteral("windows_dispatcher_MSG")) {
        return QMainWindow::nativeEvent(eventType, message, result);
    }
    auto* msg = static_cast<MSG*>(message);
    if (msg->message == WM_HOTKEY) {
        handleGlobalHotkey(static_cast<int>(msg->wParam));
        *result = 0;
        return true;
    }
    if (msg->message == WM_NCACTIVATE) {
        // 非最小化时屏蔽 DefWindowProc 绘制经典白色非客户区边框（点击副屏/关设置弹窗不再闪白边）
        if (!::IsIconic(msg->hwnd)) {
            *result = 1;
            return true;
        }
    }
    if (msg->message == WM_NCPAINT) {
        *result = 0;
        return true;
    }
    if (msg->message == WM_NCCALCSIZE) {
        if (msg->wParam == TRUE && ::IsZoomed(msg->hwnd)) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(msg->lParam);
            HMONITOR monitor = ::MonitorFromWindow(msg->hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO info = {};
            info.cbSize = sizeof(info);
            if (monitor != nullptr && ::GetMonitorInfoW(monitor, &info)) {
                params->rgrc[0] = info.rcWork;
            }
        }
        *result = 0;
        return true;
    }
    if (msg->message == WM_NCHITTEST && !isMaximized()) {
        // 高分屏：QCursor::pos() 已是 PassThrough 转换后的逻辑坐标，避免物理坐标误判
        const QPoint local = mapFromGlobal(QCursor::pos());
        if (local.x() >= 0 && local.y() >= 0 && local.x() < width() && local.y() < height()) {
            const bool left = local.x() < kResizeBorder;
            const bool right = local.x() >= width() - kResizeBorder;
            const bool top = local.y() < kResizeBorder;
            const bool bottom = local.y() >= height() - kResizeBorder;
            if (top && left) {
                *result = HTTOPLEFT;
                return true;
            }
            if (top && right) {
                *result = HTTOPRIGHT;
                return true;
            }
            if (bottom && left) {
                *result = HTBOTTOMLEFT;
                return true;
            }
            if (bottom && right) {
                *result = HTBOTTOMRIGHT;
                return true;
            }
            if (left) {
                *result = HTLEFT;
                return true;
            }
            if (right) {
                *result = HTRIGHT;
                return true;
            }
            if (top) {
                *result = HTTOP;
                return true;
            }
            if (bottom) {
                *result = HTBOTTOM;
                return true;
            }
        }
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (!m_forceQuitForRestart && m_closeBehavior == CloseBehavior::MinimizeToFloatingBall &&
        m_sessionState == SessionState::Idle) {
        event->ignore();
        if (m_floatingBall != nullptr) {
            m_floatingBall->setMainWindowHidden(true);
            if (m_showFloatingBall) {
                m_floatingBall->show();  // 用户已关闭悬浮球时仅保留托盘图标兜底
            }
        }
        hide();
        return;
    }
    saveSettings();
    stopIdlePreview();
    if (m_floatingBall != nullptr) {
        m_floatingBall->hide();  // 独立常驻悬浮球：真正退出时同步收起
    }
    if (m_operationThread.joinable()) {
        m_operationThread.join();
    }
    if (m_engine) {
        m_engine->stop();
        m_engine.reset();
    }
    QMainWindow::closeEvent(event);
}

// 提权重启：新实例已成功拉起后，旧实例必须绕开托盘拦截并立即退出，避免多开与残留
void MainWindow::forceQuitForRestart() {
    m_forceQuitForRestart = true;
    saveSettings();
    if (m_operationThread.joinable()) {
        m_operationThread.join();
    }
    if (m_engine) {
        m_engine->stop();
        m_engine.reset();
    }
    if (m_floatingBall != nullptr) {
        m_floatingBall->hide();
    }
    close();
    QCoreApplication::exit(0);
}

}  // namespace wpsrecorder::gui
