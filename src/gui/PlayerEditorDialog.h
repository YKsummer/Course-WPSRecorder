#pragma once

#include <QDialog>
#include <QString>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSlider;
class QTableWidget;
class QTabWidget;
class QWidget;

namespace wpsrecorder::core {
class FFmpegPlayerEngine;
class SrtSubtitleParser;
}  // namespace wpsrecorder::core

namespace wpsrecorder::gui {

class ClickableSeekSlider;
class FullscreenOverlayBar;
class PlayerStageWidget;
class TimelineEditorWidget;
class VideoSurfaceWidget;

// B5/M3-S2 后期处理工作台（按需延迟构造、关闭即释放解码线程与 waveOut 句柄，待机零常驻）：
// 左侧录制视频列表 + 右上多线程全格式丝滑播放器（点击直跳进度条 + 悬停时间气泡 + 矢量图标控制栏 + 2.5s 自动隐藏全屏悬浮条）
// + 右下可视化非线性时间轴剪辑台（胶片缩略图轨、标尺、红线游标、拆分、剔除/恢复、左右裁剪把手、多段拼接与异步导出）。
class PlayerEditorDialog : public QDialog {
    Q_OBJECT

public:
    PlayerEditorDialog(const QString& outputDirectory, const QString& initialFilePath = QString(),
                       QWidget* parent = nullptr);
    ~PlayerEditorDialog() override;

protected:
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void buildUi();
    void applyTheme();
    void refreshVideoList(const QString& selectPath = QString());
    void loadMediaFile(const QString& filePath, bool resetTimeline = true);
    void appendFileToTimeline(const QString& filePath);
    void ensurePlayerLoadedForClip(int clipIndex, std::int64_t sourceMs, bool autoPlay);
    void advancePlaybackToNextKeptClip();
    void seekTimelineToVisualMs(std::int64_t visualMs);
    void updateTransportUi();
    void updateTimelineSummary();
    void syncVolumeControls(int volume0To100);
    void syncRateControls(int comboIndex);
    void togglePlayPause();
    void seekRelativeMs(std::int64_t deltaMs);
    void seekToMs(std::int64_t targetMs);
    void toggleFullscreen();
    void closeFullscreenAndPause();
    void setEditingBusy(bool busy, const QString& statusText = QString());
    void finishEditTask(bool ok, const QString& statusText, const QString& resultFile);
    void cancelActiveEdit();
    void joinEditThread();
    void enqueueThumbnailsForFile(const QString& filePath);
    void stopThumbWorker();

    void onImportExternalFile();
    void onLocateSelectedFile();
    void onDeleteSelectedFile();
    void onLoadSubtitleClicked();
    void onAddSubtitleCue();
    void onDeleteSelectedSubtitleCue();
    void onPickSubtitleTime(bool isStart);
    void onSaveSubtitleFile();
    void onBurnHardSubtitles();
    void loadTtsVoicesLazy();
    void onTtsPreviewClicked();
    void onTtsMixExportClicked();
    void cleanupTtsPreview();
    void reloadSubtitleTableFromParser();
    void syncSubtitleTableToParser();
    void refreshLiveSubtitlePreview();
    void onSplitAtPlayhead();
    void onToggleExcludeSelected();
    void onShowAppendMenu();
    void onAppendExternalToTimeline();
    void onResetTimeline();
    void onExportTimelineMerged();
    void onExportTimelineParts();

    QString makeUniqueExportPath(const QString& suffixTag, const QString& ext) const;
    static QString formatMmSs(std::int64_t ms);

    QString m_outputDir;
    QString m_currentFilePath;
    QString m_lastExportedFile;
    std::int64_t m_durationMs = 0;
    int m_activeClipIndex = -1;
    int m_lastListRow = -1;
    bool m_advancingClip = false;
    bool m_seekingByUser = false;
    bool m_muted = false;
    int m_lastNonZeroVolume = 80;
    bool m_updatingSubTable = false;
    bool m_ttsVoicesLoaded = false;
    QString m_ttsPreviewWavPath;

