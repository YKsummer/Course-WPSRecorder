#pragma once

#include <QMainWindow>
#include <QPointer>
#include <QSize>
#include <QString>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "CloseBehavior.h"
#include "FloatingBallPolicy.h"
#include "HotkeyConflictArbiter.h"
#include "IdlePreviewController.h"
#include "RecordingConfigValidator.h"
#include "VolumeCurve.h"
#include "layers/CameraPipLayer.h"
#include "storage/WatermarkHistoryManager.h"

class QComboBox;
class QEvent;
class QHBoxLayout;
class QHideEvent;
class QLabel;
class QPushButton;
class QShowEvent;
class QSlider;
class QTimer;
class QToolButton;
class QWidget;

namespace wpsrecorder::core {
class RecorderEngine;
class ICompositorLayer;
struct RecordingConfig;
}  // namespace wpsrecorder::core

namespace wpsrecorder::gui {

class WatermarkPanel;
class FloatingBallWidget;
class PreviewCanvasWidget;
class ScreenAnnotationOverlay;
class CountdownOverlayWidget;
class PlayerEditorDialog;

// 不透明三段式主控台：36px 标题栏 + 1px 实体暗槽 + 设置层 + 图层快捷条 + 64px 控制栏。
// 严禁启用 Qt 半透明背景属性；待机态不创建任何采集/预览线程。
class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    // 提权重启专用：绕开“关闭最小化到悬浮球”拦截，保存配置并干净退出旧进程
    void forceQuitForRestart();

protected:
    bool nativeEvent(const QByteArray& eventType, void* message, long* result) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    enum class SessionState {
        Idle = 0,
        Starting = 1,
        Recording = 2,
        Paused = 3,
        Stopping = 4,
    };

    struct WatermarkEntry {
        bool isText = true;
        bool visible = true;
        core::TextWatermarkPreset textPreset;
        core::ImageWatermarkPreset imagePreset;
        // 缓存合成图层：拖拽/透明度高频更新时原地改属性，避免重复磁盘解码与图层重建
        std::shared_ptr<core::ICompositorLayer> cachedLayer;
    };

    void buildUi();
    QWidget* createTitleBar();
    QWidget* createSettingsRow();
    QWidget* createLayerBar();
    QWidget* createControlBar();
    void applyTheme();

    void onCaptureModeChanged(int index);
    void startRegionSelection();
    void startWindowSelection();
    void revertCaptureModeToFullScreen();
    void updateFloatingBallState();
    void onAudioModeChanged(int index);
    void onContainerChanged(int index);
    void onToolkitActivated(int index);
    void onPrimaryActionClicked();
    void onStopClicked();
    void onPreviewToggled(bool enabled);
    void restoreAndActivateMainWindow();
    // 把当前场景水印同步到预览画布交互覆盖层（拖拽编辑用）
    void refreshEditableWatermarks();
    // 用户级悬浮球显隐（设置页勾选 / 右键「隐藏悬浮球」）：仅改状态与可见性，落盘由调用方负责
    void setFloatingBallVisibleByUser(bool visible);
    void applyPreviewState();
    void startIdlePreviewIfNeeded();
    void stopIdlePreview();
    void restartIdlePreview();
    void onVolumeChanged(bool microphone);
    void onVolumeSliderReleased(bool microphone);
    void onMuteToggled(bool microphone);
    void updateVolumeLabel(bool microphone);
    void applyAudioParametersToEngine();
    void updateDurationLabel();

    void setSessionState(SessionState state);
    void refreshControlState();
    void showWarning(const QString& message);
    void showInfo(const QString& message);

