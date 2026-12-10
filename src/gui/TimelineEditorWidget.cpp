#include "TimelineEditorWidget.h"

#include <QDir>
#include <QFileInfo>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include <algorithm>
#include <cmath>

#include "GuiUtils.h"

namespace wpsrecorder::gui {
namespace {

constexpr int kPadX = 14;
constexpr int kRulerHeight = 24;
constexpr int kTrackTop = kRulerHeight + 6;
constexpr int kTrackHeight = 76;
constexpr int kHandleHitWidth = 14;  // 加宽左右裁剪把手命中区，轻松抓手
constexpr int kHandleDrawWidth = 8;

std::int64_t chooseTickStepMs(std::int64_t totalMs, int trackWidthPx) {
    if (totalMs <= 0 || trackWidthPx <= 0) {
        return 1000;
    }
    static constexpr std::int64_t kSteps[] = {
        1000, 2000, 5000, 10000, 15000, 30000, 60000, 120000, 300000, 600000};
    for (std::int64_t step : kSteps) {
        const double pxPerTick =
            static_cast<double>(step) * static_cast<double>(trackWidthPx) / static_cast<double>(totalMs);
        if (pxPerTick >= 68.0) {
            return step;
        }
    }
    return 600000;
}

}  // namespace

TimelineEditorWidget::TimelineEditorWidget(QWidget* parent) : QWidget(parent) {
    setMinimumHeight(kTrackTop + kTrackHeight + 16);
    setMaximumHeight(kTrackTop + kTrackHeight + 24);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMouseTracking(true);
    setFocusPolicy(Qt::ClickFocus);
}

QString TimelineEditorWidget::normalizeKey(const QString& filePath) {
    return QDir::toNativeSeparators(QFileInfo(filePath).absoluteFilePath()).toLower();
}

QString TimelineEditorWidget::formatTick(std::int64_t ms) {
    const std::int64_t totalSec = std::max<std::int64_t>(0, ms / 1000);
    const std::int64_t minutes = totalSec / 60;
    const std::int64_t seconds = totalSec % 60;
    return QStringLiteral("%1:%2").arg(minutes, 2, 10, QLatin1Char('0')).arg(seconds, 2, 10, QLatin1Char('0'));
}

std::int64_t TimelineEditorWidget::displayTotalMs() const {
    if (m_clips.empty()) {
        return 0;
    }
    if (isSingleClipSourceMode()) {
        return m_clips[0].sourceDurationMs;
    }
    if (m_frozenDisplayTotalMs > 0) {
        return m_frozenDisplayTotalMs;
    }
    return timelineTotalDurationMs(m_clips);
}

void TimelineEditorWidget::setSingleSource(const QString& filePath, std::int64_t durationMs) {
    m_clips.clear();
    m_selectedIndex = -1;
    m_activePlaybackIndex = -1;
    m_playheadMs = 0;
    m_dragMode = DragMode::None;
    m_frozenDisplayTotalMs = 0;

    if (!filePath.isEmpty() && durationMs > 0) {
        TimelineClip clip;
        clip.id = m_nextClipId++;
        clip.filePath = toWide(filePath);
        clip.label = QFileInfo(filePath).fileName().toUtf8().toStdString();
        clip.sourceDurationMs = durationMs;
        clip.inMs = 0;
        clip.outMs = durationMs;
        clip.excluded = false;
        m_clips.push_back(std::move(clip));
        m_selectedIndex = 0;
        m_activePlaybackIndex = 0;
    }
    update();
    emit clipSelected(m_selectedIndex);
    emit clipsChanged();
}

void TimelineEditorWidget::appendSource(const QString& filePath, std::int64_t durationMs) {
    if (filePath.isEmpty() || durationMs <= 0) {
        return;
    }
    const bool wasSingle = isSingleClipSourceMode();
    const std::int64_t prevSingleIn = wasSingle ? m_clips[0].inMs : 0;

    TimelineClip clip;
    clip.id = m_nextClipId++;
    clip.filePath = toWide(filePath);
    clip.label = QFileInfo(filePath).fileName().toUtf8().toStdString();
    clip.sourceDurationMs = durationMs;
    clip.inMs = 0;
    clip.outMs = durationMs;
    clip.excluded = false;
    m_clips.push_back(std::move(clip));
    m_selectedIndex = static_cast<int>(m_clips.size()) - 1;
    m_frozenDisplayTotalMs = 0;

    // 从单段源坐标系切换到多段拼接坐标系时，平滑转换游标位置
    if (wasSingle) {
        m_playheadMs = std::clamp<std::int64_t>(m_playheadMs - prevSingleIn, 0, timelineTotalDurationMs(m_clips));
    }
    update();
    emit clipSelected(m_selectedIndex);
    emit clipsChanged();
}

void TimelineEditorWidget::clearTimeline() {
    m_clips.clear();
    m_selectedIndex = -1;
    m_activePlaybackIndex = -1;
    m_playheadMs = 0;
    m_dragMode = DragMode::None;
    m_frozenDisplayTotalMs = 0;
    update();
    emit clipSelected(-1);
    emit clipsChanged();
}

bool TimelineEditorWidget::splitAtPlayhead() {
    if (m_clips.empty()) {
        return false;
    }
    const bool wasSingle = isSingleClipSourceMode();
    const std::int64_t splitPos = wasSingle ? (m_playheadMs - m_clips[0].inMs) : m_playheadMs;
    const int newIdx = splitClipAtTimelineMs(m_clips, splitPos, m_nextClipId);
    if (newIdx < 0) {
        return false;
    }
    ++m_nextClipId;
    m_selectedIndex = newIdx;
    m_frozenDisplayTotalMs = 0;
    if (wasSingle) {
        m_playheadMs = timelineClipStartMs(m_clips, static_cast<std::size_t>(newIdx));
    }
    update();
    emit clipSelected(m_selectedIndex);
    emit clipsChanged();
    return true;
}

bool TimelineEditorWidget::toggleSelectedExcluded() {
    if (m_selectedIndex < 0 || static_cast<std::size_t>(m_selectedIndex) >= m_clips.size()) {
        return false;
    }
    toggleClipExcluded(m_clips, static_cast<std::size_t>(m_selectedIndex));
    update();
    emit clipsChanged();
    return true;
}

bool TimelineEditorWidget::moveSelectedClip(int delta) {
    if (m_selectedIndex < 0 || static_cast<std::size_t>(m_selectedIndex) >= m_clips.size()) {
        return false;
    }
    const int moved = moveClip(m_clips, static_cast<std::size_t>(m_selectedIndex), delta);
    if (moved == m_selectedIndex) {
        return false;
    }
    m_selectedIndex = moved;
    m_playheadMs = timelineClipStartMs(m_clips, static_cast<std::size_t>(m_selectedIndex));
    update();
    emit clipSelected(m_selectedIndex);
    emit clipsChanged();
    return true;
}

void TimelineEditorWidget::setActivePlaybackClip(int clipIndex) {
    if (m_activePlaybackIndex != clipIndex) {
        m_activePlaybackIndex = clipIndex;
        update();
    }
}

void TimelineEditorWidget::setPlayheadMs(std::int64_t timelineMs) {
    const std::int64_t total = displayTotalMs();
    const std::int64_t clamped = std::clamp<std::int64_t>(timelineMs, 0, total);
    if (clamped != m_playheadMs) {
        m_playheadMs = clamped;
        update();
    }
}

void TimelineEditorWidget::syncPlayheadForClip(int clipIndex, std::int64_t sourceMs) {
    if (m_dragMode != DragMode::None || clipIndex < 0 || static_cast<std::size_t>(clipIndex) >= m_clips.size()) {
        return;
    }
    m_activePlaybackIndex = clipIndex;
    if (isSingleClipSourceMode()) {
        setPlayheadMs(std::clamp<std::int64_t>(sourceMs, 0, m_clips[0].sourceDurationMs));
        return;
    }
    const TimelineClip& clip = m_clips[static_cast<std::size_t>(clipIndex)];
    const std::int64_t clampedLocal = std::clamp(sourceMs, clip.inMs, clip.outMs);
    const std::int64_t tlMs =
        timelineClipStartMs(m_clips, static_cast<std::size_t>(clipIndex)) + (clampedLocal - clip.inMs);
    setPlayheadMs(tlMs);
}

void TimelineEditorWidget::syncPlayheadFromSourceMs(const QString& filePath, std::int64_t sourceMs) {
    if (m_dragMode != DragMode::None || m_clips.empty() || filePath.isEmpty()) {
        return;
    }
    if (isSingleClipSourceMode()) {
        if (normalizeKey(fromWide(m_clips[0].filePath)) == normalizeKey(filePath)) {
            setPlayheadMs(std::clamp<std::int64_t>(sourceMs, 0, m_clips[0].sourceDurationMs));
        }
        return;
    }

    const QString targetKey = normalizeKey(filePath);
    const auto tryClip = [&](int idx) -> bool {
        if (idx < 0 || static_cast<std::size_t>(idx) >= m_clips.size()) {
            return false;
        }
        const TimelineClip& clip = m_clips[static_cast<std::size_t>(idx)];
        if (normalizeKey(fromWide(clip.filePath)) != targetKey) {
            return false;
        }
        if (sourceMs >= clip.inMs - 40 && sourceMs <= clip.outMs + 40) {
            const std::int64_t clampedLocal = std::clamp(sourceMs, clip.inMs, clip.outMs);
            const std::int64_t tlMs =
                timelineClipStartMs(m_clips, static_cast<std::size_t>(idx)) + (clampedLocal - clip.inMs);
            setPlayheadMs(tlMs);
            return true;
        }
        return false;
    };

    if (tryClip(m_activePlaybackIndex)) {
        return;
    }
    const TimelineLookup curLoc = findClipAtTimelineMs(m_clips, m_playheadMs);
    if (tryClip(curLoc.clipIndex) || tryClip(m_selectedIndex)) {
        return;
    }
    for (std::size_t i = 0; i < m_clips.size(); ++i) {
        if (tryClip(static_cast<int>(i))) {
            return;
        }
    }
}

void TimelineEditorWidget::setThumbnailsForFile(const QString& filePath,
                                                const QVector<QPair<qint64, QImage>>& thumbs) {
    if (filePath.isEmpty()) {
        return;
    }
    m_thumbCache.insert(normalizeKey(filePath), thumbs);
    update();
}

bool TimelineEditorWidget::hasThumbnailsForFile(const QString& filePath) const {
    if (filePath.isEmpty()) {
        return false;
    }
    return m_thumbCache.contains(normalizeKey(filePath));
}

QRect TimelineEditorWidget::rulerRect() const {
    return QRect(kPadX, 0, std::max(1, width() - 2 * kPadX), kRulerHeight);
}

QRect TimelineEditorWidget::trackRect() const {
    return QRect(kPadX, kTrackTop, std::max(1, width() - 2 * kPadX), kTrackHeight);
}

int TimelineEditorWidget::msToX(std::int64_t timelineMs) const {
    const QRect tr = trackRect();
    const std::int64_t total = displayTotalMs();
    if (total <= 0) {
        return tr.left();
    }
    const double ratio = static_cast<double>(std::clamp<std::int64_t>(timelineMs, 0, total)) /
                         static_cast<double>(total);
    return tr.left() + static_cast<int>(std::lround(ratio * static_cast<double>(tr.width())));
}

std::int64_t TimelineEditorWidget::xToMs(int x) const {
    const QRect tr = trackRect();
    const std::int64_t total = displayTotalMs();
    if (total <= 0 || tr.width() <= 0) {
        return 0;
    }
    const double ratio =
        std::clamp(static_cast<double>(x - tr.left()) / static_cast<double>(tr.width()), 0.0, 1.0);
    return static_cast<std::int64_t>(std::llround(ratio * static_cast<double>(total)));
}

QRect TimelineEditorWidget::clipRect(std::size_t index) const {
    if (index >= m_clips.size()) {
        return QRect();
    }
    const QRect tr = trackRect();
    if (isSingleClipSourceMode()) {
        // 单段模式：直接按源视频完整坐标 [0..sourceDurationMs] 映射，拖首尾把手时 1:1 真实内移
        int x1 = msToX(m_clips[0].inMs);
        int x2 = msToX(m_clips[0].outMs);
        if (x2 < x1 + 16) {
            x2 = std::min(tr.right(), x1 + 16);
        }
        return QRect(x1, tr.top(), x2 - x1, tr.height());
    }

    const std::int64_t startMs = timelineClipStartMs(m_clips, index);
    const std::int64_t endMs = startMs + m_clips[index].durationMs();
    int x1 = msToX(startMs);
    int x2 = msToX(endMs);
    if (index > 0) {
        x1 += 1;
    }
    if (index + 1 < m_clips.size()) {
        x2 -= 1;
    }
    if (x2 < x1 + 8) {
        x2 = x1 + 8;
    }
    return QRect(x1, tr.top(), x2 - x1, tr.height());
}

int TimelineEditorWidget::hitTestTrimHandle(const QPoint& pos, bool& isLeftHandle) const {
    const auto checkClip = [&](int idx) -> bool {
        if (idx < 0 || static_cast<std::size_t>(idx) >= m_clips.size()) {
            return false;
        }
        const QRect r = clipRect(static_cast<std::size_t>(idx));
        if (pos.y() < r.top() || pos.y() > r.bottom()) {
            return false;
        }
        // 左右把手均向卡片内外双向扩宽命中区（共 14px），首尾拖手极易抓握
        const int half = kHandleHitWidth / 2;
        const QRect leftZone(r.left() - half + 2, r.top(), kHandleHitWidth, r.height());
        const QRect rightZone(r.right() - half - 1, r.top(), kHandleHitWidth, r.height());
        if (leftZone.contains(pos)) {
            isLeftHandle = true;
            return true;
        }
        if (rightZone.contains(pos)) {
            isLeftHandle = false;
            return true;
        }
        return false;
    };

    if (checkClip(m_selectedIndex)) {
        return m_selectedIndex;
    }
    for (std::size_t i = 0; i < m_clips.size(); ++i) {
        if (static_cast<int>(i) != m_selectedIndex && checkClip(static_cast<int>(i))) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int TimelineEditorWidget::hitTestClipBody(const QPoint& pos) const {
    for (std::size_t i = 0; i < m_clips.size(); ++i) {
        if (clipRect(i).contains(pos)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void TimelineEditorWidget::emitPlayheadScrub() {
    if (m_clips.empty()) {
        return;
    }
    if (isSingleClipSourceMode()) {
        const std::int64_t srcMs = std::clamp<std::int64_t>(m_playheadMs, 0, m_clips[0].sourceDurationMs);
        emit playheadScrubbed(0, static_cast<qint64>(srcMs), static_cast<qint64>(srcMs));
        return;
    }
    const TimelineLookup loc = findClipAtTimelineMs(m_clips, m_playheadMs);
    if (loc.clipIndex >= 0) {
        emit playheadScrubbed(loc.clipIndex, static_cast<qint64>(loc.localSourceMs),
                              static_cast<qint64>(m_playheadMs));
    }
}

void TimelineEditorWidget::paintEvent(QPaintEvent* event) {
    Q_UNUSED(event);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    p.setPen(QPen(QColor(0x2A, 0x31, 0x40), 1.0));
    p.setBrush(QColor(0x10, 0x14, 0x1C));
    p.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 6.0, 6.0);

    const QRect rRect = rulerRect();
    const QRect tr = trackRect();

    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x16, 0x1B, 0x26));
    p.drawRect(QRect(1, 1, width() - 2, kRulerHeight));
    p.setPen(QPen(QColor(0x26, 0x2E, 0x3E), 1.0));
    p.drawLine(1, kRulerHeight, width() - 2, kRulerHeight);

    const std::int64_t totalMs = displayTotalMs();
    if (m_clips.empty() || totalMs <= 0) {
        p.setPen(QColor(0x7E, 0x8B, 0x9F));
        QFont hintFont = font();
        hintFont.setPixelSize(12);
        p.setFont(hintFont);
        p.drawText(tr, Qt::AlignCenter,
                   QStringLiteral("在左侧选择视频后将自动生成可视化时间轴（支持首尾把手裁剪、拆分、去中段与多段拼接）"));
        return;
    }

    // 绘制时间标尺刻度（避开红线播放游标顶帽与右边缘，消除刻度重影）
    const std::int64_t majorStep = chooseTickStepMs(totalMs, tr.width());
    const std::int64_t minorStep = std::max<std::int64_t>(250, majorStep / 4);
    const int playX = msToX(m_playheadMs);
    const QRect playheadCapZone(playX - 8, 0, 17, kRulerHeight);
    QFont tickFont(QStringLiteral("Consolas"));
    tickFont.setPixelSize(10);
    p.setFont(tickFont);

    for (std::int64_t t = 0; t <= totalMs; t += minorStep) {
        const int x = msToX(t);
        const bool isMajor = (t % majorStep == 0);
        p.setPen(QColor(isMajor ? 0x62 : 0x3B, isMajor ? 0x72 : 0x46, isMajor ? 0x8A : 0x5A));
        p.drawLine(x, isMajor ? (kRulerHeight - 9) : (kRulerHeight - 5), x, kRulerHeight - 1);
        if (isMajor) {
            const QString tickText = formatTick(t);
            const int textW = p.fontMetrics().horizontalAdvance(tickText) + 2;
            const QRect labelRect(x + 3, 2, textW, 13);
            if (labelRect.right() <= rRect.right() - 4 && !labelRect.intersects(playheadCapZone)) {
                p.setPen(QColor(0x9A, 0xA8, 0xBC));
                p.drawText(x + 3, 13, tickText);
            }
        }
    }

    // 胶片缩略图平铺工具函数
    const auto drawFilmstripInRect = [&](const QRect& destRect, const QString& filePath,
                                         std::int64_t rangeInMs, std::int64_t rangeOutMs) {
        const QString key = normalizeKey(filePath);
        const auto it = m_thumbCache.constFind(key);
        if (it != m_thumbCache.constEnd() && !it.value().isEmpty()) {
            const auto& thumbs = it.value();
            const int tileW =
                std::max(54, static_cast<int>(std::lround(static_cast<double>(destRect.height()) * 16.0 / 9.0)));
            const int tileCount = std::max(1, (destRect.width() + tileW - 1) / tileW);
            const std::int64_t spanMs = std::max<std::int64_t>(1, rangeOutMs - rangeInMs);
            for (int t = 0; t < tileCount; ++t) {
                const double frac = (static_cast<double>(t) + 0.5) / static_cast<double>(tileCount);
                const std::int64_t sampleMs =
                    rangeInMs + static_cast<std::int64_t>(std::llround(frac * static_cast<double>(spanMs)));
                int bestIdx = 0;
                std::int64_t bestDist = std::abs(thumbs[0].first - sampleMs);
                for (int k = 1; k < thumbs.size(); ++k) {
                    const std::int64_t d = std::abs(thumbs[k].first - sampleMs);
                    if (d < bestDist) {
                        bestDist = d;
                        bestIdx = k;
                    }
                }
                const QImage& img = thumbs[bestIdx].second;
                if (!img.isNull()) {
                    const QRect tileRect(destRect.left() + t * tileW, destRect.top(), tileW + 1, destRect.height());
                    const QSize scaled = img.size().scaled(tileRect.size(), Qt::KeepAspectRatioByExpanding);
                    const QRect srcRect((scaled.width() - tileRect.width()) / 2,
                                        (scaled.height() - tileRect.height()) / 2, tileRect.width(), tileRect.height());
                    p.drawImage(tileRect, img.scaled(scaled, Qt::IgnoreAspectRatio, Qt::FastTransformation), srcRect);
                }
            }
        } else {
            QLinearGradient grad(destRect.topLeft(), destRect.bottomLeft());
            grad.setColorAt(0.0, QColor(0x23, 0x33, 0x4E));
            grad.setColorAt(1.0, QColor(0x16, 0x20, 0x32));
            p.fillRect(destRect, grad);
        }
    };

    // 单段模式：先在整条轨道铺满完整源胶片，并在两侧绘制已裁掉的首尾暗影遮罩（随时可往外拖回还原）
    if (isSingleClipSourceMode()) {
        const TimelineClip& only = m_clips[0];
        QPainterPath fullPath;
        fullPath.addRoundedRect(tr, 5.0, 5.0);
        p.save();
        p.setClipPath(fullPath);
        drawFilmstripInRect(tr, fromWide(only.filePath), 0, only.sourceDurationMs);

        const QRect activeRect = clipRect(0);
        const auto drawTrimmedMask = [&](const QRect& maskRect) {
            if (maskRect.width() <= 0) {
                return;
            }
            p.fillRect(maskRect, QColor(8, 11, 18, 192));
            p.setPen(QPen(QColor(0x64, 0x74, 0x8B, 95), 1.2));
            for (int hx = maskRect.left() - maskRect.height(); hx < maskRect.right(); hx += 10) {
                p.drawLine(hx, maskRect.bottom(), hx + maskRect.height(), maskRect.top());
            }
        };
        if (activeRect.left() > tr.left()) {
            drawTrimmedMask(QRect(tr.left(), tr.top(), activeRect.left() - tr.left(), tr.height()));
        }
        if (activeRect.right() < tr.right()) {
            drawTrimmedMask(QRect(activeRect.right() + 1, tr.top(), tr.right() - activeRect.right(), tr.height()));
        }
        p.restore();
        p.setPen(QPen(QColor(0x28, 0x32, 0x45), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(tr.adjusted(0, 0, -1, -1), 5.0, 5.0);
    }

    QFont badgeFont = font();
    badgeFont.setPixelSize(11);
    badgeFont.setBold(true);

    for (std::size_t i = 0; i < m_clips.size(); ++i) {
        const TimelineClip& clip = m_clips[i];
        const QRect cr = clipRect(i);
        const bool selected = (static_cast<int>(i) == m_selectedIndex);

        QPainterPath cardPath;
        cardPath.addRoundedRect(cr, 5.0, 5.0);

        p.save();
        p.setClipPath(cardPath);

        if (!isSingleClipSourceMode()) {
            p.fillRect(cr, clip.excluded ? QColor(0x1B, 0x1F, 0x28) : QColor(0x1C, 0x24, 0x33));
            drawFilmstripInRect(cr, fromWide(clip.filePath), clip.inMs, clip.outMs);
        }

        // 顶部半透明渐变遮罩
        QLinearGradient topScrim(cr.topLeft(), QPoint(cr.left(), cr.top() + 26));
        topScrim.setColorAt(0.0, QColor(8, 12, 18, 215));
        topScrim.setColorAt(1.0, QColor(8, 12, 18, 45));
        p.fillRect(QRect(cr.left(), cr.top(), cr.width(), 26), topScrim);

        if (clip.excluded) {
            p.fillRect(cr, QColor(12, 15, 22, 178));
            p.setPen(QPen(QColor(0x64, 0x74, 0x8B, 115), 1.5));
            for (int hx = cr.left() - cr.height(); hx < cr.right(); hx += 12) {
                p.drawLine(hx, cr.bottom(), hx + cr.height(), cr.top());
            }
            if (cr.width() >= 52) {
                const QRect pill(cr.center().x() - 26, cr.center().y() - 10, 52, 20);
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0xB9, 0x1C, 0x1C, 215));
                p.drawRoundedRect(pill, 4.0, 4.0);
                p.setPen(QColor(0xFF, 0xFF, 0xFF));
                p.setFont(badgeFont);
                p.drawText(pill, Qt::AlignCenter, QStringLiteral("已剔除"));
            }
        }

        p.setFont(badgeFont);
        p.setPen(clip.excluded ? QColor(0x94, 0xA3, 0xB8) : QColor(0xF1, 0xF5, 0xF9));
        const double durSec = static_cast<double>(clip.durationMs()) / 1000.0;
        const QString caption =
            (cr.width() >= 150)
                ? QStringLiteral("#%1 · %2~%3 (%4s)")
                      .arg(i + 1)
                      .arg(formatTick(clip.inMs), formatTick(clip.outMs))
                      .arg(durSec, 0, 'f', 1)
                : QStringLiteral("#%1 (%2s)").arg(i + 1).arg(durSec, 0, 'f', 1);
        p.drawText(cr.adjusted(selected ? kHandleDrawWidth + 4 : 6, 3, -(selected ? kHandleDrawWidth + 4 : 6), -4),
                   Qt::AlignLeft | Qt::AlignTop, caption);

        // 选中片段左右蓝色裁剪把手（8px + 居中白色握持竖线）
        if (selected && cr.width() >= 22) {
            const QRect leftHandle(cr.left(), cr.top(), kHandleDrawWidth, cr.height());
            const QRect rightHandle(cr.right() - kHandleDrawWidth + 1, cr.top(), kHandleDrawWidth, cr.height());
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0x3B, 0x82, 0xF6, 240));
            p.drawRect(leftHandle);
            p.drawRect(rightHandle);

            p.setPen(QPen(QColor(0xFF, 0xFF, 0xFF, 230), 1.5, Qt::SolidLine, Qt::RoundCap));
            const int midY = cr.center().y();
            p.drawLine(leftHandle.center().x(), midY - 10, leftHandle.center().x(), midY + 10);
            p.drawLine(rightHandle.center().x(), midY - 10, rightHandle.center().x(), midY + 10);
        }

        p.restore();

        p.setBrush(Qt::NoBrush);
        if (selected) {
            p.setPen(QPen(QColor(0x3B, 0x82, 0xF6), 2.0));
        } else if (static_cast<int>(i) == m_activePlaybackIndex && !clip.excluded) {
            p.setPen(QPen(QColor(0x10, 0xB9, 0x81), 1.5));
        } else {
            p.setPen(QPen(clip.excluded ? QColor(0x47, 0x55, 0x69) : QColor(0x38, 0x45, 0x5A), 1.0));
        }
        p.drawRoundedRect(cr.adjusted(0, 0, -1, -1), 5.0, 5.0);
    }

    // 红色播放游标（顶倒三角 + 贯穿红线；playX 已于标尺阶段对齐计算）
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0xEF, 0x44, 0x44));
    QPolygonF head;
    head << QPointF(playX - 6.0, 2.0) << QPointF(playX + 6.0, 2.0) << QPointF(playX + 6.0, 10.0)
         << QPointF(playX, 17.0) << QPointF(playX - 6.0, 10.0);
    p.drawPolygon(head);
    p.setPen(QPen(QColor(0xEF, 0x44, 0x44), 2.0));
    p.drawLine(playX, 16, playX, height() - 4);
}

