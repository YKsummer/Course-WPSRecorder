#pragma once

#include <QImage>
#include <QMap>
#include <QPair>
#include <QString>
#include <QVector>
#include <QWidget>

#include <cstdint>
#include <vector>

#include "TimelineMath.h"

namespace wpsrecorder::gui {

// 可视化非线性时间轴控件（NLE 胶片缩略图轨 + 时间标尺 + 拖拽裁剪把手 + 红线播放游标）：
// - 支持单文件在播放游标处拆分（Split）、剔除/恢复中段、拖拽左右把手微调入出点；
// - 支持追加多文件片段并左右调整顺序，实时联动顶部播放器预览画面。
class TimelineEditorWidget : public QWidget {
    Q_OBJECT

public:
    explicit TimelineEditorWidget(QWidget* parent = nullptr);

    void setSingleSource(const QString& filePath, std::int64_t durationMs);
    void appendSource(const QString& filePath, std::int64_t durationMs);
    void clearTimeline();

    bool splitAtPlayhead();
    bool toggleSelectedExcluded();
    bool moveSelectedClip(int delta);

    void setPlayheadMs(std::int64_t timelineMs);
    void syncPlayheadFromSourceMs(const QString& filePath, std::int64_t sourceMs);

    void setThumbnailsForFile(const QString& filePath, const QVector<QPair<qint64, QImage>>& thumbs);
    bool hasThumbnailsForFile(const QString& filePath) const;

    const std::vector<TimelineClip>& clips() const { return m_clips; }
    int selectedClipIndex() const { return m_selectedIndex; }
    std::int64_t playheadMs() const { return m_playheadMs; }
    std::int64_t displayTotalMs() const;
    bool isSingleClipSourceMode() const { return m_clips.size() == 1 && m_clips[0].sourceDurationMs > 0; }
    bool hasUnsavedEdits() const { return hasTimelineEdits(m_clips); }
    void setActivePlaybackClip(int clipIndex);
    void syncPlayheadForClip(int clipIndex, std::int64_t sourceMs);

signals:
    void playheadScrubbed(int clipIndex, qint64 sourceMs, qint64 timelineMs);
    void clipSelected(int clipIndex);
    void clipsChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    enum class DragMode {
        None = 0,
        ScrubPlayhead = 1,
        TrimLeft = 2,
        TrimRight = 3,
    };

    QRect rulerRect() const;
    QRect trackRect() const;
    int msToX(std::int64_t timelineMs) const;
    std::int64_t xToMs(int x) const;
    QRect clipRect(std::size_t index) const;
    int hitTestTrimHandle(const QPoint& pos, bool& isLeftHandle) const;
    int hitTestClipBody(const QPoint& pos) const;
    void emitPlayheadScrub();

    static QString normalizeKey(const QString& filePath);
    static QString formatTick(std::int64_t ms);

    std::vector<TimelineClip> m_clips;
    int m_nextClipId = 1;
    int m_selectedIndex = -1;
    int m_activePlaybackIndex = -1;
    std::int64_t m_playheadMs = 0;

    DragMode m_dragMode = DragMode::None;
    int m_dragClipIndex = -1;
    int m_dragStartX = 0;
    std::int64_t m_dragOrigInMs = 0;
    std::int64_t m_dragOrigOutMs = 0;
    std::int64_t m_dragOrigTotalMs = 0;
    std::int64_t m_frozenDisplayTotalMs = 0;

    QMap<QString, QVector<QPair<qint64, QImage>>> m_thumbCache;
};

}  // namespace wpsrecorder::gui