    bool buildRecordingConfig(core::RecordingConfig& config, std::wstring& outputPath, QString& error);
    void ensureDefaultOutputDirectory();
    QString fallbackOutputDirectory() const;
    QString defaultOutputDirectory() const;
    QString makeOutputFilePath(const QString& directory, core::ContainerFormat container) const;
    std::vector<std::shared_ptr<core::ICompositorLayer>> buildLayers(bool forRecording = true);
    // 录制中水印热更新：会话活跃时把最新图层推给录制引擎（短锁 + 原子脏标记）
    void pushLayersToActiveEngine();
    // 同步辅助工具下拉与悬浮球菜单的截屏格式文案（PNG/JPG/BMP）
    void refreshToolkitAndBallLabels();
    // 按当前画布像素纵横比校准摄像头画中画边界（Circle=正圆 1:1，RoundedRect=16:9）
    void calibrateCameraPipAspect(core::CameraMaskShape targetShape);

    void startRecording();
    void stopRecording();
    // 倒计时结束后真正拉起录制线程（startRecording 只负责构建配置与倒计时门控）
    void beginRecording(const core::RecordingConfig& config, const std::wstring& outputPath);
    // 任意时刻一键截图（PNG 落盘 + 定位文件）
    void captureQuickScreenshot();
    // 资源管理器定位最近产物（录制文件 / 截图）
    void locateLastArtifact();
    void setLastArtifact(const QString& path, const QString& infoMessage);
    void onStartFinished(bool ok, const QString& error);
    void onStopFinished(bool ok, const QString& error);
    void applyAutoMinimizeOnRecordStart();
    void restoreMainWindowAfterRecording();

    void openWatermarkPanel();
    void openSettings();
    // 摄像头画中画配置（模拟源/物理设备、遮罩形状、边框色、镜像）
    void openCameraPipDialog();
    // B5 视频列表与剪辑工作台：按需延迟构造，关闭即彻底释放解码线程与 waveOut 句柄
    void openPlayerEditorDialog();
    // 屏幕实时标注画板：首次开启才构造，关闭立即销毁（待机零残留）
    void toggleScreenAnnotation();
    void addTextWatermark(const core::TextWatermarkPreset& preset);
    void addImageWatermark(const core::ImageWatermarkPreset& preset);
    void removeWatermark(std::size_t index);
    void toggleWatermarkVisibility(std::size_t index);
    void rebuildLayerBar();

    void loadSettings();
    void saveSettings();
    void applyLoadedState();
    void applyHotkeys();
    void releaseHotkeys();
    void handleGlobalHotkey(int hotkeyId);

    QWidget* m_titleBar = nullptr;
    QLabel* m_warningBanner = nullptr;
    QPushButton* m_locateFileBtn = nullptr;
    QTimer* m_warningTimer = nullptr;
    QComboBox* m_captureCombo = nullptr;
    QComboBox* m_audioCombo = nullptr;
    QComboBox* m_resolutionCombo = nullptr;
    QComboBox* m_containerCombo = nullptr;
    QComboBox* m_toolkitCombo = nullptr;
    QPushButton* m_previewToggle = nullptr;
    QPushButton* m_videoListBtn = nullptr;
    QWidget* m_previewPanel = nullptr;
    QWidget* m_idleSpacer = nullptr;
    PreviewCanvasWidget* m_previewCanvas = nullptr;
    std::unique_ptr<IdlePreviewController> m_idlePreview;
    bool m_previewUserEnabled = false;  // 「实时预览：ON/OFF」用户开关（录制前预设 + 录制中热切换）
    QWidget* m_layerPills = nullptr;
    QHBoxLayout* m_layerPillLayout = nullptr;

    QToolButton* m_primaryButton = nullptr;
    QToolButton* m_stopButton = nullptr;
    QLabel* m_durationLabel = nullptr;
    QToolButton* m_systemMuteButton = nullptr;
    QToolButton* m_micMuteButton = nullptr;
    QSlider* m_systemVolumeSlider = nullptr;
    QSlider* m_micVolumeSlider = nullptr;
    QLabel* m_systemVolumeLabel = nullptr;
    QLabel* m_micVolumeLabel = nullptr;
    QTimer* m_durationTimer = nullptr;