void TimelineEditorWidget::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || m_clips.empty()) {
        QWidget::mousePressEvent(event);
        return;
    }

    bool isLeft = false;
    const int handleIdx = hitTestTrimHandle(event->pos(), isLeft);
    if (handleIdx >= 0) {
        m_selectedIndex = handleIdx;
        m_dragClipIndex = handleIdx;
        m_dragMode = isLeft ? DragMode::TrimLeft : DragMode::TrimRight;
        m_dragStartX = event->pos().x();
        m_dragOrigInMs = m_clips[static_cast<std::size_t>(handleIdx)].inMs;
        m_dragOrigOutMs = m_clips[static_cast<std::size_t>(handleIdx)].outMs;
        m_dragOrigTotalMs = std::max<std::int64_t>(1, displayTotalMs());
        if (!isSingleClipSourceMode()) {
            // 多段拖动期间冻结比例尺，避免拖动中整条轨道重排导致把手视觉抖动
            m_frozenDisplayTotalMs = m_dragOrigTotalMs;
        }
        setCursor(Qt::SizeHorCursor);
        update();
        emit clipSelected(m_selectedIndex);
        event->accept();
        return;
    }

    const int bodyIdx = hitTestClipBody(event->pos());
    if (bodyIdx >= 0 && bodyIdx != m_selectedIndex) {
        m_selectedIndex = bodyIdx;
        emit clipSelected(m_selectedIndex);
    }

    m_dragMode = DragMode::ScrubPlayhead;
    m_playheadMs = xToMs(event->pos().x());
    update();
    emitPlayheadScrub();
    event->accept();
}