    std::unique_ptr<core::FFmpegPlayerEngine> m_player;
    std::unique_ptr<core::SrtSubtitleParser> m_subtitle;
    std::thread m_editThread;
    std::atomic<bool> m_editCancel{false};
    bool m_editBusy = false;

    std::mutex m_thumbQueueMutex;
    std::deque<QString> m_thumbQueue;
    std::thread m_thumbThread;
    std::atomic<bool> m_thumbCancel{false};
    std::atomic<bool> m_thumbRunning{false};

    // 左侧列表
    QListWidget* m_videoList = nullptr;
    QLabel* m_listCountLabel = nullptr;

    // 右上播放器（窗口态 + 全屏悬浮控制条共用 m_videoStage）
    QWidget* m_videoContainer = nullptr;
    PlayerStageWidget* m_videoStage = nullptr;
    VideoSurfaceWidget* m_videoSurface = nullptr;
    FullscreenOverlayBar* m_fsOverlay = nullptr;

    QPushButton* m_playPauseBtn = nullptr;
    QPushButton* m_rewindBtn = nullptr;
    QPushButton* m_forwardBtn = nullptr;
    QLabel* m_timeCurrentLabel = nullptr;
    QLabel* m_timeTotalLabel = nullptr;
    ClickableSeekSlider* m_seekSlider = nullptr;
    QPushButton* m_muteBtn = nullptr;
    QSlider* m_volumeSlider = nullptr;
    QComboBox* m_rateCombo = nullptr;
    QPushButton* m_srtBtn = nullptr;
    QPushButton* m_fullscreenBtn = nullptr;

    // 右下多标签工作区（时间轴剪辑 / 字幕编辑与烧录）
    QTabWidget* m_bottomTabs = nullptr;

    // Tab 0：可视化非线性时间轴剪辑台
    TimelineEditorWidget* m_timeline = nullptr;
    QPushButton* m_splitClipBtn = nullptr;
    QPushButton* m_excludeClipBtn = nullptr;
    QPushButton* m_appendMenuBtn = nullptr;
    QPushButton* m_moveLeftBtn = nullptr;
    QPushButton* m_moveRightBtn = nullptr;
    QPushButton* m_resetTimelineBtn = nullptr;
    QComboBox* m_exportModeCombo = nullptr;
    QPushButton* m_exportPartsBtn = nullptr;
    QPushButton* m_exportTimelineBtn = nullptr;
    QLabel* m_timelineSummaryLabel = nullptr;

    // Tab 1：SRT 字幕可视化编辑与硬字幕烧录
    QTableWidget* m_subtitleTable = nullptr;
    QPushButton* m_subImportBtn = nullptr;
    QPushButton* m_subAddBtn = nullptr;
    QPushButton* m_subPickStartBtn = nullptr;
    QPushButton* m_subPickEndBtn = nullptr;
    QPushButton* m_subDeleteBtn = nullptr;
    QPushButton* m_subSaveBtn = nullptr;
    QPushButton* m_burnHardSubBtn = nullptr;

    // Tab 2：本机 SAPI 5 AI 配音 / 旁白（严格延迟加载，进入页签时才枚举音色）
    QComboBox* m_ttsVoiceCombo = nullptr;
    QComboBox* m_ttsRateCombo = nullptr;
    QDoubleSpinBox* m_ttsOffsetSpin = nullptr;
    QPushButton* m_ttsPickTimeBtn = nullptr;
    QSlider* m_ttsOrigVolSlider = nullptr;
    QLabel* m_ttsOrigVolLabel = nullptr;
    QSlider* m_ttsNarrVolSlider = nullptr;
    QLabel* m_ttsNarrVolLabel = nullptr;
    QPlainTextEdit* m_ttsScriptEdit = nullptr;
    QPushButton* m_ttsPreviewBtn = nullptr;
    QPushButton* m_ttsMixExportBtn = nullptr;

    // 底部异步任务状态栏
    QLabel* m_statusLabel = nullptr;
    QProgressBar* m_progressBar = nullptr;
    QPushButton* m_cancelEditBtn = nullptr;
    QPushButton* m_playExportedBtn = nullptr;
    QPushButton* m_locateExportedBtn = nullptr;
};

}  // namespace wpsrecorder::gui