    RecordingConfigState m_configState;
    std::vector<WatermarkEntry> m_watermarks;
    WatermarkPanel* m_watermarkPanel = nullptr;

    SessionState m_sessionState = SessionState::Idle;
    std::shared_ptr<core::RecorderEngine> m_engine;
    std::thread m_operationThread;
    double m_lastDurationSec = 0.0;
    std::wstring m_lastOutputPath;

    HotkeyBindings m_hotkeys;
    CloseBehavior m_closeBehavior = CloseBehavior::Quit;
    bool m_minimizeMainOnRecord = true;          // 设置项 General/MinimizeMainOnRecord
    bool m_autoMinimizedForRecording = false;    // 本次录制是否由程序自动隐藏主控台
    QString m_outputDirectory;  // 设置中指定的本地保存目录；空表示默认视频目录
    int m_captureFps = 30;      // 设置项 recording/fps
    int m_audioSampleRate = 48000;  // 设置项 recording/audioSampleRate
    core::VideoEncoderPreference m_encoderPreference = core::VideoEncoderPreference::Auto;  // recording/encoder
    int m_videoBitrateKbps = 0;      // 设置项 video/bitrateKbps（0 = 编码器自动）
    int m_countdownSec = 0;          // 设置项 record/countdownSec（0/3/5）
    bool m_recordCursor = true;      // 设置项 capture/recordCursor（默认开启真实鼠标指针录制）
    QString m_screenshotFormat = QStringLiteral("PNG");  // 设置项 capture/screenshotFormat（PNG/JPG/BMP）
    bool m_clickHighlightEnabled = false;  // 设置项 cursor/clickHighlight
    int m_clickHighlightColor = 0;         // 设置项 cursor/clickColor
    int m_clickHighlightRadius = 38;       // 设置项 cursor/clickRadius
    // 主控台下拉框持久化（加载期先暂存，buildUi 后由 applyLoadedState 阻塞信号回填）
    int m_savedCaptureMode = static_cast<int>(CaptureMode::FullScreen);
    QSize m_savedResolution;
    int m_savedAudioMode = static_cast<int>(AudioMode::Mixed);
    int m_savedContainer = static_cast<int>(core::ContainerFormat::Mp4);
    QString m_lastArtifactPath;  // 最近一次录制产物/截图，供「定位文件」使用
    CountdownOverlayWidget* m_countdownOverlay = nullptr;
    std::shared_ptr<core::RecordingConfig> m_pendingRecording;  // 倒计时结束待启动的录制配置
    std::wstring m_pendingOutputPath;
    std::shared_ptr<core::ICompositorLayer> m_cursorClickLayer;  // 鼠标点击高亮（跨帧累积脉冲）
    // 摄像头画中画：配置与图层实例常驻，便于预览拖拽/缩放实时热更新
    core::CameraPipConfig m_cameraPipConfig;
    bool m_cameraPipConfigured = false;  // 已配置则在图层栏保留 [摄像头 👁️ 🗑️] 胶囊
    std::shared_ptr<core::CameraPipLayer> m_cameraPipLayer;
    int m_systemVolumeValue = 500;
    int m_micVolumeValue = 500;
    bool m_systemMuted = false;
    bool m_micMuted = false;
    core::RectI m_selectedRegion{};
    QString m_selectedWindowTitle;
    void* m_selectedWindowHwnd = nullptr;
    FloatingBallWidget* m_floatingBall = nullptr;
    FloatingBallDecision m_floatingBallDecision;
    ScreenAnnotationOverlay* m_annotationOverlay = nullptr;
    QPointer<PlayerEditorDialog> m_playerEditorDialog;
    bool m_showFloatingBall = true;  // 设置项 ui/showFloatingBall：桌面悬浮球是否显示
    bool m_trayFallbackActive = false;
    bool m_forceQuitForRestart = false;  // 提权重启：跳过托盘/悬浮球关闭拦截
};

}  // namespace wpsrecorder::gui