void TimelineEditorWidget::mouseMoveEvent(QMouseEvent* event) {
    if (m_clips.empty()) {
        unsetCursor();
        return;
    }

    if (m_dragMode == DragMode::ScrubPlayhead) {
        m_playheadMs = xToMs(event->pos().x());
        update();
        emitPlayheadScrub();
        event->accept();
        return;
    }

    if ((m_dragMode == DragMode::TrimLeft || m_dragMode == DragMode::TrimRight) && m_dragClipIndex >= 0 &&
        static_cast<std::size_t>(m_dragClipIndex) < m_clips.size()) {
        TimelineClip& clip = m_clips[static_cast<std::size_t>(m_dragClipIndex)];
        const bool isLeft = (m_dragMode == DragMode::TrimLeft);
        std::int64_t targetBoundary = 0;

        if (isSingleClipSourceMode()) {
            // 单段模式：直接将鼠标像素坐标映射为源视频毫秒，严格 1:1 跟手
            targetBoundary = xToMs(event->pos().x());
        } else {
            const QRect tr = trackRect();
            const int dx = event->pos().x() - m_dragStartX;
            const std::int64_t deltaMs = static_cast<std::int64_t>(
                std::llround(static_cast<double>(dx) * static_cast<double>(m_dragOrigTotalMs) /
                             static_cast<double>(std::max(1, tr.width()))));
            targetBoundary = (isLeft ? m_dragOrigInMs : m_dragOrigOutMs) + deltaMs;
        }

        if (trimClipHandle(clip, isLeft, targetBoundary)) {
            if (isSingleClipSourceMode()) {
                m_playheadMs = isLeft ? clip.inMs : clip.outMs;
            } else {
                const std::int64_t clipStart = timelineClipStartMs(m_clips, static_cast<std::size_t>(m_dragClipIndex));
                m_playheadMs = isLeft ? clipStart : (clipStart + clip.durationMs());
            }
            update();
            emit clipsChanged();
            emit playheadScrubbed(m_dragClipIndex, static_cast<qint64>(isLeft ? clip.inMs : clip.outMs),
                                  static_cast<qint64>(m_playheadMs));
        }
        event->accept();
        return;
    }

    bool isLeft = false;
    if (hitTestTrimHandle(event->pos(), isLeft) >= 0) {
        setCursor(Qt::SizeHorCursor);
    } else if (rulerRect().contains(event->pos()) || trackRect().contains(event->pos())) {
        setCursor(Qt::PointingHandCursor);
    } else {
        unsetCursor();
    }
}

void TimelineEditorWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && m_dragMode != DragMode::None) {
        const bool wasTrim = (m_dragMode == DragMode::TrimLeft || m_dragMode == DragMode::TrimRight);
        m_dragMode = DragMode::None;
        m_dragClipIndex = -1;
        if (wasTrim && m_frozenDisplayTotalMs > 0) {
            m_frozenDisplayTotalMs = 0;
            m_playheadMs = std::clamp<std::int64_t>(m_playheadMs, 0, displayTotalMs());
            update();
        }
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void TimelineEditorWidget::leaveEvent(QEvent* event) {
    if (m_dragMode == DragMode::None) {
        unsetCursor();
    }
    QWidget::leaveEvent(event);
}

}  // namespace wpsrecorder::gui
