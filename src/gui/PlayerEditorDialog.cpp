#include "PlayerEditorDialog.h"

#include <QAbstractSpinBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QSlider>
#include <QSplitter>
#include <QStyle>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

#include "DropdownComboBox.h"
#include "GuiUtils.h"
#include "TimelineEditorWidget.h"
#include "ai/TtsNarrationEngine.h"
#include "common/SecureFileGuard.h"
#include "editor/MediaEditorEngine.h"
#include "player/FFmpegPlayerEngine.h"
#include "player/SrtSubtitleParser.h"

namespace wpsrecorder::gui {
namespace {

enum class TransportIconKind {
    Play,
    Pause,
    Rewind5,
    Forward5,
    VolumeOn,
    VolumeMuted,
    SubtitleCc,
    FullscreenEnter,
    FullscreenExit,
    CloseCross,
};

QIcon makeTransportIcon(TransportIconKind kind, const QColor& color = QColor(0xE7, 0xED, 0xF7)) {
    constexpr int kSize = 20;
    QPixmap pm(kSize, kSize);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(QPen(color, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(color);

    switch (kind) {
        case TransportIconKind::Play: {
            QPolygonF tri;
            tri << QPointF(6.0, 4.0) << QPointF(16.0, 10.0) << QPointF(6.0, 16.0);
            p.drawPolygon(tri);
            break;
        }
        case TransportIconKind::Pause: {
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(QRectF(5.0, 4.0, 3.6, 12.0), 1.2, 1.2);
            p.drawRoundedRect(QRectF(11.4, 4.0, 3.6, 12.0), 1.2, 1.2);
            break;
        }
        case TransportIconKind::Rewind5: {
            QPolygonF leftTri;
            leftTri << QPointF(10.0, 4.5) << QPointF(3.5, 10.0) << QPointF(10.0, 15.5);
            QPolygonF rightTri;
            rightTri << QPointF(16.5, 4.5) << QPointF(10.0, 10.0) << QPointF(16.5, 15.5);
            p.drawPolygon(leftTri);
            p.drawPolygon(rightTri);
            break;
        }
        case TransportIconKind::Forward5: {
            QPolygonF leftTri;
            leftTri << QPointF(3.5, 4.5) << QPointF(10.0, 10.0) << QPointF(3.5, 15.5);
            QPolygonF rightTri;
            rightTri << QPointF(10.0, 4.5) << QPointF(16.5, 10.0) << QPointF(10.0, 15.5);
            p.drawPolygon(leftTri);
            p.drawPolygon(rightTri);
            break;
        }
        case TransportIconKind::VolumeOn: {
            QPolygonF spk;
            spk << QPointF(3.0, 7.5) << QPointF(6.5, 7.5) << QPointF(10.5, 4.2) << QPointF(10.5, 15.8)
                << QPointF(6.5, 12.5) << QPointF(3.0, 12.5);
            p.drawPolygon(spk);
            p.setBrush(Qt::NoBrush);
            p.drawArc(QRectF(10.0, 6.2, 5.2, 7.6), -45 * 16, 90 * 16);
            p.drawArc(QRectF(11.0, 4.0, 7.2, 12.0), -45 * 16, 90 * 16);
            break;
        }
        case TransportIconKind::VolumeMuted: {
            QPolygonF spk;
            spk << QPointF(3.0, 7.5) << QPointF(6.5, 7.5) << QPointF(10.5, 4.2) << QPointF(10.5, 15.8)
                << QPointF(6.5, 12.5) << QPointF(3.0, 12.5);
            p.drawPolygon(spk);
            p.setPen(QPen(QColor(0xF8, 0x71, 0x71), 2.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(13.0, 7.0), QPointF(17.5, 13.0));
            p.drawLine(QPointF(17.5, 7.0), QPointF(13.0, 13.0));
            break;
        }
        case TransportIconKind::SubtitleCc: {
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(2.5, 4.0, 15.0, 12.0), 2.5, 2.5);
            QFont f;
            f.setPixelSize(8);
            f.setBold(true);
            p.setFont(f);
            p.drawText(QRectF(2.5, 4.0, 15.0, 12.0), Qt::AlignCenter, QStringLiteral("CC"));
            break;
        }
        case TransportIconKind::FullscreenEnter: {
            p.setBrush(Qt::NoBrush);
            p.drawPolyline(QPolygonF({QPointF(3.5, 8.0), QPointF(3.5, 3.5), QPointF(8.0, 3.5)}));
            p.drawPolyline(QPolygonF({QPointF(12.0, 3.5), QPointF(16.5, 3.5), QPointF(16.5, 8.0)}));
            p.drawPolyline(QPolygonF({QPointF(3.5, 12.0), QPointF(3.5, 16.5), QPointF(8.0, 16.5)}));
            p.drawPolyline(QPolygonF({QPointF(12.0, 16.5), QPointF(16.5, 16.5), QPointF(16.5, 12.0)}));
            break;
        }
        case TransportIconKind::FullscreenExit: {
            p.setBrush(Qt::NoBrush);
            p.drawPolyline(QPolygonF({QPointF(8.0, 3.5), QPointF(8.0, 8.0), QPointF(3.5, 8.0)}));
            p.drawPolyline(QPolygonF({QPointF(12.0, 3.5), QPointF(12.0, 8.0), QPointF(16.5, 8.0)}));
            p.drawPolyline(QPolygonF({QPointF(8.0, 16.5), QPointF(8.0, 12.0), QPointF(3.5, 12.0)}));
            p.drawPolyline(QPolygonF({QPointF(12.0, 16.5), QPointF(12.0, 12.0), QPointF(16.5, 12.0)}));
            break;
        }
        case TransportIconKind::CloseCross: {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(color, 2.2, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(5.0, 5.0), QPointF(15.0, 15.0));
            p.drawLine(QPointF(15.0, 5.0), QPointF(5.0, 15.0));
            break;
        }
    }
    return QIcon(pm);
}

QString formatFileSize(qint64 bytes) {
    if (bytes >= 1024LL * 1024LL) {
        return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
    }
    if (bytes >= 1024LL) {
        return QStringLiteral("%1 KB").arg(static_cast<double>(bytes) / 1024.0, 0, 'f', 1);
    }
    return QStringLiteral("%1 B").arg(bytes);
}

QString formatClockMmSs(std::int64_t ms) {
    const std::int64_t sec = std::max<std::int64_t>(0, ms / 1000);
    const std::int64_t minutes = sec / 60;
    const std::int64_t remain = sec % 60;
    return QStringLiteral("%1:%2").arg(minutes, 2, 10, QLatin1Char('0')).arg(remain, 2, 10, QLatin1Char('0'));
}

}  // namespace

// 点击直跳进度条 + 悬停时间气泡 + 拖动节流异步 Seek
class ClickableSeekSlider : public QSlider {
public:
    explicit ClickableSeekSlider(QWidget* parent = nullptr) : QSlider(Qt::Horizontal, parent) {
        setMouseTracking(true);
        setCursor(Qt::PointingHandCursor);
        m_hoverBubble = new QLabel(nullptr, Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus);
        m_hoverBubble->setAttribute(Qt::WA_ShowWithoutActivating, true);
        m_hoverBubble->setStyleSheet(QStringLiteral(
            "QLabel { background-color: rgba(15, 20, 30, 238); color: #F8FAFC;"
            " border: 1px solid #3B82F6; border-radius: 5px; padding: 2px 7px;"
            " font-family: Consolas, monospace; font-size: 11px; font-weight: 600; }"));
        m_hoverBubble->hide();
    }

    ~ClickableSeekSlider() override {
        delete m_hoverBubble;
        m_hoverBubble = nullptr;
    }

    std::function<void(int)> onSeekPressed;
    std::function<void(int)> onSeekMoved;
    std::function<void(int)> onSeekReleased;

protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && maximum() > minimum()) {
            const int val = valueFromX(event->pos().x());
            setValue(val);
            m_dragging = true;
            m_throttle.restart();
            updateBubble(event->pos().x(), val);
            if (onSeekPressed) {
                onSeekPressed(val);
            }
            event->accept();
            return;
        }
        QSlider::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (maximum() > minimum()) {
            const int val = valueFromX(event->pos().x());
            updateBubble(event->pos().x(), val);
            if (m_dragging) {
                setValue(val);
                if (!m_throttle.isValid() || m_throttle.elapsed() >= 35) {
                    m_throttle.restart();
                    if (onSeekMoved) {
                        onSeekMoved(val);
                    }
                }
                event->accept();
                return;
            }
        }
        QSlider::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && m_dragging) {
            m_dragging = false;
            const int val = valueFromX(event->pos().x());
            setValue(val);
            if (onSeekReleased) {
                onSeekReleased(val);
            }
            event->accept();
            return;
        }
        QSlider::mouseReleaseEvent(event);
    }

    void leaveEvent(QEvent* event) override {
        if (!m_dragging && m_hoverBubble != nullptr) {
            m_hoverBubble->hide();
        }
        QSlider::leaveEvent(event);
    }

    void hideEvent(QHideEvent* event) override {
        if (m_hoverBubble != nullptr) {
            m_hoverBubble->hide();
        }
        QSlider::hideEvent(event);
    }

private:
    int valueFromX(int x) const {
        const int clampedX = std::clamp(x, 0, std::max(1, width()));
        return QStyle::sliderValueFromPosition(minimum(), maximum(), clampedX, std::max(1, width()), false);
    }

    void updateBubble(int localX, int valMs) {
        if (m_hoverBubble == nullptr || maximum() <= minimum()) {
            return;
        }
        m_hoverBubble->setText(formatClockMmSs(valMs));
        m_hoverBubble->adjustSize();
        const QPoint globalPos = mapToGlobal(QPoint(std::clamp(localX, 0, width()), 0));
        m_hoverBubble->move(globalPos.x() - m_hoverBubble->width() / 2,
                            globalPos.y() - m_hoverBubble->height() - 8);
        if (!m_hoverBubble->isVisible()) {
            m_hoverBubble->show();
        }
    }

    QLabel* m_hoverBubble = nullptr;
    QElapsedTimer m_throttle;
    bool m_dragging = false;
};

// 内置视频/音频画面绘制控件：采用单槽丢旧保新（Latest-Frame Slot），杜绝高帧率 UI 事件队列积压
class VideoSurfaceWidget : public QWidget {
public:
    explicit VideoSurfaceWidget(QWidget* parent = nullptr) : QWidget(parent) {
        setMinimumHeight(230);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setFocusPolicy(Qt::StrongFocus);
        setMouseTracking(true);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
    }

    // 解码线程安全提交最新帧：覆盖槽位并合并重绘投递，UI 线程始终只绘制最新一帧
    void submitLatestFrame(QImage&& image, const QString& subtitle) {
        {
            std::lock_guard<std::mutex> lock(m_slotMutex);
            m_pendingFrame = std::move(image);
            m_pendingSubtitle = subtitle;
        }
        if (!m_flushQueued.exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(
                this, [this]() { flushLatestFrame(); }, Qt::QueuedConnection);
        }
    }

    void setAudioOnlyInfo(const QString& title, const QString& subtitle) {
        {
            std::lock_guard<std::mutex> lock(m_slotMutex);
            m_pendingFrame = QImage();
            m_pendingSubtitle = subtitle;
        }
        m_frame = QImage();
        m_audioOnly = true;
        m_audioTitle = title;
        m_subtitle = subtitle;
        update();
    }

    void setSubtitleText(const QString& subtitle) {
        {
            std::lock_guard<std::mutex> lock(m_slotMutex);
            m_pendingSubtitle = subtitle;
        }
        if (m_subtitle != subtitle) {
            m_subtitle = subtitle;
            update();
        }
    }

    void clearSurface(const QString& hint) {
        {
            std::lock_guard<std::mutex> lock(m_slotMutex);
            m_pendingFrame = QImage();
            m_pendingSubtitle.clear();
        }
        m_frame = QImage();
        m_audioOnly = false;
        m_subtitle.clear();
        m_placeholder = hint;
        update();
    }

    std::function<void()> onDoubleClick;

protected:
    void paintEvent(QPaintEvent* event) override {
        Q_UNUSED(event);
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.fillRect(rect(), QColor(0x0A, 0x0D, 0x13));

        if (!m_frame.isNull()) {
            const QSize fitted = m_frame.size().scaled(size(), Qt::KeepAspectRatio);
            const QRect target((width() - fitted.width()) / 2, (height() - fitted.height()) / 2, fitted.width(),
                               fitted.height());
            painter.drawImage(target, m_frame);
        } else if (m_audioOnly) {
            painter.setPen(QColor(0x3B, 0x82, 0xF6));
            QFont iconFont = font();
            iconFont.setPixelSize(34);
            iconFont.setBold(true);
            painter.setFont(iconFont);
            painter.drawText(rect().adjusted(0, -28, 0, 0), Qt::AlignCenter, QStringLiteral("AUDIO"));
            painter.setPen(QColor(0xE7, 0xED, 0xF7));
            QFont titleFont = font();
            titleFont.setPixelSize(14);
            painter.setFont(titleFont);
            painter.drawText(rect().adjusted(20, 42, -20, 0), Qt::AlignCenter, m_audioTitle);
        } else {
            painter.setPen(QColor(0x8B, 0x97, 0xA8));
            QFont hintFont = font();
            hintFont.setPixelSize(14);
            painter.setFont(hintFont);
            painter.drawText(rect(), Qt::AlignCenter,
                             m_placeholder.isEmpty() ? QStringLiteral("请在左侧选择视频文件开始预览与剪辑")
                                                     : m_placeholder);
        }

        // 软字幕叠加：底部居中黑底半透明圆角胶囊（全屏时自动抬高避开底部悬浮条）
        if (!m_subtitle.isEmpty()) {
            const bool isFs = window() != nullptr && window()->isFullScreen();
            QFont subFont = font();
            subFont.setPixelSize(isFs ? 24 : 16);
            subFont.setBold(true);
            painter.setFont(subFont);
            const int maxTextW = std::max(120, width() - 48);
            const QRect textBounds = painter.fontMetrics().boundingRect(
                QRect(0, 0, maxTextW, 140), Qt::AlignHCenter | Qt::TextWordWrap, m_subtitle);
            const int bottomMargin = isFs ? 96 : 24;
            const QRect bgRect((width() - textBounds.width() - 28) / 2,
                               height() - textBounds.height() - bottomMargin, textBounds.width() + 28,
                               textBounds.height() + 14);
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(12, 16, 24, 195));
            painter.drawRoundedRect(bgRect, 8.0, 8.0);
            painter.setPen(QColor(0xFF, 0xFF, 0xFF));
            painter.drawText(bgRect.adjusted(14, 7, -14, -7), Qt::AlignCenter | Qt::TextWordWrap, m_subtitle);
        }
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && onDoubleClick) {
            onDoubleClick();
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

private:
    void flushLatestFrame() {
        m_flushQueued.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(m_slotMutex);
            if (!m_pendingFrame.isNull()) {
                m_frame = std::move(m_pendingFrame);
            }
            m_subtitle = m_pendingSubtitle;
            m_audioOnly = false;
        }
        update();
    }

    std::mutex m_slotMutex;
    QImage m_pendingFrame;
    QString m_pendingSubtitle;
    std::atomic<bool> m_flushQueued{false};

    QImage m_frame;
    QString m_subtitle;
    QString m_audioTitle;
    QString m_placeholder;
    bool m_audioOnly = false;
};

// 全屏底部半透明渐变悬浮控制条（仅全屏时显示，2.5s 无操作自动淡出隐藏）
class FullscreenOverlayBar : public QWidget {
public:
    explicit FullscreenOverlayBar(QWidget* parent = nullptr) : QWidget(parent) {
        setAttribute(Qt::WA_TranslucentBackground, true);
        setMouseTracking(true);
        setFixedHeight(86);

        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(24, 12, 24, 12);
        root->setSpacing(6);

        auto* seekRow = new QHBoxLayout();
        seekRow->setSpacing(10);
        timeCurrent = new QLabel(QStringLiteral("00:00"), this);
        timeCurrent->setStyleSheet(QStringLiteral(
            "color: #F1F5F9; font-family: Consolas, monospace; font-size: 12px; min-width: 44px;"));
        seekSlider = new ClickableSeekSlider(this);
        seekSlider->setRange(0, 0);
        timeTotal = new QLabel(QStringLiteral("00:00"), this);
        timeTotal->setStyleSheet(QStringLiteral(
            "color: #CBD5E1; font-family: Consolas, monospace; font-size: 12px; min-width: 44px;"));
        seekRow->addWidget(timeCurrent);
        seekRow->addWidget(seekSlider, 1);
        seekRow->addWidget(timeTotal);
        root->addLayout(seekRow);

        auto* ctrlRow = new QHBoxLayout();
        ctrlRow->setSpacing(8);

        playPauseBtn = new QPushButton(this);
        playPauseBtn->setObjectName(QStringLiteral("primaryButton"));
        playPauseBtn->setFixedSize(36, 30);
        playPauseBtn->setIcon(makeTransportIcon(TransportIconKind::Play));
        playPauseBtn->setIconSize(QSize(18, 18));
        playPauseBtn->setToolTip(QStringLiteral("播放 / 暂停 (Space)"));
        playPauseBtn->setCursor(Qt::PointingHandCursor);

        rewindBtn = new QPushButton(this);
        rewindBtn->setFixedSize(32, 30);
        rewindBtn->setIcon(makeTransportIcon(TransportIconKind::Rewind5));
        rewindBtn->setIconSize(QSize(17, 17));
        rewindBtn->setToolTip(QStringLiteral("快退 5 秒 (Left)"));
        rewindBtn->setCursor(Qt::PointingHandCursor);

        forwardBtn = new QPushButton(this);
        forwardBtn->setFixedSize(32, 30);
        forwardBtn->setIcon(makeTransportIcon(TransportIconKind::Forward5));
        forwardBtn->setIconSize(QSize(17, 17));
        forwardBtn->setToolTip(QStringLiteral("快进 5 秒 (Right)"));
        forwardBtn->setCursor(Qt::PointingHandCursor);

        muteBtn = new QPushButton(this);
        muteBtn->setFixedSize(32, 30);
        muteBtn->setIcon(makeTransportIcon(TransportIconKind::VolumeOn));
        muteBtn->setIconSize(QSize(18, 18));
        muteBtn->setToolTip(QStringLiteral("静音 / 取消静音"));
        muteBtn->setCursor(Qt::PointingHandCursor);

        volumeSlider = new QSlider(Qt::Horizontal, this);
        volumeSlider->setRange(0, 100);
        volumeSlider->setValue(80);
        volumeSlider->setFixedWidth(100);

        rateCombo = new DropdownComboBox(this);
        rateCombo->addItem(QStringLiteral("0.5x"), 0.5);
        rateCombo->addItem(QStringLiteral("0.75x"), 0.75);
        rateCombo->addItem(QStringLiteral("1.0x"), 1.0);
        rateCombo->addItem(QStringLiteral("1.25x"), 1.25);
        rateCombo->addItem(QStringLiteral("1.5x"), 1.5);
        rateCombo->addItem(QStringLiteral("2.0x"), 2.0);
        rateCombo->setCurrentIndex(2);
        rateCombo->setFixedWidth(96);

        exitFsBtn = new QPushButton(QStringLiteral("退出全屏"), this);
        exitFsBtn->setIcon(makeTransportIcon(TransportIconKind::FullscreenExit));
        exitFsBtn->setIconSize(QSize(16, 16));
        exitFsBtn->setFixedHeight(30);
        exitFsBtn->setToolTip(QStringLiteral("退出全屏 (Esc)"));
        exitFsBtn->setCursor(Qt::PointingHandCursor);

        ctrlRow->addWidget(playPauseBtn);
        ctrlRow->addWidget(rewindBtn);
        ctrlRow->addWidget(forwardBtn);
        ctrlRow->addSpacing(6);
        ctrlRow->addWidget(muteBtn);
        ctrlRow->addWidget(volumeSlider);
        ctrlRow->addSpacing(8);
        ctrlRow->addWidget(rateCombo);
        ctrlRow->addStretch(1);
        ctrlRow->addWidget(exitFsBtn);
        root->addLayout(ctrlRow);
    }

    ClickableSeekSlider* seekSlider = nullptr;
    QLabel* timeCurrent = nullptr;
    QLabel* timeTotal = nullptr;
    QPushButton* playPauseBtn = nullptr;
    QPushButton* rewindBtn = nullptr;
    QPushButton* forwardBtn = nullptr;
    QPushButton* muteBtn = nullptr;
    QSlider* volumeSlider = nullptr;
    QComboBox* rateCombo = nullptr;
    QPushButton* exitFsBtn = nullptr;

protected:
    void paintEvent(QPaintEvent* event) override {
        Q_UNUSED(event);
        QPainter p(this);
        QLinearGradient grad(0, 0, 0, height());
        grad.setColorAt(0.0, QColor(8, 12, 20, 0));
        grad.setColorAt(0.28, QColor(10, 14, 24, 188));
        grad.setColorAt(1.0, QColor(8, 12, 20, 238));
        p.fillRect(rect(), grad);
    }
};

// 播放器舞台容器：统一承载 VideoSurfaceWidget 与全屏悬浮条，支持 2.5s 自动隐藏与全屏快捷键
class PlayerStageWidget : public QWidget {
public:
    explicit PlayerStageWidget(QWidget* parent = nullptr) : QWidget(parent) {
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setStyleSheet(QStringLiteral(
            "QPushButton { background-color: rgba(34, 42, 56, 210); color: #E7EDF7;"
            " border: 1px solid rgba(74, 88, 112, 190); border-radius: 5px; padding: 3px 9px; font-size: 12px; }"
            "QPushButton:hover { background-color: rgba(52, 64, 86, 235); }"
            "QPushButton#primaryButton { background-color: #2F6FDE; border-color: #3B82F6; color: #FFFFFF; }"
            "QPushButton#primaryButton:hover { background-color: #3B82F6; }"
            "QComboBox { background-color: rgba(21, 26, 36, 230); color: #E7EDF7;"
            " border: 1px solid #3B475C; border-radius: 5px; padding: 3px 8px; min-height: 22px; }"
            "QComboBox QAbstractItemView { background-color: #181D26; color: #E2E8F0;"
            " selection-background-color: #274B87; selection-color: #FFFFFF; }"
            "QSlider::groove:horizontal { height: 5px; background: rgba(255, 255, 255, 60); border-radius: 2px; }"
            "QSlider::sub-page:horizontal { background: #3B82F6; border-radius: 2px; }"
            "QSlider::handle:horizontal { background: #FFFFFF; width: 12px; margin: -4px 0; border-radius: 6px; }"));

        surface = new VideoSurfaceWidget(this);
        overlay = new FullscreenOverlayBar(this);
        overlay->hide();

        // 全屏右上角圆形半透明 × 按钮：与底部悬浮条同步 2.5s 自动隐藏，点击退出全屏并暂停视频
        closePauseBtn = new QPushButton(this);
        closePauseBtn->setObjectName(QStringLiteral("fsClosePauseBtn"));
        closePauseBtn->setAccessibleName(QStringLiteral("退出全屏并暂停"));
        closePauseBtn->setToolTip(QStringLiteral("退出全屏并暂停"));
        closePauseBtn->setIcon(makeTransportIcon(TransportIconKind::CloseCross, QColor(0xFF, 0xFF, 0xFF)));
        closePauseBtn->setIconSize(QSize(18, 18));
        closePauseBtn->setFixedSize(36, 36);
        closePauseBtn->setCursor(Qt::PointingHandCursor);
        closePauseBtn->setStyleSheet(QStringLiteral(
            "QPushButton#fsClosePauseBtn { background-color: rgba(18, 23, 34, 210); border: 1px solid rgba(255,255,255,55);"
            " border-radius: 18px; padding: 0px; }"
            "QPushButton#fsClosePauseBtn:hover { background-color: rgba(239, 68, 68, 235); border-color: #F87171; }"));
        closePauseBtn->hide();

        surface->installEventFilter(this);
        overlay->installEventFilter(this);
        closePauseBtn->installEventFilter(this);

        m_hideTimer = new QTimer(this);
        m_hideTimer->setSingleShot(true);
        m_hideTimer->setInterval(2500);
        connect(m_hideTimer, &QTimer::timeout, this, [this]() {
            if (!isFullScreen()) {
                return;
            }
            const QPoint localCursor = mapFromGlobal(QCursor::pos());
            if ((overlay->isVisible() && overlay->geometry().contains(localCursor)) ||
                (closePauseBtn->isVisible() && closePauseBtn->geometry().contains(localCursor))) {
                m_hideTimer->start();
                return;
            }
            overlay->hide();
            closePauseBtn->hide();
            surface->setCursor(Qt::BlankCursor);
        });
    }

    void revealOverlayInFullscreen() {
        if (!isFullScreen()) {
            return;
        }
        surface->unsetCursor();
        overlay->raise();
        overlay->show();
        closePauseBtn->raise();
        closePauseBtn->show();
        m_hideTimer->start();
    }

    void resetOverlayForWindowed() {
        m_hideTimer->stop();
        overlay->hide();
        closePauseBtn->hide();
        surface->unsetCursor();
    }

    VideoSurfaceWidget* surface = nullptr;
    FullscreenOverlayBar* overlay = nullptr;
    QPushButton* closePauseBtn = nullptr;
    std::function<void()> onEscapePressed;
    std::function<void()> onSpacePressed;
    std::function<void(std::int64_t)> onSeekStepPressed;

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        if (surface != nullptr) {
            surface->setGeometry(rect());
        }
        if (overlay != nullptr) {
            const int oh = overlay->height();
            overlay->setGeometry(0, std::max(0, height() - oh), width(), oh);
            overlay->raise();
        }
        if (closePauseBtn != nullptr) {
            closePauseBtn->move(std::max(12, width() - closePauseBtn->width() - 18), 18);
            closePauseBtn->raise();
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (isFullScreen()) {
            revealOverlayInFullscreen();
        }
        QWidget::mouseMoveEvent(event);
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (isFullScreen() &&
            (event->type() == QEvent::MouseMove || event->type() == QEvent::MouseButtonPress)) {
            revealOverlayInFullscreen();
        }
        if (isFullScreen() && event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            if (ke->key() == Qt::Key_Escape && onEscapePressed) {
                onEscapePressed();
                return true;
            }
            if (ke->key() == Qt::Key_Space && onSpacePressed) {
                onSpacePressed();
                return true;
            }
            if (ke->key() == Qt::Key_Left && onSeekStepPressed) {
                onSeekStepPressed(-5000);
                return true;
            }
            if (ke->key() == Qt::Key_Right && onSeekStepPressed) {
                onSeekStepPressed(5000);
                return true;
            }
        }
        return QWidget::eventFilter(watched, event);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape && onEscapePressed) {
            onEscapePressed();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Space && onSpacePressed) {
            onSpacePressed();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Left && onSeekStepPressed) {
            onSeekStepPressed(-5000);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Right && onSeekStepPressed) {
            onSeekStepPressed(5000);
            event->accept();
            return;
        }
        QWidget::keyPressEvent(event);
    }

private:
    QTimer* m_hideTimer = nullptr;
};

PlayerEditorDialog::PlayerEditorDialog(const QString& outputDirectory, const QString& initialFilePath,
                                       QWidget* parent)
    : QDialog(parent),
      m_outputDir(outputDirectory),
      m_player(std::make_unique<core::FFmpegPlayerEngine>()),
      m_subtitle(std::make_unique<core::SrtSubtitleParser>()) {
    setWindowTitle(QStringLiteral("WPSRecorder · 视频列表与后期剪辑工作台"));
    setObjectName(QStringLiteral("playerEditorDialog"));
    setAttribute(Qt::WA_StyledBackground, true);
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint);

    resize(1120, 740);
    setMinimumSize(900, 600);
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        resize(size().boundedTo(avail.size()));
        move(avail.x() + std::max(0, (avail.width() - width()) / 2),
             avail.y() + std::max(0, (avail.height() - height()) / 2));
    }

    buildUi();
    applyTheme();

    // 绑定多线程播放器回调（采用单槽丢旧保新，绝不积压主线程事件队列）
    m_player->setMaxVideoOutputSize(1280, 720);
    m_player->setVideoFrameCallback(
        [this](const std::uint8_t* bgra, int width, int height, int stride, std::int64_t ptsMs) {
            if (bgra == nullptr || width <= 0 || height <= 0 || m_videoSurface == nullptr) {
                return;
            }
            QImage copy(width, height, QImage::Format_ARGB32);
            const int copyBytes = std::min(stride, copy.bytesPerLine());
            for (int y = 0; y < height; ++y) {
                std::memcpy(copy.scanLine(y), bgra + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride),
                            static_cast<std::size_t>(copyBytes));
            }
            const QString sub = m_subtitle ? QString::fromStdString(m_subtitle->subtitleAtMs(ptsMs)) : QString();
            m_videoSurface->submitLatestFrame(std::move(copy), sub);
        });

    m_player->setStateCallback([this](core::PlayerState state, std::int64_t posMs, bool reachedEnd) {
        QMetaObject::invokeMethod(
            this,
            [this, state, posMs, reachedEnd]() {
                if (m_timeline != nullptr && !m_timeline->clips().empty()) {
                    const auto& clips = m_timeline->clips();
                    if (m_activeClipIndex < 0 || static_cast<std::size_t>(m_activeClipIndex) >= clips.size()) {
                        m_activeClipIndex = findFirstKeptClipIndex(clips);
                    }
                    if (m_activeClipIndex >= 0 && static_cast<std::size_t>(m_activeClipIndex) < clips.size()) {
                        const TimelineClip& active = clips[static_cast<std::size_t>(m_activeClipIndex)];
                        if (!m_seekingByUser) {
                            m_timeline->syncPlayheadForClip(m_activeClipIndex, posMs);
                        }
                        const std::int64_t dispTotal = m_timeline->displayTotalMs();
                        const std::int64_t dispPos = m_timeline->playheadMs();
                        if (!m_seekingByUser) {
                            const int maxSlider = static_cast<int>(std::min<std::int64_t>(dispTotal, 2000000000LL));
                            const int valSlider = static_cast<int>(std::clamp<std::int64_t>(dispPos, 0, maxSlider));
                            if (m_seekSlider != nullptr) {
                                const QSignalBlocker blk(m_seekSlider);
                                m_seekSlider->setRange(0, maxSlider);
                                m_seekSlider->setValue(valSlider);
                            }
                            if (m_fsOverlay != nullptr && m_fsOverlay->seekSlider != nullptr) {
                                const QSignalBlocker blk(m_fsOverlay->seekSlider);
                                m_fsOverlay->seekSlider->setRange(0, maxSlider);
                                m_fsOverlay->seekSlider->setValue(valSlider);
                            }
                        }
                        const QString clockStr = formatMmSs(dispPos);
                        const QString totalStr = formatMmSs(dispTotal);
                        if (m_timeCurrentLabel != nullptr) {
                            m_timeCurrentLabel->setText(clockStr);
                        }
                        if (m_timeTotalLabel != nullptr) {
                            m_timeTotalLabel->setText(totalStr);
                        }
                        if (m_fsOverlay != nullptr) {
                            m_fsOverlay->timeCurrent->setText(clockStr);
                            m_fsOverlay->timeTotal->setText(totalStr);
                        }

                        // WYSIWYG 轨道联动：播到当前保留片段尾端或文件尾，自动无缝跳过已剔除段并衔接下一保留段（支持跨文件）
                        if (!m_advancingClip && !m_seekingByUser &&
                            ((state == core::PlayerState::Playing && posMs >= active.outMs - 25) || reachedEnd)) {
                            m_advancingClip = true;
                            advancePlaybackToNextKeptClip();
                            m_advancingClip = false;
                            return;
                        }
                    }
                } else {
                    const int clampedVal = static_cast<int>(std::clamp<std::int64_t>(posMs, 0, m_durationMs));
                    if (!m_seekingByUser && m_seekSlider != nullptr) {
                        const QSignalBlocker blk(m_seekSlider);
                        m_seekSlider->setValue(clampedVal);
                    }
                    const QString clockStr = formatMmSs(posMs);
                    if (m_timeCurrentLabel != nullptr) {
                        m_timeCurrentLabel->setText(clockStr);
                    }
                }

                if (m_videoSurface != nullptr && m_subtitle != nullptr && m_player != nullptr &&
                    !m_player->mediaInfo().hasVideo) {
                    m_videoSurface->setSubtitleText(QString::fromStdString(m_subtitle->subtitleAtMs(posMs)));
                }
                const bool playing = (state == core::PlayerState::Playing);
                const QIcon icon = makeTransportIcon(playing ? TransportIconKind::Pause : TransportIconKind::Play);
                if (m_playPauseBtn != nullptr) {
                    m_playPauseBtn->setIcon(icon);
                }
                if (m_fsOverlay != nullptr && m_fsOverlay->playPauseBtn != nullptr) {
                    m_fsOverlay->playPauseBtn->setIcon(icon);
                }
                if (reachedEnd && m_statusLabel != nullptr && !m_editBusy) {
                    m_statusLabel->setText(QStringLiteral("播放结束"));
                }
            },
            Qt::QueuedConnection);
    });

    refreshVideoList(initialFilePath);
}

PlayerEditorDialog::~PlayerEditorDialog() {
    cleanupTtsPreview();
    cancelActiveEdit();
    joinEditThread();
    stopThumbWorker();
    if (m_player) {
        m_player->setVideoFrameCallback(nullptr);
        m_player->setStateCallback(nullptr);
        m_player->close();
    }
}

void PlayerEditorDialog::closeEvent(QCloseEvent* event) {
    cleanupTtsPreview();
    if (m_videoStage != nullptr && m_videoStage->isFullScreen()) {
        toggleFullscreen();
    }
    cancelActiveEdit();
    joinEditThread();
    stopThumbWorker();
    if (m_player) {
        m_player->close();
    }
    QDialog::closeEvent(event);
}

void PlayerEditorDialog::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape && m_videoStage != nullptr && m_videoStage->isFullScreen()) {
        toggleFullscreen();
        event->accept();
        return;
    }
    QWidget* fw = focusWidget();
    const bool editingText = (fw != nullptr) &&
                             (qobject_cast<QLineEdit*>(fw) != nullptr ||
                              qobject_cast<QPlainTextEdit*>(fw) != nullptr ||
                              qobject_cast<QAbstractSpinBox*>(fw) != nullptr ||
                              fw == m_subtitleTable);
    if (editingText) {
        QDialog::keyPressEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Space) {
        togglePlayPause();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Left) {
        seekRelativeMs(-5000);
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Right) {
        seekRelativeMs(5000);
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_S && event->modifiers() == Qt::NoModifier) {
        onSplitAtPlayhead();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Delete && focusWidget() != m_videoList) {
        onToggleExcludeSelected();
        event->accept();
        return;
    }
    QDialog::keyPressEvent(event);
}

void PlayerEditorDialog::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 10);
    root->setSpacing(10);

    auto* splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setChildrenCollapsible(false);

    // -------------------- 左侧：录制视频列表 --------------------
    auto* leftPanel = new QFrame(splitter);
    leftPanel->setObjectName(QStringLiteral("panelBox"));
    leftPanel->setMinimumWidth(238);
    leftPanel->setMaximumWidth(310);
    auto* leftLayout = new QVBoxLayout(leftPanel);
    leftLayout->setContentsMargins(10, 10, 10, 10);
    leftLayout->setSpacing(8);

    auto* listHeader = new QHBoxLayout();
    auto* listTitle = new QLabel(QStringLiteral("录制视频列表"), leftPanel);
    listTitle->setObjectName(QStringLiteral("sectionTitle"));
    m_listCountLabel = new QLabel(QStringLiteral("0 项"), leftPanel);
    m_listCountLabel->setObjectName(QStringLiteral("subtleLabel"));
    listHeader->addWidget(listTitle);
    listHeader->addStretch(1);
    listHeader->addWidget(m_listCountLabel);
    leftLayout->addLayout(listHeader);

    auto* listTools = new QHBoxLayout();
    listTools->setSpacing(4);
    auto* refreshBtn = new QPushButton(QStringLiteral("刷新"), leftPanel);
    auto* importBtn = new QPushButton(QStringLiteral("导入…"), leftPanel);
    auto* locateBtn = new QPushButton(QStringLiteral("定位"), leftPanel);
    auto* deleteBtn = new QPushButton(QStringLiteral("删除"), leftPanel);
    for (QPushButton* b : {refreshBtn, importBtn, locateBtn, deleteBtn}) {
        b->setCursor(Qt::PointingHandCursor);
        b->setFixedHeight(26);
        listTools->addWidget(b);
    }
    leftLayout->addLayout(listTools);

    m_videoList = new QListWidget(leftPanel);
    m_videoList->setObjectName(QStringLiteral("videoListWidget"));
    leftLayout->addWidget(m_videoList, 1);

    connect(refreshBtn, &QPushButton::clicked, this, [this]() { refreshVideoList(m_currentFilePath); });
    connect(importBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onImportExternalFile);
    connect(locateBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onLocateSelectedFile);
    connect(deleteBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onDeleteSelectedFile);
    connect(m_videoList, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0 || row == m_lastListRow) {
            return;
        }
        QListWidgetItem* item = m_videoList->item(row);
        if (item == nullptr) {
            return;
        }
        const QString path = item->data(Qt::UserRole).toString();
        if (path.isEmpty() || path.compare(m_currentFilePath, Qt::CaseInsensitive) == 0) {
            m_lastListRow = row;
            return;
        }
        if (m_timeline != nullptr && m_timeline->hasUnsavedEdits()) {
            const auto reply = QMessageBox::question(
                this, QStringLiteral("切换视频确认"),
                QStringLiteral("当前时间轴有未导出的剪辑编排，切换主视频将重置轨道（如需拼接请点行右侧「+」按钮）。是否继续切换？"));
            if (reply != QMessageBox::Yes) {
                const QSignalBlocker blk(m_videoList);
                if (m_lastListRow >= 0 && m_lastListRow < m_videoList->count()) {
                    m_videoList->setCurrentRow(m_lastListRow);
                }
                return;
            }
        }
        m_lastListRow = row;
        loadMediaFile(path, true);
    });

    // -------------------- 右侧：丝滑播放器 + 可视化非线性时间轴剪辑台 --------------------
    auto* rightPanel = new QWidget(splitter);
    auto* rightLayout = new QVBoxLayout(rightPanel);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(10);

    // 右上：内置多线程视频播放器
    auto* playerBox = new QFrame(rightPanel);
    playerBox->setObjectName(QStringLiteral("panelBox"));
    auto* playerLayout = new QVBoxLayout(playerBox);
    playerLayout->setContentsMargins(10, 10, 10, 10);
    playerLayout->setSpacing(8);

    m_videoContainer = new QWidget(playerBox);
    auto* surfaceLayout = new QVBoxLayout(m_videoContainer);
    surfaceLayout->setContentsMargins(0, 0, 0, 0);

    m_videoStage = new PlayerStageWidget(m_videoContainer);
    m_videoSurface = m_videoStage->surface;
    m_fsOverlay = m_videoStage->overlay;
    m_videoSurface->onDoubleClick = [this]() { toggleFullscreen(); };
    m_videoStage->onEscapePressed = [this]() {
        if (m_videoStage->isFullScreen()) {
            toggleFullscreen();
        }
    };
    m_videoStage->onSpacePressed = [this]() { togglePlayPause(); };
    m_videoStage->onSeekStepPressed = [this](std::int64_t deltaMs) { seekRelativeMs(deltaMs); };

    surfaceLayout->addWidget(m_videoStage);
    playerLayout->addWidget(m_videoContainer, 1);

    // 毫秒级可直点进度条 + 悬停时间气泡
    auto* seekRow = new QHBoxLayout();
    seekRow->setSpacing(8);
    m_timeCurrentLabel = new QLabel(QStringLiteral("00:00"), playerBox);
    m_timeCurrentLabel->setObjectName(QStringLiteral("monoTime"));
    m_seekSlider = new ClickableSeekSlider(playerBox);
    m_seekSlider->setRange(0, 0);
    m_timeTotalLabel = new QLabel(QStringLiteral("00:00"), playerBox);
    m_timeTotalLabel->setObjectName(QStringLiteral("monoTime"));
    seekRow->addWidget(m_timeCurrentLabel);
    seekRow->addWidget(m_seekSlider, 1);
    seekRow->addWidget(m_timeTotalLabel);
    playerLayout->addLayout(seekRow);

    // 矢量图标播放控制栏
    auto* ctrlRow = new QHBoxLayout();
    ctrlRow->setSpacing(6);

    m_playPauseBtn = new QPushButton(playerBox);
    m_playPauseBtn->setObjectName(QStringLiteral("primaryButton"));
    m_playPauseBtn->setAccessibleName(QStringLiteral("播放/暂停"));
    m_playPauseBtn->setToolTip(QStringLiteral("播放 / 暂停 (Space)"));
    m_playPauseBtn->setIcon(makeTransportIcon(TransportIconKind::Play));
    m_playPauseBtn->setIconSize(QSize(18, 18));
    m_playPauseBtn->setFixedSize(40, 30);
    m_playPauseBtn->setCursor(Qt::PointingHandCursor);

    m_rewindBtn = new QPushButton(playerBox);
    m_rewindBtn->setAccessibleName(QStringLiteral("快退 5 秒"));
    m_rewindBtn->setToolTip(QStringLiteral("快退 5 秒 (Left)"));
    m_rewindBtn->setIcon(makeTransportIcon(TransportIconKind::Rewind5));
    m_rewindBtn->setIconSize(QSize(16, 16));
    m_rewindBtn->setFixedSize(32, 30);
    m_rewindBtn->setCursor(Qt::PointingHandCursor);

    m_forwardBtn = new QPushButton(playerBox);
    m_forwardBtn->setAccessibleName(QStringLiteral("快进 5 秒"));
    m_forwardBtn->setToolTip(QStringLiteral("快进 5 秒 (Right)"));
    m_forwardBtn->setIcon(makeTransportIcon(TransportIconKind::Forward5));
    m_forwardBtn->setIconSize(QSize(16, 16));
    m_forwardBtn->setFixedSize(32, 30);
    m_forwardBtn->setCursor(Qt::PointingHandCursor);

    m_muteBtn = new QPushButton(playerBox);
    m_muteBtn->setAccessibleName(QStringLiteral("静音/音量"));
    m_muteBtn->setToolTip(QStringLiteral("静音 / 取消静音"));
    m_muteBtn->setIcon(makeTransportIcon(TransportIconKind::VolumeOn));
    m_muteBtn->setIconSize(QSize(18, 18));
    m_muteBtn->setFixedSize(32, 30);
    m_muteBtn->setCursor(Qt::PointingHandCursor);

    m_volumeSlider = new QSlider(Qt::Horizontal, playerBox);
    m_volumeSlider->setRange(0, 100);
    m_volumeSlider->setValue(80);
    m_volumeSlider->setFixedWidth(96);

    auto* rateLabel = new QLabel(QStringLiteral("倍速"), playerBox);
    rateLabel->setObjectName(QStringLiteral("subtleLabel"));
    m_rateCombo = new DropdownComboBox(playerBox);
    m_rateCombo->addItem(QStringLiteral("0.5x"), 0.5);
    m_rateCombo->addItem(QStringLiteral("0.75x"), 0.75);
    m_rateCombo->addItem(QStringLiteral("1.0x"), 1.0);
    m_rateCombo->addItem(QStringLiteral("1.25x"), 1.25);
    m_rateCombo->addItem(QStringLiteral("1.5x"), 1.5);
    m_rateCombo->addItem(QStringLiteral("2.0x"), 2.0);
    m_rateCombo->setCurrentIndex(2);
    m_rateCombo->setFixedWidth(96);  // 彻底杜绝 1.0x 文本被右箭头裁切

    m_srtBtn = new QPushButton(QStringLiteral("字幕"), playerBox);
    m_srtBtn->setIcon(makeTransportIcon(TransportIconKind::SubtitleCc));
    m_srtBtn->setIconSize(QSize(16, 16));
    m_srtBtn->setFixedHeight(30);
    m_srtBtn->setToolTip(QStringLiteral("加载本地 .srt 外挂字幕"));
    m_srtBtn->setCursor(Qt::PointingHandCursor);

    m_fullscreenBtn = new QPushButton(QStringLiteral("全屏"), playerBox);
    m_fullscreenBtn->setObjectName(QStringLiteral("fullscreenBtn"));
    m_fullscreenBtn->setIcon(makeTransportIcon(TransportIconKind::FullscreenEnter));
    m_fullscreenBtn->setIconSize(QSize(16, 16));
    m_fullscreenBtn->setFixedHeight(30);
    m_fullscreenBtn->setToolTip(QStringLiteral("全屏播放（双击画面或 Esc 退出）"));
    m_fullscreenBtn->setCursor(Qt::PointingHandCursor);

    ctrlRow->addWidget(m_playPauseBtn);
    ctrlRow->addWidget(m_rewindBtn);
    ctrlRow->addWidget(m_forwardBtn);
    ctrlRow->addSpacing(6);
    ctrlRow->addWidget(m_muteBtn);
    ctrlRow->addWidget(m_volumeSlider);
    ctrlRow->addSpacing(6);
    ctrlRow->addWidget(rateLabel);
    ctrlRow->addWidget(m_rateCombo);
    ctrlRow->addStretch(1);
    ctrlRow->addWidget(m_srtBtn);
    ctrlRow->addWidget(m_fullscreenBtn);
    playerLayout->addLayout(ctrlRow);

    // 绑定窗口态 + 全屏悬浮态共用进度条/控制条事件（严格按时间轴坐标映射，所见即所得）
    const auto bindSeekSlider = [this](ClickableSeekSlider* slider) {
        slider->onSeekPressed = [this](int val) {
            m_seekingByUser = true;
            seekTimelineToVisualMs(val);
        };
        slider->onSeekMoved = [this](int val) { seekTimelineToVisualMs(val); };
        slider->onSeekReleased = [this](int val) {
            m_seekingByUser = false;
            seekTimelineToVisualMs(val);
        };
    };
    bindSeekSlider(m_seekSlider);
    bindSeekSlider(m_fsOverlay->seekSlider);

    connect(m_playPauseBtn, &QPushButton::clicked, this, &PlayerEditorDialog::togglePlayPause);
    connect(m_fsOverlay->playPauseBtn, &QPushButton::clicked, this, &PlayerEditorDialog::togglePlayPause);
    connect(m_videoStage->closePauseBtn, &QPushButton::clicked, this, &PlayerEditorDialog::closeFullscreenAndPause);
    connect(m_rewindBtn, &QPushButton::clicked, this, [this]() { seekRelativeMs(-5000); });
    connect(m_fsOverlay->rewindBtn, &QPushButton::clicked, this, [this]() { seekRelativeMs(-5000); });
    connect(m_forwardBtn, &QPushButton::clicked, this, [this]() { seekRelativeMs(5000); });
    connect(m_fsOverlay->forwardBtn, &QPushButton::clicked, this, [this]() { seekRelativeMs(5000); });

    const auto onMuteToggle = [this]() {
        m_muted = !m_muted;
        if (m_muted) {
            if (m_volumeSlider->value() > 0) {
                m_lastNonZeroVolume = m_volumeSlider->value();
            }
            syncVolumeControls(0);
        } else {
            syncVolumeControls(std::max(10, m_lastNonZeroVolume));
        }
    };
    connect(m_muteBtn, &QPushButton::clicked, this, onMuteToggle);
    connect(m_fsOverlay->muteBtn, &QPushButton::clicked, this, onMuteToggle);
    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int v) { syncVolumeControls(v); });
    connect(m_fsOverlay->volumeSlider, &QSlider::valueChanged, this, [this](int v) { syncVolumeControls(v); });
    connect(m_rateCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int idx) { syncRateControls(idx); });
    connect(m_fsOverlay->rateCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int idx) { syncRateControls(idx); });
    connect(m_srtBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onLoadSubtitleClicked);
    connect(m_fullscreenBtn, &QPushButton::clicked, this, &PlayerEditorDialog::toggleFullscreen);
    connect(m_fsOverlay->exitFsBtn, &QPushButton::clicked, this, &PlayerEditorDialog::toggleFullscreen);

    rightLayout->addWidget(playerBox, 3);

    // -------------------- 右下：紧凑多标签创作区（默认时间轴剪辑 + 字幕编辑与烧录） --------------------
    m_bottomTabs = new QTabWidget(rightPanel);
    m_bottomTabs->setObjectName(QStringLiteral("bottomToolTabs"));
    m_bottomTabs->setDocumentMode(true);

    // Tab 0：可视化非线性时间轴剪辑台
    auto* nleBox = new QWidget(m_bottomTabs);
    auto* nleLayout = new QVBoxLayout(nleBox);
    nleLayout->setContentsMargins(10, 8, 10, 8);
    nleLayout->setSpacing(6);

    auto* nleToolbar = new QHBoxLayout();
    nleToolbar->setSpacing(6);

    m_splitClipBtn = new QPushButton(QStringLiteral("✂ 拆分 (S)"), nleBox);
    m_splitClipBtn->setToolTip(QStringLiteral("在红色播放游标处将当前片段一分为二"));
    m_excludeClipBtn = new QPushButton(QStringLiteral("剔除片段 (Del)"), nleBox);
    m_excludeClipBtn->setToolTip(QStringLiteral("标记/取消剔除当前选中片段（支持快速去中段）"));
    m_appendMenuBtn = new QPushButton(QStringLiteral("+ 追加视频…"), nleBox);
    m_appendMenuBtn->setToolTip(QStringLiteral("从输出目录或本地外部选择任意视频追加到当前时间轴末尾（不切换当前轨道）"));
    m_moveLeftBtn = new QPushButton(QStringLiteral("◀"), nleBox);
    m_moveLeftBtn->setFixedWidth(28);
    m_moveLeftBtn->setToolTip(QStringLiteral("将选中片段向左调整顺序"));
    m_moveRightBtn = new QPushButton(QStringLiteral("▶"), nleBox);
    m_moveRightBtn->setFixedWidth(28);
    m_moveRightBtn->setToolTip(QStringLiteral("将选中片段向右调整顺序"));
    m_resetTimelineBtn = new QPushButton(QStringLiteral("重置"), nleBox);
    m_resetTimelineBtn->setToolTip(QStringLiteral("恢复为当前视频完整单片段"));

    m_exportModeCombo = new DropdownComboBox(nleBox);
    m_exportModeCombo->addItem(QStringLiteral("精准切点（无重合）"), false);
    m_exportModeCombo->addItem(QStringLiteral("极速无损（关键帧）"), true);
    m_exportModeCombo->setCurrentIndex(0);
    m_exportModeCombo->setFixedWidth(172);
    m_exportModeCombo->setToolTip(QStringLiteral("默认精准切点：严格按 [startMs, endMs) 切分零重合；极速无损：关键帧流拷贝秒导出"));

    m_exportPartsBtn = new QPushButton(QStringLiteral("导出各段"), nleBox);
    m_exportPartsBtn->setToolTip(QStringLiteral("将时间轴所有保留片段分别导出为独立文件"));
    m_exportTimelineBtn = new QPushButton(QStringLiteral("导出成片"), nleBox);
    m_exportTimelineBtn->setObjectName(QStringLiteral("primaryButton"));
    m_exportTimelineBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: #2F6FDE; border: 1px solid #3B82F6; border-radius: 5px; padding: 4px 14px; color: #FFFFFF; font-weight: 600; }"
        "QPushButton:hover { background-color: #3B82F6; }"
        "QPushButton:disabled { background-color: #1F242E; border-color: #2A3140; color: #6E7A8D; }"));
    m_exportTimelineBtn->setToolTip(QStringLiteral("将时间轴所有保留片段按顺序拼接导出为一个完整视频"));

    for (QPushButton* b : {m_splitClipBtn, m_excludeClipBtn, m_appendMenuBtn, m_moveLeftBtn, m_moveRightBtn,
                           m_resetTimelineBtn, m_exportPartsBtn, m_exportTimelineBtn}) {
        b->setCursor(Qt::PointingHandCursor);
        b->setFixedHeight(28);
    }

    nleToolbar->addWidget(m_splitClipBtn);
    nleToolbar->addWidget(m_excludeClipBtn);
    nleToolbar->addWidget(m_appendMenuBtn);
    nleToolbar->addWidget(m_moveLeftBtn);
    nleToolbar->addWidget(m_moveRightBtn);
    nleToolbar->addWidget(m_resetTimelineBtn);
    nleToolbar->addStretch(1);
    nleToolbar->addWidget(m_exportModeCombo);
    nleToolbar->addWidget(m_exportPartsBtn);
    nleToolbar->addWidget(m_exportTimelineBtn);
    nleLayout->addLayout(nleToolbar);

    m_timeline = new TimelineEditorWidget(nleBox);
    nleLayout->addWidget(m_timeline);

    m_timelineSummaryLabel = new QLabel(QStringLiteral("保留片段：0 / 0 段 · 预计成片时长：00:00.0"), nleBox);
    m_timelineSummaryLabel->setObjectName(QStringLiteral("subtleLabel"));
    nleLayout->addWidget(m_timelineSummaryLabel);

    connect(m_splitClipBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onSplitAtPlayhead);
    connect(m_excludeClipBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onToggleExcludeSelected);
    connect(m_appendMenuBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onShowAppendMenu);
    connect(m_moveLeftBtn, &QPushButton::clicked, this, [this]() {
        if (m_timeline != nullptr && m_timeline->moveSelectedClip(-1)) {
            updateTimelineSummary();
            updateTransportUi();
            if (m_player && m_player->state() == core::PlayerState::Playing) {
                const int sel = m_timeline->selectedClipIndex();
                if (sel >= 0 && static_cast<std::size_t>(sel) < m_timeline->clips().size()) {
                    ensurePlayerLoadedForClip(sel, m_timeline->clips()[static_cast<std::size_t>(sel)].inMs, true);
                }
            }
        }
    });
    connect(m_moveRightBtn, &QPushButton::clicked, this, [this]() {
        if (m_timeline != nullptr && m_timeline->moveSelectedClip(1)) {
            updateTimelineSummary();
            updateTransportUi();
            if (m_player && m_player->state() == core::PlayerState::Playing) {
                const int sel = m_timeline->selectedClipIndex();
                if (sel >= 0 && static_cast<std::size_t>(sel) < m_timeline->clips().size()) {
                    ensurePlayerLoadedForClip(sel, m_timeline->clips()[static_cast<std::size_t>(sel)].inMs, true);
                }
            }
        }
    });
    connect(m_resetTimelineBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onResetTimeline);
    connect(m_exportPartsBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onExportTimelineParts);
    connect(m_exportTimelineBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onExportTimelineMerged);

    connect(m_timeline, &TimelineEditorWidget::clipsChanged, this, [this]() {
        updateTimelineSummary();
        updateTransportUi();
    });
    connect(m_timeline, &TimelineEditorWidget::clipSelected, this, [this](int) { updateTimelineSummary(); });
    connect(m_timeline, &TimelineEditorWidget::playheadScrubbed, this,
            [this](int clipIndex, qint64 sourceMs, qint64 visualMs) {
                const auto& clips = m_timeline->clips();
                if (clipIndex < 0 || static_cast<std::size_t>(clipIndex) >= clips.size()) {
                    return;
                }
                const bool wasPlaying = m_player && (m_player->state() == core::PlayerState::Playing);
                const QString clipFile = fromWide(clips[static_cast<std::size_t>(clipIndex)].filePath);
                m_activeClipIndex = clipIndex;
                m_timeline->setActivePlaybackClip(clipIndex);
                if (!clipFile.isEmpty() && clipFile.compare(m_currentFilePath, Qt::CaseInsensitive) != 0) {
                    ensurePlayerLoadedForClip(clipIndex, sourceMs, wasPlaying);
                } else {
                    if (m_player && m_player->isOpen()) {
                        m_player->seekMs(sourceMs);
                    }
                    const std::int64_t totalVis = m_timeline->displayTotalMs();
                    const int maxSlider = static_cast<int>(std::min<std::int64_t>(totalVis, 2000000000LL));
                    const int curSlider = static_cast<int>(std::clamp<std::int64_t>(visualMs, 0, maxSlider));
                    if (m_seekSlider != nullptr) {
                        const QSignalBlocker blk(m_seekSlider);
                        m_seekSlider->setRange(0, maxSlider);
                        m_seekSlider->setValue(curSlider);
                    }
                    if (m_fsOverlay != nullptr && m_fsOverlay->seekSlider != nullptr) {
                        const QSignalBlocker blk(m_fsOverlay->seekSlider);
                        m_fsOverlay->seekSlider->setRange(0, maxSlider);
                        m_fsOverlay->seekSlider->setValue(curSlider);
                    }
                    const QString clockStr = formatMmSs(visualMs);
                    if (m_timeCurrentLabel != nullptr) {
                        m_timeCurrentLabel->setText(clockStr);
                    }
                    if (m_fsOverlay != nullptr) {
                        m_fsOverlay->timeCurrent->setText(clockStr);
                    }
                }
            });

    m_bottomTabs->addTab(nleBox, QStringLiteral("时间轴剪辑"));

    // Tab 1：SRT 字幕可视化编辑与硬字幕烧录
    auto* subTab = new QWidget(m_bottomTabs);
    auto* subLayout = new QVBoxLayout(subTab);
    subLayout->setContentsMargins(10, 8, 10, 8);
    subLayout->setSpacing(6);

    auto* subToolbar = new QHBoxLayout();
    subToolbar->setSpacing(6);
    m_subImportBtn = new QPushButton(QStringLiteral("导入 .srt"), subTab);
    m_subAddBtn = new QPushButton(QStringLiteral("+ 新增条目"), subTab);
    m_subPickStartBtn = new QPushButton(QStringLiteral("取当前开始"), subTab);
    m_subPickEndBtn = new QPushButton(QStringLiteral("取当前结束"), subTab);
    m_subDeleteBtn = new QPushButton(QStringLiteral("删除选中"), subTab);
    m_subSaveBtn = new QPushButton(QStringLiteral("保存 .srt"), subTab);
    m_burnHardSubBtn = new QPushButton(QStringLiteral("烧录硬字幕并导出视频"), subTab);
    m_burnHardSubBtn->setObjectName(QStringLiteral("primaryButton"));
    m_burnHardSubBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: #2F6FDE; border: 1px solid #3B82F6; border-radius: 5px; padding: 4px 14px; color: #FFFFFF; font-weight: 600; }"
        "QPushButton:hover { background-color: #3B82F6; }"
        "QPushButton:disabled { background-color: #1F242E; border-color: #2A3140; color: #6E7A8D; }"));
    m_burnHardSubBtn->setToolTip(QStringLiteral("将当前字幕条目永久烧录进视频画面，原音频无损直拷并导出 MP4"));

    for (QPushButton* b : {m_subImportBtn, m_subAddBtn, m_subPickStartBtn, m_subPickEndBtn, m_subDeleteBtn,
                           m_subSaveBtn, m_burnHardSubBtn}) {
        b->setCursor(Qt::PointingHandCursor);
        b->setFixedHeight(28);
    }

    subToolbar->addWidget(m_subImportBtn);
    subToolbar->addWidget(m_subAddBtn);
    subToolbar->addWidget(m_subPickStartBtn);
    subToolbar->addWidget(m_subPickEndBtn);
    subToolbar->addWidget(m_subDeleteBtn);
    subToolbar->addWidget(m_subSaveBtn);
    subToolbar->addStretch(1);
    subToolbar->addWidget(m_burnHardSubBtn);
    subLayout->addLayout(subToolbar);

    m_subtitleTable = new QTableWidget(0, 4, subTab);
    m_subtitleTable->setHorizontalHeaderLabels(
        {QStringLiteral("#"), QStringLiteral("开始 (s)"), QStringLiteral("结束 (s)"), QStringLiteral("字幕内容（双击编辑，实时同步软字幕预览）")});
    m_subtitleTable->verticalHeader()->setVisible(false);
    m_subtitleTable->verticalHeader()->setDefaultSectionSize(26);
    m_subtitleTable->horizontalHeader()->setStretchLastSection(true);
    m_subtitleTable->setColumnWidth(0, 38);
    m_subtitleTable->setColumnWidth(1, 86);
    m_subtitleTable->setColumnWidth(2, 86);
    m_subtitleTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_subtitleTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_subtitleTable->setAlternatingRowColors(true);
    m_subtitleTable->setFixedHeight(124);
    subLayout->addWidget(m_subtitleTable);

    connect(m_subImportBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onLoadSubtitleClicked);
    connect(m_subAddBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onAddSubtitleCue);
    connect(m_subPickStartBtn, &QPushButton::clicked, this, [this]() { onPickSubtitleTime(true); });
    connect(m_subPickEndBtn, &QPushButton::clicked, this, [this]() { onPickSubtitleTime(false); });
    connect(m_subDeleteBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onDeleteSelectedSubtitleCue);
    connect(m_subSaveBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onSaveSubtitleFile);
    connect(m_burnHardSubBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onBurnHardSubtitles);
    connect(m_subtitleTable, &QTableWidget::itemChanged, this, [this](QTableWidgetItem*) {
        if (!m_updatingSubTable) {
            syncSubtitleTableToParser();
        }
    });
    connect(m_subtitleTable, &QTableWidget::cellClicked, this, [this](int row, int) {
        if (m_subtitleTable == nullptr || row < 0 || row >= m_subtitleTable->rowCount()) {
            return;
        }
        bool ok = false;
        const double startSec =
            m_subtitleTable->item(row, 1) != nullptr ? m_subtitleTable->item(row, 1)->text().toDouble(&ok) : 0.0;
        if (ok && m_player && m_player->isOpen()) {
            seekToMs(static_cast<std::int64_t>(std::max(0.0, startSec) * 1000.0) + 20);
        }
    });

    m_bottomTabs->addTab(subTab, QStringLiteral("字幕编辑与烧录"));

    // Tab 2：AI 配音 / 旁白（本机 Windows SAPI 5 离线合成 + FFmpeg amix 混音导出）
    auto* ttsTab = new QWidget(m_bottomTabs);
    auto* ttsLayout = new QVBoxLayout(ttsTab);
    ttsLayout->setContentsMargins(10, 8, 10, 8);
    ttsLayout->setSpacing(6);

    auto* ttsCtrlRow = new QHBoxLayout();
    ttsCtrlRow->setSpacing(5);

    auto* voiceLbl = new QLabel(QStringLiteral("音色"), ttsTab);
    voiceLbl->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsVoiceCombo = new DropdownComboBox(ttsTab);
    m_ttsVoiceCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_ttsVoiceCombo->setMinimumContentsLength(18);
    m_ttsVoiceCombo->setMinimumWidth(220);
    m_ttsVoiceCombo->setMaximumWidth(340);
    m_ttsVoiceCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_ttsVoiceCombo->addItem(QStringLiteral("进入页签自动探测本机语音…"), QString());

    auto* ttsRateLbl = new QLabel(QStringLiteral("语速"), ttsTab);
    ttsRateLbl->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsRateCombo = new DropdownComboBox(ttsTab);
    m_ttsRateCombo->addItem(QStringLiteral("0.7x"), -3);
    m_ttsRateCombo->addItem(QStringLiteral("0.85x"), -1);
    m_ttsRateCombo->addItem(QStringLiteral("1.0x"), 0);
    m_ttsRateCombo->addItem(QStringLiteral("1.2x"), 2);
    m_ttsRateCombo->addItem(QStringLiteral("1.4x"), 4);
    m_ttsRateCombo->setCurrentIndex(2);
    m_ttsRateCombo->setFixedWidth(78);

    auto* offsetLbl = new QLabel(QStringLiteral("插入点(s)"), ttsTab);
    offsetLbl->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsOffsetSpin = new QDoubleSpinBox(ttsTab);
    m_ttsOffsetSpin->setRange(0.0, 36000.0);
    m_ttsOffsetSpin->setDecimals(2);
    m_ttsOffsetSpin->setSingleStep(0.5);
    m_ttsOffsetSpin->setValue(0.0);
    m_ttsOffsetSpin->setFixedWidth(64);

    m_ttsPickTimeBtn = new QPushButton(QStringLiteral("取当前进度"), ttsTab);
    m_ttsPickTimeBtn->setFixedHeight(26);
    m_ttsPickTimeBtn->setCursor(Qt::PointingHandCursor);

    auto* origVolLbl = new QLabel(QStringLiteral("原声"), ttsTab);
    origVolLbl->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsOrigVolSlider = new QSlider(Qt::Horizontal, ttsTab);
    m_ttsOrigVolSlider->setRange(0, 100);
    m_ttsOrigVolSlider->setValue(60);
    m_ttsOrigVolSlider->setFixedWidth(52);
    m_ttsOrigVolLabel = new QLabel(QStringLiteral("60%"), ttsTab);
    m_ttsOrigVolLabel->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsOrigVolLabel->setFixedWidth(32);

    auto* narrVolLbl = new QLabel(QStringLiteral("旁白"), ttsTab);
    narrVolLbl->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsNarrVolSlider = new QSlider(Qt::Horizontal, ttsTab);
    m_ttsNarrVolSlider->setRange(0, 150);
    m_ttsNarrVolSlider->setValue(100);
    m_ttsNarrVolSlider->setFixedWidth(52);
    m_ttsNarrVolLabel = new QLabel(QStringLiteral("100%"), ttsTab);
    m_ttsNarrVolLabel->setObjectName(QStringLiteral("subtleLabel"));
    m_ttsNarrVolLabel->setFixedWidth(36);

    ttsCtrlRow->addWidget(voiceLbl);
    ttsCtrlRow->addWidget(m_ttsVoiceCombo, 1);
    ttsCtrlRow->addSpacing(4);
    ttsCtrlRow->addWidget(ttsRateLbl);
    ttsCtrlRow->addWidget(m_ttsRateCombo);
    ttsCtrlRow->addWidget(offsetLbl);
    ttsCtrlRow->addWidget(m_ttsOffsetSpin);
    ttsCtrlRow->addWidget(m_ttsPickTimeBtn);
    ttsCtrlRow->addSpacing(4);
    ttsCtrlRow->addWidget(origVolLbl);
    ttsCtrlRow->addWidget(m_ttsOrigVolSlider);
    ttsCtrlRow->addWidget(m_ttsOrigVolLabel);
    ttsCtrlRow->addWidget(narrVolLbl);
    ttsCtrlRow->addWidget(m_ttsNarrVolSlider);
    ttsCtrlRow->addWidget(m_ttsNarrVolLabel);
    ttsLayout->addLayout(ttsCtrlRow);

    auto* ttsBodyRow = new QHBoxLayout();
    ttsBodyRow->setSpacing(8);
    m_ttsScriptEdit = new QPlainTextEdit(ttsTab);
    m_ttsScriptEdit->setPlaceholderText(
        QStringLiteral("输入中英文旁白配音脚本文本，使用本机 Windows SAPI 5 离线合成配音并与原视频无损混音导出..."));
    m_ttsScriptEdit->setFixedHeight(96);

    auto* ttsActionCol = new QVBoxLayout();
    ttsActionCol->setSpacing(8);
    m_ttsPreviewBtn = new QPushButton(QStringLiteral("生成并试听旁白"), ttsTab);
    m_ttsPreviewBtn->setFixedHeight(32);
    m_ttsPreviewBtn->setMinimumWidth(164);
    m_ttsPreviewBtn->setCursor(Qt::PointingHandCursor);

    m_ttsMixExportBtn = new QPushButton(QStringLiteral("合成旁白并混音导出视频"), ttsTab);
    m_ttsMixExportBtn->setObjectName(QStringLiteral("primaryButton"));
    m_ttsMixExportBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: #2F6FDE; border: 1px solid #3B82F6; border-radius: 5px; padding: 4px 14px; color: #FFFFFF; font-weight: 600; }"
        "QPushButton:hover { background-color: #3B82F6; }"
        "QPushButton:disabled { background-color: #1F242E; border-color: #2A3140; color: #6E7A8D; }"));
    m_ttsMixExportBtn->setFixedHeight(34);
    m_ttsMixExportBtn->setMinimumWidth(164);
    m_ttsMixExportBtn->setCursor(Qt::PointingHandCursor);
    m_ttsMixExportBtn->setToolTip(QStringLiteral("视频流无损直拷，原声与旁白经 FFmpeg amix 混合为 AAC 音轨导出 MP4"));

    ttsActionCol->addWidget(m_ttsPreviewBtn);
    ttsActionCol->addWidget(m_ttsMixExportBtn);
    ttsActionCol->addStretch(1);

    ttsBodyRow->addWidget(m_ttsScriptEdit, 1);
    ttsBodyRow->addLayout(ttsActionCol);
    ttsLayout->addLayout(ttsBodyRow);

    connect(m_ttsOrigVolSlider, &QSlider::valueChanged, this, [this](int val) {
        if (m_ttsOrigVolLabel != nullptr) {
            m_ttsOrigVolLabel->setText(QStringLiteral("%1%").arg(val));
        }
    });
    connect(m_ttsNarrVolSlider, &QSlider::valueChanged, this, [this](int val) {
        if (m_ttsNarrVolLabel != nullptr) {
            m_ttsNarrVolLabel->setText(QStringLiteral("%1%").arg(val));
        }
    });
    connect(m_ttsPickTimeBtn, &QPushButton::clicked, this, [this]() {
        if (m_ttsOffsetSpin != nullptr && m_player) {
            const double sec = static_cast<double>(std::max<std::int64_t>(0, m_player->currentPositionMs())) / 1000.0;
            m_ttsOffsetSpin->setValue(sec);
        }
    });
    connect(m_ttsPreviewBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onTtsPreviewClicked);
    connect(m_ttsMixExportBtn, &QPushButton::clicked, this, &PlayerEditorDialog::onTtsMixExportClicked);

    m_bottomTabs->addTab(ttsTab, QStringLiteral("AI 配音 / 旁白"));
    // 严格按需延迟加载：仅当用户切到「AI 配音 / 旁白」页签时才首次触发 SAPI 5 音色枚举
    connect(m_bottomTabs, &QTabWidget::currentChanged, this, [this](int idx) {
        if (idx == 2 && !m_ttsVoicesLoaded) {
            loadTtsVoicesLazy();
        }
    });
    rightLayout->addWidget(m_bottomTabs, 0);

    splitter->addWidget(leftPanel);
    splitter->addWidget(rightPanel);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    root->addWidget(splitter, 1);

    // -------------------- 底部任务进度与快捷操作栏 --------------------
    auto* statusRow = new QHBoxLayout();
    statusRow->setSpacing(8);
    m_statusLabel = new QLabel(QStringLiteral("就绪"), this);
    m_statusLabel->setObjectName(QStringLiteral("subtleLabel"));
    m_progressBar = new QProgressBar(this);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    m_progressBar->setFixedWidth(160);
    m_progressBar->hide();
    m_cancelEditBtn = new QPushButton(QStringLiteral("取消"), this);
    m_cancelEditBtn->hide();
    m_playExportedBtn = new QPushButton(QStringLiteral("立即播放"), this);
    m_playExportedBtn->hide();
    m_locateExportedBtn = new QPushButton(QStringLiteral("定位文件"), this);
    m_locateExportedBtn->hide();

    statusRow->addWidget(m_statusLabel, 1);
    statusRow->addWidget(m_progressBar);
    statusRow->addWidget(m_cancelEditBtn);
    statusRow->addWidget(m_playExportedBtn);
    statusRow->addWidget(m_locateExportedBtn);
    root->addLayout(statusRow);

    connect(m_cancelEditBtn, &QPushButton::clicked, this, &PlayerEditorDialog::cancelActiveEdit);
    connect(m_playExportedBtn, &QPushButton::clicked, this, [this]() {
        if (!m_lastExportedFile.isEmpty() && QFileInfo::exists(m_lastExportedFile)) {
            refreshVideoList(m_lastExportedFile);
            loadMediaFile(m_lastExportedFile, true);
            if (m_player) {
                m_player->play();
            }
        }
    });
    connect(m_locateExportedBtn, &QPushButton::clicked, this, [this]() {
        if (!m_lastExportedFile.isEmpty() && QFileInfo::exists(m_lastExportedFile)) {
            QString hint;
            if (!revealFileInExplorer(m_lastExportedFile, &hint) && !hint.isEmpty() && m_statusLabel != nullptr) {
                m_statusLabel->setText(hint);
            }
        }
    });
}

void PlayerEditorDialog::applyTheme() {
    setStyleSheet(QStringLiteral(
        "QDialog { background-color: #1E222B; color: #E7EDF7; }"
        "QFrame#panelBox { background-color: #181C24; border: 1px solid #2A3140; border-radius: 8px; }"
        "QLabel { color: #E7EDF7; }"
        "QLabel#sectionTitle { color: #E7EDF7; font-size: 13px; font-weight: 600; }"
        "QLabel#subtleLabel { color: #AEB9C9; font-size: 12px; }"
        "QLabel#monoTime { color: #D7DEEA; font-family: Consolas, monospace; font-size: 12px; min-width: 44px; }"
        "QListWidget { background-color: #12161E; color: #E7EDF7; border: 1px solid #2A3140; border-radius: 6px;"
        " padding: 4px; outline: none; }"
        "QListWidget::item { padding: 6px 8px; border-radius: 4px; }"
        "QListWidget::item:hover { background-color: #212938; }"
        "QListWidget::item:selected { background-color: #274B87; color: #FFFFFF; }"
        "QPushButton { background-color: #262E3C; color: #E7EDF7; border: 1px solid #343F52;"
        " border-radius: 5px; padding: 3px 9px; font-size: 12px; }"
        "QPushButton:hover { background-color: #313C4E; }"
        "QPushButton:disabled { background-color: #1F242E; color: #6E7A8D; }"
        "QPushButton#primaryButton { background-color: #2F6FDE; border-color: #3B82F6; color: #FFFFFF; }"
        "QPushButton#primaryButton:hover { background-color: #3B82F6; }"
        "QComboBox { background-color: #151A22; color: #E7EDF7; border: 1px solid #2F3848;"
        " border-radius: 5px; padding: 3px 22px 3px 8px; min-height: 22px; }"
        "QComboBox::drop-down { subcontrol-origin: padding; subcontrol-position: top right; width: 22px;"
        " border: none; background: transparent; }"
        "QComboBox::down-arrow { width: 0px; height: 0px; border-left: 4px solid transparent;"
        " border-right: 4px solid transparent; border-top: 5px solid #9AA8BD; }"
        "QComboBox::down-arrow:on { border-top-color: #3B82F6; }"
        "QComboBox QAbstractItemView { background-color: #181D26; color: #E2E8F0;"
        " selection-background-color: #274B87; selection-color: #FFFFFF; }"
        "QSlider::groove:horizontal { height: 4px; background: #2A303C; border-radius: 2px; }"
        "QSlider::sub-page:horizontal { background: #3B82F6; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: #E7EDF7; width: 12px; margin: -4px 0; border-radius: 6px; }"
        "QProgressBar { background-color: #151A22; border: 1px solid #2A3140; border-radius: 4px;"
        " text-align: center; color: #E7EDF7; height: 18px; }"
        "QProgressBar::chunk { background-color: #3B82F6; border-radius: 3px; }"
        "QTabWidget#bottomToolTabs::pane { background-color: #181C24; border: 1px solid #2A3140; border-radius: 8px; top: -1px; }"
        "QTabWidget#bottomToolTabs QTabBar::tab { background-color: #141820; color: #9AA6BA; border: 1px solid #2A3140;"
        " border-bottom: none; border-top-left-radius: 6px; border-top-right-radius: 6px; padding: 5px 14px; margin-right: 3px; font-size: 12px; }"
        "QTabWidget#bottomToolTabs QTabBar::tab:selected { background-color: #181C24; color: #E7EDF7; font-weight: 600; border-color: #3B82F6; }"
        "QTabWidget#bottomToolTabs QTabBar::tab:hover:!selected { background-color: #1E2532; color: #D7DEEA; }"
        "QTableWidget { background-color: #12161E; alternate-background-color: #161B26; color: #E7EDF7;"
        " gridline-color: #252D3D; border: 1px solid #2A3140; border-radius: 6px; font-size: 12px; }"
        "QTableWidget::item:selected { background-color: #274B87; color: #FFFFFF; }"
        "QHeaderView::section { background-color: #1C222E; color: #AEB9C9; border: none; border-right: 1px solid #2A3140;"
        " border-bottom: 1px solid #2A3140; padding: 4px 6px; font-size: 11px; font-weight: 600; }"
        "QPlainTextEdit { background-color: #12161E; color: #E7EDF7; border: 1px solid #2A3140; border-radius: 6px;"
        " padding: 6px; font-size: 12px; }"
        "QDoubleSpinBox { background-color: #151A22; color: #E7EDF7; border: 1px solid #2F3848; border-radius: 5px;"
        " padding: 2px 6px; min-height: 22px; }"));
}

QString PlayerEditorDialog::formatMmSs(std::int64_t ms) {
    return formatClockMmSs(ms);
}

void PlayerEditorDialog::refreshVideoList(const QString& selectPath) {
    if (m_videoList == nullptr) {
        return;
    }
    const QSignalBlocker blocker(m_videoList);
    m_videoList->clear();

    QDir dir(m_outputDir);
    const QStringList filters = {QStringLiteral("*.mp4"), QStringLiteral("*.mov"), QStringLiteral("*.avi"),
                                 QStringLiteral("*.flv"), QStringLiteral("*.wav")};
    QFileInfoList entries = dir.entryInfoList(filters, QDir::Files | QDir::Readable, QDir::Time);

    int targetRow = -1;
    const QString canonicalSelect =
        selectPath.isEmpty() ? QString() : QDir::toNativeSeparators(QFileInfo(selectPath).absoluteFilePath());

    const auto addListRow = [&](const QString& absPath, const QString& titleLine, const QString& metaLine,
                                bool prepend) {
        auto* item = new QListWidgetItem();
        item->setData(Qt::UserRole, absPath);
        item->setToolTip(absPath);
        item->setSizeHint(QSize(0, 46));
        if (prepend) {
            m_videoList->insertItem(0, item);
        } else {
            m_videoList->addItem(item);
        }

        auto* rowWidget = new QWidget(m_videoList);
        rowWidget->setAttribute(Qt::WA_TranslucentBackground, true);
        auto* rowLayout = new QHBoxLayout(rowWidget);
        rowLayout->setContentsMargins(6, 4, 4, 4);
        rowLayout->setSpacing(6);

        auto* textCol = new QVBoxLayout();
        textCol->setContentsMargins(0, 0, 0, 0);
        textCol->setSpacing(1);
        auto* nameLbl = new QLabel(rowWidget);
        nameLbl->setStyleSheet(QStringLiteral("color: #E7EDF7; font-size: 12px; font-weight: 500;"));
        nameLbl->setTextFormat(Qt::PlainText);
        nameLbl->setText(nameLbl->fontMetrics().elidedText(titleLine, Qt::ElideMiddle, 174));
        nameLbl->setToolTip(titleLine);
        auto* metaLbl = new QLabel(metaLine, rowWidget);
        metaLbl->setStyleSheet(QStringLiteral("color: #94A3B8; font-size: 11px;"));
        metaLbl->setTextFormat(Qt::PlainText);
        textCol->addWidget(nameLbl);
        textCol->addWidget(metaLbl);

        auto* appendBtn = new QPushButton(QStringLiteral("+"), rowWidget);
        appendBtn->setFixedSize(24, 24);
        appendBtn->setCursor(Qt::PointingHandCursor);
        appendBtn->setToolTip(QStringLiteral("追加到当前剪辑轨道（不切换当前轨道）"));
        appendBtn->setAccessibleName(QStringLiteral("追加 %1 到轨道").arg(titleLine));
        appendBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: #27354D; color: #E2E8F0; border: 1px solid #3B5580;"
            " border-radius: 12px; padding: 0px; font-size: 14px; font-weight: 700; }"
            "QPushButton:hover { background-color: #2F6FDE; border-color: #60A5FA; color: #FFFFFF; }"));
        connect(appendBtn, &QPushButton::clicked, this, [this, absPath]() { appendFileToTimeline(absPath); });

        rowLayout->addLayout(textCol, 1);
        rowLayout->addWidget(appendBtn, 0, Qt::AlignVCenter);
        m_videoList->setItemWidget(item, rowWidget);
    };

    for (const QFileInfo& info : entries) {
        const QString absPath = QDir::toNativeSeparators(info.absoluteFilePath());
        const QString meta = QStringLiteral("%1  ·  %2")
                                 .arg(formatFileSize(info.size()),
                                      info.lastModified().toString(QStringLiteral("MM-dd HH:mm")));
        addListRow(absPath, info.fileName(), meta, false);
        if (!canonicalSelect.isEmpty() && absPath.compare(canonicalSelect, Qt::CaseInsensitive) == 0) {
            targetRow = m_videoList->count() - 1;
        }
    }

    if (targetRow < 0 && !canonicalSelect.isEmpty() && QFileInfo::exists(canonicalSelect)) {
        const QFileInfo info(canonicalSelect);
        addListRow(canonicalSelect, info.fileName(),
                   QStringLiteral("%1  ·  外部导入").arg(formatFileSize(info.size())), true);
        targetRow = 0;
    }

    if (m_listCountLabel != nullptr) {
        m_listCountLabel->setText(QStringLiteral("%1 项").arg(m_videoList->count()));
    }
    if (targetRow < 0 && m_videoList->count() > 0) {
        targetRow = 0;
    }
    if (targetRow >= 0) {
        m_videoList->setCurrentRow(targetRow);
        m_lastListRow = targetRow;
        const QString chosen = m_videoList->item(targetRow)->data(Qt::UserRole).toString();
        if (chosen != m_currentFilePath) {
            loadMediaFile(chosen, true);
        }
    } else if (m_videoSurface != nullptr) {
        m_lastListRow = -1;
        m_videoSurface->clearSurface(QStringLiteral("输出目录暂无录制文件，可点击左上角「导入…」选择本地视频"));
        if (m_timeline != nullptr) {
            m_timeline->clearTimeline();
        }
    }
}

void PlayerEditorDialog::loadMediaFile(const QString& filePath, bool resetTimeline) {
    if (!m_player || filePath.isEmpty()) {
        return;
    }
    m_player->close();
    m_currentFilePath = filePath;
    if (resetTimeline) {
        m_subtitle->clear();
        reloadSubtitleTableFromParser();
    }

    std::string err;
    if (!m_player->open(toWide(filePath), &err)) {
        m_durationMs = 0;
        if (m_videoSurface != nullptr) {
            m_videoSurface->clearSurface(QStringLiteral("无法打开媒体：%1").arg(QString::fromStdString(err)));
        }
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("打开失败：%1").arg(QString::fromStdString(err)));
        }
        if (resetTimeline && m_timeline != nullptr) {
            m_timeline->clearTimeline();
        }
        updateTransportUi();
        return;
    }

    const core::MediaInfo info = m_player->mediaInfo();
    m_durationMs = std::max<std::int64_t>(0, info.durationMs);
    m_player->setVolume(m_muted ? 0.0f : static_cast<float>(m_volumeSlider->value()) / 100.0f);
    m_player->setPlaybackRate(m_rateCombo->currentData().toDouble());

    if (!info.hasVideo && m_videoSurface != nullptr) {
        const QFileInfo fi(filePath);
        m_videoSurface->setAudioOnlyInfo(
            QStringLiteral("%1  (%2 Hz · %3 ch)").arg(fi.fileName()).arg(info.sampleRate).arg(info.channels),
            QString());
    }

    if (resetTimeline && m_timeline != nullptr) {
        m_timeline->setSingleSource(filePath, m_durationMs);
        m_activeClipIndex = 0;
    }
    if (info.hasVideo) {
        enqueueThumbnailsForFile(filePath);
    }

    updateTransportUi();
    updateTimelineSummary();
    if (m_statusLabel != nullptr) {
        const QFileInfo fi(filePath);
        const QString desc = info.hasVideo
                                 ? QStringLiteral("已载入：%1（%2×%3，%4）")
                                       .arg(fi.fileName())
                                       .arg(info.width)
                                       .arg(info.height)
                                       .arg(formatMmSs(m_durationMs))
                                 : QStringLiteral("已载入纯音频：%1（%2）").arg(fi.fileName(), formatMmSs(m_durationMs));
        m_statusLabel->setText(desc);
    }
}

void PlayerEditorDialog::updateTransportUi() {
    const bool hasMedia = m_player && m_player->isOpen();
    const bool playing = hasMedia && (m_player->state() == core::PlayerState::Playing);
    const QIcon ppIcon = makeTransportIcon(playing ? TransportIconKind::Pause : TransportIconKind::Play);

    m_playPauseBtn->setEnabled(hasMedia);
    m_playPauseBtn->setIcon(ppIcon);
    m_rewindBtn->setEnabled(hasMedia);
    m_forwardBtn->setEnabled(hasMedia);

    const std::int64_t totalDisp =
        (m_timeline != nullptr && m_timeline->displayTotalMs() > 0) ? m_timeline->displayTotalMs() : m_durationMs;
    const std::int64_t curDisp =
        (m_timeline != nullptr && !m_timeline->clips().empty())
            ? m_timeline->playheadMs()
            : (hasMedia ? m_player->currentPositionMs() : 0);
    const int maxMs = static_cast<int>(std::min<std::int64_t>(totalDisp, 2000000000LL));
    const int curMs = static_cast<int>(std::clamp<std::int64_t>(curDisp, 0, maxMs));
    {
        const QSignalBlocker blk(m_seekSlider);
        m_seekSlider->setRange(0, maxMs);
        m_seekSlider->setValue(curMs);
    }
    m_timeCurrentLabel->setText(formatMmSs(curMs));
    m_timeTotalLabel->setText(formatMmSs(totalDisp));

    if (m_fsOverlay != nullptr) {
        m_fsOverlay->playPauseBtn->setEnabled(hasMedia);
        m_fsOverlay->playPauseBtn->setIcon(ppIcon);
        m_fsOverlay->rewindBtn->setEnabled(hasMedia);
        m_fsOverlay->forwardBtn->setEnabled(hasMedia);
        {
            const QSignalBlocker blk(m_fsOverlay->seekSlider);
            m_fsOverlay->seekSlider->setRange(0, maxMs);
            m_fsOverlay->seekSlider->setValue(curMs);
        }
        m_fsOverlay->timeCurrent->setText(formatMmSs(curMs));
        m_fsOverlay->timeTotal->setText(formatMmSs(totalDisp));
    }
}

void PlayerEditorDialog::updateTimelineSummary() {
    if (m_timeline == nullptr || m_timelineSummaryLabel == nullptr) {
        return;
    }
    const auto& clips = m_timeline->clips();
    const std::size_t keptCount = timelineKeptCount(clips);
    const std::int64_t keptMs = timelineKeptDurationMs(clips);
    const int selIdx = m_timeline->selectedClipIndex();

    const int mins = static_cast<int>((keptMs / 1000) / 60);
    const double secs = static_cast<double>(keptMs % 60000) / 1000.0;
    QString summary = QStringLiteral("保留片段：%1 / %2 段  ·  预计成片时长：%3:%4")
                          .arg(keptCount)
                          .arg(clips.size())
                          .arg(mins, 2, 10, QLatin1Char('0'))
                          .arg(secs, 4, 'f', 1, QLatin1Char('0'));

    bool selectedExcluded = false;
    if (selIdx >= 0 && static_cast<std::size_t>(selIdx) < clips.size()) {
        const TimelineClip& c = clips[static_cast<std::size_t>(selIdx)];
        selectedExcluded = c.excluded;
        summary += QStringLiteral("  ·  当前选中：#%1 [%2 ~ %3]%4")
                       .arg(selIdx + 1)
                       .arg(formatMmSs(c.inMs), formatMmSs(c.outMs),
                            c.excluded ? QStringLiteral("（已剔除）") : QString());
    }
    m_timelineSummaryLabel->setText(summary);
    if (m_excludeClipBtn != nullptr) {
        m_excludeClipBtn->setText(selectedExcluded ? QStringLiteral("恢复片段 (Del)")
                                                   : QStringLiteral("剔除片段 (Del)"));
        m_excludeClipBtn->setEnabled(!m_editBusy && selIdx >= 0);
    }
    const bool hasClips = !clips.empty();
    if (m_splitClipBtn != nullptr) {
        m_splitClipBtn->setEnabled(!m_editBusy && hasClips);
    }
    if (m_moveLeftBtn != nullptr) {
        m_moveLeftBtn->setEnabled(!m_editBusy && selIdx > 0);
    }
    if (m_moveRightBtn != nullptr) {
        m_moveRightBtn->setEnabled(!m_editBusy && selIdx >= 0 && selIdx + 1 < static_cast<int>(clips.size()));
    }
    if (m_exportTimelineBtn != nullptr) {
        m_exportTimelineBtn->setEnabled(!m_editBusy && keptCount > 0);
    }
    if (m_exportPartsBtn != nullptr) {
        m_exportPartsBtn->setEnabled(!m_editBusy && keptCount > 0);
    }
}

void PlayerEditorDialog::syncVolumeControls(int volume0To100) {
    const int clamped = std::clamp(volume0To100, 0, 100);
    m_muted = (clamped == 0);
    if (clamped > 0) {
        m_lastNonZeroVolume = clamped;
    }
    const QIcon volIcon = makeTransportIcon(m_muted ? TransportIconKind::VolumeMuted : TransportIconKind::VolumeOn);
    if (m_volumeSlider != nullptr) {
        const QSignalBlocker blk(m_volumeSlider);
        m_volumeSlider->setValue(clamped);
    }
    if (m_muteBtn != nullptr) {
        m_muteBtn->setIcon(volIcon);
    }
    if (m_fsOverlay != nullptr) {
        if (m_fsOverlay->volumeSlider != nullptr) {
            const QSignalBlocker blk(m_fsOverlay->volumeSlider);
            m_fsOverlay->volumeSlider->setValue(clamped);
        }
        if (m_fsOverlay->muteBtn != nullptr) {
            m_fsOverlay->muteBtn->setIcon(volIcon);
        }
    }
    if (m_player) {
        m_player->setVolume(static_cast<float>(clamped) / 100.0f);
    }
}

void PlayerEditorDialog::syncRateControls(int comboIndex) {
    if (comboIndex < 0) {
        return;
    }
    if (m_rateCombo != nullptr && m_rateCombo->currentIndex() != comboIndex) {
        const QSignalBlocker blk(m_rateCombo);
        m_rateCombo->setCurrentIndex(comboIndex);
    }
    if (m_fsOverlay != nullptr && m_fsOverlay->rateCombo != nullptr &&
        m_fsOverlay->rateCombo->currentIndex() != comboIndex) {
        const QSignalBlocker blk(m_fsOverlay->rateCombo);
        m_fsOverlay->rateCombo->setCurrentIndex(comboIndex);
    }
    if (m_player && m_rateCombo != nullptr) {
        m_player->setPlaybackRate(m_rateCombo->itemData(comboIndex).toDouble());
    }
}

void PlayerEditorDialog::ensurePlayerLoadedForClip(int clipIndex, std::int64_t sourceMs, bool autoPlay) {
    if (m_timeline == nullptr || !m_player) {
        return;
    }
    const auto& clips = m_timeline->clips();
    if (clipIndex < 0 || static_cast<std::size_t>(clipIndex) >= clips.size()) {
        return;
    }
    const TimelineClip& clip = clips[static_cast<std::size_t>(clipIndex)];
    const QString targetFile = fromWide(clip.filePath);
    const std::int64_t clampedSrc = std::clamp(sourceMs, clip.inMs, std::max(clip.inMs, clip.outMs));

    m_activeClipIndex = clipIndex;
    m_timeline->setActivePlaybackClip(clipIndex);

    const bool needSwitchFile =
        !m_player->isOpen() || targetFile.compare(m_currentFilePath, Qt::CaseInsensitive) != 0;
    if (needSwitchFile) {
        loadMediaFile(targetFile, false);
        if (!m_player->isOpen()) {
            return;
        }
        m_activeClipIndex = clipIndex;
        m_timeline->setActivePlaybackClip(clipIndex);
    }
    m_player->seekMs(clampedSrc);
    m_timeline->syncPlayheadForClip(clipIndex, clampedSrc);
    if (autoPlay && m_player->state() != core::PlayerState::Playing) {
        m_player->play();
    }
    updateTransportUi();
}

void PlayerEditorDialog::advancePlaybackToNextKeptClip() {
    if (m_timeline == nullptr || !m_player) {
        return;
    }
    const auto& clips = m_timeline->clips();
    const int nextIdx = findNextKeptClipIndex(clips, m_activeClipIndex);
    if (nextIdx >= 0) {
        ensurePlayerLoadedForClip(nextIdx, clips[static_cast<std::size_t>(nextIdx)].inMs, true);
        return;
    }
    if (m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
    }
    if (m_statusLabel != nullptr && !m_editBusy) {
        m_statusLabel->setText(QStringLiteral("时间轴预览播放完成"));
    }
    updateTransportUi();
}

void PlayerEditorDialog::seekTimelineToVisualMs(std::int64_t visualMs) {
    if (m_timeline == nullptr || m_timeline->clips().empty()) {
        seekToMs(visualMs);
        return;
    }
    const auto& clips = m_timeline->clips();
    const std::int64_t totalVis = m_timeline->displayTotalMs();
    const std::int64_t clampedVis = std::clamp<std::int64_t>(visualMs, 0, totalVis);
    m_timeline->setPlayheadMs(clampedVis);

    int targetIdx = 0;
    std::int64_t targetSrcMs = clampedVis;
    if (!m_timeline->isSingleClipSourceMode()) {
        const TimelineLookup loc = findClipAtTimelineMs(clips, clampedVis);
        if (loc.clipIndex < 0) {
            return;
        }
        targetIdx = loc.clipIndex;
        targetSrcMs = loc.localSourceMs;
    }

    const bool wasPlaying = m_player && (m_player->state() == core::PlayerState::Playing);
    const QString targetFile = fromWide(clips[static_cast<std::size_t>(targetIdx)].filePath);
    m_activeClipIndex = targetIdx;
    m_timeline->setActivePlaybackClip(targetIdx);
    if (targetFile.compare(m_currentFilePath, Qt::CaseInsensitive) != 0) {
        ensurePlayerLoadedForClip(targetIdx, targetSrcMs, wasPlaying);
    } else if (m_player && m_player->isOpen()) {
        m_player->seekMs(targetSrcMs);
        const QString clockStr = formatMmSs(clampedVis);
        if (m_timeCurrentLabel != nullptr) {
            m_timeCurrentLabel->setText(clockStr);
        }
        if (m_fsOverlay != nullptr) {
            m_fsOverlay->timeCurrent->setText(clockStr);
        }
    }
}

void PlayerEditorDialog::togglePlayPause() {
    if (!m_player) {
        return;
    }
    if (m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
        updateTransportUi();
        return;
    }
    if (m_timeline == nullptr || m_timeline->clips().empty()) {
        if (m_player->isOpen()) {
            m_player->play();
            updateTransportUi();
        }
        return;
    }

    const auto& clips = m_timeline->clips();
    const int firstKept = findFirstKeptClipIndex(clips);
    if (firstKept < 0) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("所有片段均已被剔除，请恢复至少 1 段后再播放"));
        }
        return;
    }

    int targetIdx = firstKept;
    std::int64_t targetSrcMs = clips[static_cast<std::size_t>(firstKept)].inMs;

    if (m_timeline->isSingleClipSourceMode()) {
        const TimelineClip& only = clips[0];
        const std::int64_t cur = m_timeline->playheadMs();
        targetIdx = 0;
        targetSrcMs = (cur >= only.inMs && cur < only.outMs - 40) ? cur : only.inMs;
    } else {
        const TimelineLookup loc = findClipAtTimelineMs(clips, m_timeline->playheadMs());
        if (loc.clipIndex >= 0 && static_cast<std::size_t>(loc.clipIndex) < clips.size()) {
            const TimelineClip& c = clips[static_cast<std::size_t>(loc.clipIndex)];
            if (!c.excluded && loc.localSourceMs < c.outMs - 40) {
                targetIdx = loc.clipIndex;
                targetSrcMs = loc.localSourceMs;
            } else {
                const int nextKept = findNextKeptClipIndex(clips, loc.clipIndex);
                targetIdx = (nextKept >= 0) ? nextKept : firstKept;
                targetSrcMs = clips[static_cast<std::size_t>(targetIdx)].inMs;
            }
        }
    }
    ensurePlayerLoadedForClip(targetIdx, targetSrcMs, true);
}

void PlayerEditorDialog::seekToMs(std::int64_t targetMs) {
    if (!m_player || !m_player->isOpen()) {
        return;
    }
    const std::int64_t clamped = std::clamp<std::int64_t>(targetMs, 0, m_durationMs);
    if (m_timeline != nullptr && !m_timeline->clips().empty()) {
        m_timeline->syncPlayheadForClip(std::max(0, m_activeClipIndex), clamped);
        updateTransportUi();
    } else {
        const QString clockStr = formatMmSs(clamped);
        if (m_timeCurrentLabel != nullptr) {
            m_timeCurrentLabel->setText(clockStr);
        }
        if (m_fsOverlay != nullptr && m_fsOverlay->timeCurrent != nullptr) {
            m_fsOverlay->timeCurrent->setText(clockStr);
        }
        if (m_seekSlider != nullptr) {
            const QSignalBlocker blk(m_seekSlider);
            m_seekSlider->setValue(static_cast<int>(clamped));
        }
        if (m_fsOverlay != nullptr && m_fsOverlay->seekSlider != nullptr) {
            const QSignalBlocker blk(m_fsOverlay->seekSlider);
            m_fsOverlay->seekSlider->setValue(static_cast<int>(clamped));
        }
    }
    m_player->seekMs(clamped);
}

void PlayerEditorDialog::seekRelativeMs(std::int64_t deltaMs) {
    if (m_timeline != nullptr && !m_timeline->clips().empty()) {
        seekTimelineToVisualMs(m_timeline->playheadMs() + deltaMs);
        return;
    }
    if (!m_player || !m_player->isOpen()) {
        return;
    }
    seekToMs(m_player->currentPositionMs() + deltaMs);
}

void PlayerEditorDialog::closeFullscreenAndPause() {
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
        updateTransportUi();
    }
    if (m_videoStage != nullptr && m_videoStage->isFullScreen()) {
        toggleFullscreen();
    }
}

void PlayerEditorDialog::toggleFullscreen() {
    if (m_videoStage == nullptr || m_videoContainer == nullptr) {
        return;
    }
    if (!m_videoStage->isFullScreen()) {
        if (m_player) {
            QScreen* scr = QGuiApplication::screenAt(geometry().center());
            if (scr == nullptr) {
                scr = QGuiApplication::primaryScreen();
            }
            const QSize sz = (scr != nullptr) ? scr->size() : QSize(1920, 1080);
            m_player->setMaxVideoOutputSize(std::clamp(sz.width(), 1280, 2560),
                                            std::clamp(sz.height(), 720, 1440));
        }
        m_videoStage->setParent(nullptr, Qt::Window);
        m_videoStage->setWindowTitle(QStringLiteral("WPSRecorder · 全屏播放"));
        m_videoStage->showFullScreen();
        m_videoStage->raise();
        m_videoStage->activateWindow();
        m_videoStage->setFocus();
        m_videoStage->revealOverlayInFullscreen();
    } else {
        m_videoStage->resetOverlayForWindowed();
        if (m_player) {
            m_player->setMaxVideoOutputSize(1280, 720);
        }
        m_videoStage->showNormal();
        m_videoStage->setParent(m_videoContainer, Qt::Widget);
        if (auto* lay = m_videoContainer->layout()) {
            lay->addWidget(m_videoStage);
        }
        m_videoStage->show();
    }
}

void PlayerEditorDialog::setEditingBusy(bool busy, const QString& statusText) {
    m_editBusy = busy;
    m_progressBar->setVisible(busy);
    m_cancelEditBtn->setVisible(busy);
    if (busy) {
        m_progressBar->setValue(0);
        m_playExportedBtn->hide();
        m_locateExportedBtn->hide();
    }
    if (!statusText.isEmpty() && m_statusLabel != nullptr) {
        m_statusLabel->setText(statusText);
    }
    if (m_burnHardSubBtn != nullptr) {
        m_burnHardSubBtn->setEnabled(!busy && !m_currentFilePath.isEmpty());
    }
    if (m_ttsPreviewBtn != nullptr) {
        m_ttsPreviewBtn->setEnabled(!busy);
    }
    if (m_ttsMixExportBtn != nullptr) {
        m_ttsMixExportBtn->setEnabled(!busy && !m_currentFilePath.isEmpty());
    }
    updateTimelineSummary();
}

void PlayerEditorDialog::finishEditTask(bool ok, const QString& statusText, const QString& resultFile) {
    setEditingBusy(false, statusText);
    if (ok && !resultFile.isEmpty() && QFileInfo::exists(resultFile)) {
        m_lastExportedFile = resultFile;
        m_playExportedBtn->show();
        m_locateExportedBtn->show();
        refreshVideoList(m_currentFilePath);
    }
}

void PlayerEditorDialog::cancelActiveEdit() {
    m_editCancel.store(true, std::memory_order_release);
}

void PlayerEditorDialog::joinEditThread() {
    if (m_editThread.joinable()) {
        m_editThread.join();
    }
}

void PlayerEditorDialog::enqueueThumbnailsForFile(const QString& filePath) {
    if (filePath.isEmpty() || m_timeline == nullptr || m_timeline->hasThumbnailsForFile(filePath)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_thumbQueueMutex);
        for (const QString& existing : m_thumbQueue) {
            if (existing.compare(filePath, Qt::CaseInsensitive) == 0) {
                return;
            }
        }
        m_thumbQueue.push_back(filePath);
    }
    if (m_thumbRunning.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (m_thumbThread.joinable()) {
        m_thumbThread.join();
    }
    m_thumbCancel.store(false, std::memory_order_release);
    m_thumbThread = std::thread([this]() {
        while (!m_thumbCancel.load(std::memory_order_acquire)) {
            QString nextPath;
            {
                std::lock_guard<std::mutex> lock(m_thumbQueueMutex);
                if (m_thumbQueue.empty()) {
                    m_thumbRunning.store(false, std::memory_order_release);
                    return;
                }
                nextPath = m_thumbQueue.front();
                m_thumbQueue.pop_front();
            }

            std::vector<core::FilmstripThumbnail> rawThumbs;
            if (!core::FFmpegPlayerEngine::extractFilmstripThumbnails(toWide(nextPath), 8, 160, 90, rawThumbs,
                                                                      m_thumbCancel) ||
                m_thumbCancel.load(std::memory_order_acquire)) {
                continue;
            }
            QVector<QPair<qint64, QImage>> qtThumbs;
            qtThumbs.reserve(static_cast<int>(rawThumbs.size()));
            for (const core::FilmstripThumbnail& th : rawThumbs) {
                if (th.width <= 0 || th.height <= 0 || th.bgra.empty()) {
                    continue;
                }
                QImage img(th.width, th.height, QImage::Format_ARGB32);
                const int rowBytes = th.width * 4;
                for (int y = 0; y < th.height; ++y) {
                    std::memcpy(img.scanLine(y),
                                th.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(rowBytes),
                                static_cast<std::size_t>(rowBytes));
                }
                qtThumbs.push_back(qMakePair(static_cast<qint64>(th.ptsMs), std::move(img)));
            }
            if (!qtThumbs.isEmpty() && !m_thumbCancel.load(std::memory_order_acquire)) {
                QMetaObject::invokeMethod(
                    this,
                    [this, nextPath, qtThumbs = std::move(qtThumbs)]() {
                        if (m_timeline != nullptr) {
                            m_timeline->setThumbnailsForFile(nextPath, qtThumbs);
                        }
                    },
                    Qt::QueuedConnection);
            }
        }
        m_thumbRunning.store(false, std::memory_order_release);
    });
}

void PlayerEditorDialog::stopThumbWorker() {
    m_thumbCancel.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_thumbQueueMutex);
        m_thumbQueue.clear();
    }
    if (m_thumbThread.joinable()) {
        m_thumbThread.join();
    }
    m_thumbRunning.store(false, std::memory_order_release);
}

QString PlayerEditorDialog::makeUniqueExportPath(const QString& suffixTag, const QString& ext) const {
    const QFileInfo fi(m_currentFilePath);
    const QString stem = fi.completeBaseName().isEmpty() ? QStringLiteral("WPSRecorder_Edit") : fi.completeBaseName();
    const QString cleanExt = ext.isEmpty() ? QStringLiteral("mp4") : ext;
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HHmmss"));
    QString candidate = QStringLiteral("%1/%2_%3_%4.%5").arg(m_outputDir, stem, suffixTag, stamp, cleanExt);
    int idx = 1;
    while (QFileInfo::exists(candidate)) {
        candidate =
            QStringLiteral("%1/%2_%3_%4_%5.%6").arg(m_outputDir, stem, suffixTag, stamp).arg(idx++).arg(cleanExt);
    }
    return QDir::toNativeSeparators(candidate);
}

void PlayerEditorDialog::onImportExternalFile() {
    const QString chosen = QFileDialog::getOpenFileName(
        this, QStringLiteral("导入本地音视频文件"), m_outputDir,
        QStringLiteral("媒体文件 (*.mp4 *.mov *.avi *.flv *.wav);;所有文件 (*.*)"));
    if (!chosen.isEmpty()) {
        refreshVideoList(chosen);
        loadMediaFile(chosen, true);
    }
}

void PlayerEditorDialog::onLocateSelectedFile() {
    QListWidgetItem* item = m_videoList->currentItem();
    const QString path = item != nullptr ? item->data(Qt::UserRole).toString() : m_currentFilePath;
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        QString hint;
        if (!revealFileInExplorer(path, &hint) && !hint.isEmpty() && m_statusLabel != nullptr) {
            m_statusLabel->setText(hint);
        }
    }
}

void PlayerEditorDialog::onDeleteSelectedFile() {
    QListWidgetItem* item = m_videoList->currentItem();
    if (item == nullptr) {
        return;
    }
    const QString path = item->data(Qt::UserRole).toString();
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("删除录制文件"),
                              QStringLiteral("确定永久删除文件？\n%1").arg(path)) != QMessageBox::Yes) {
        return;
    }
    if (path.compare(m_currentFilePath, Qt::CaseInsensitive) == 0 && m_player) {
        m_player->close();
        m_currentFilePath.clear();
    }
    if (QFile::remove(path)) {
        refreshVideoList();
        m_statusLabel->setText(QStringLiteral("已删除文件：%1").arg(QFileInfo(path).fileName()));
    } else {
        m_statusLabel->setText(QStringLiteral("删除失败（文件可能正被占用）"));
    }
}

void PlayerEditorDialog::onLoadSubtitleClicked() {
    const QString srtPath = QFileDialog::getOpenFileName(this, QStringLiteral("选择 SRT 字幕文件"), m_outputDir,
                                                         QStringLiteral("SRT 字幕 (*.srt)"));
    if (srtPath.isEmpty()) {
        return;
    }
    std::string err;
    if (!m_subtitle->loadFromFile(toWide(srtPath), &err)) {
        m_statusLabel->setText(QStringLiteral("字幕加载失败：%1").arg(QString::fromStdString(err)));
        return;
    }
    reloadSubtitleTableFromParser();
    refreshLiveSubtitlePreview();
    if (m_bottomTabs != nullptr) {
        m_bottomTabs->setCurrentIndex(1);
    }
    m_statusLabel->setText(
        QStringLiteral("已加载字幕：%1（共 %2 条）").arg(QFileInfo(srtPath).fileName()).arg(m_subtitle->cues().size()));
}

void PlayerEditorDialog::reloadSubtitleTableFromParser() {
    if (m_subtitleTable == nullptr || !m_subtitle) {
        return;
    }
    m_updatingSubTable = true;
    const std::vector<core::SrtCue> list = m_subtitle->cues();
    m_subtitleTable->setRowCount(static_cast<int>(list.size()));
    for (int row = 0; row < static_cast<int>(list.size()); ++row) {
        const core::SrtCue& cue = list[static_cast<std::size_t>(row)];
        auto* idxItem = new QTableWidgetItem(QString::number(row + 1));
        idxItem->setFlags(idxItem->flags() & ~Qt::ItemIsEditable);
        idxItem->setTextAlignment(Qt::AlignCenter);

        auto* startItem = new QTableWidgetItem(QString::number(static_cast<double>(cue.startMs) / 1000.0, 'f', 2));
        startItem->setTextAlignment(Qt::AlignCenter);

        auto* endItem = new QTableWidgetItem(QString::number(static_cast<double>(cue.endMs) / 1000.0, 'f', 2));
        endItem->setTextAlignment(Qt::AlignCenter);

        auto* textItem = new QTableWidgetItem(QString::fromStdString(cue.text));

        m_subtitleTable->setItem(row, 0, idxItem);
        m_subtitleTable->setItem(row, 1, startItem);
        m_subtitleTable->setItem(row, 2, endItem);
        m_subtitleTable->setItem(row, 3, textItem);
    }
    m_updatingSubTable = false;
}

void PlayerEditorDialog::syncSubtitleTableToParser() {
    if (m_subtitleTable == nullptr || !m_subtitle) {
        return;
    }
    std::vector<core::SrtCue> updated;
    updated.reserve(static_cast<std::size_t>(m_subtitleTable->rowCount()));
    for (int row = 0; row < m_subtitleTable->rowCount(); ++row) {
        QTableWidgetItem* startItem = m_subtitleTable->item(row, 1);
        QTableWidgetItem* endItem = m_subtitleTable->item(row, 2);
        QTableWidgetItem* textItem = m_subtitleTable->item(row, 3);
        if (startItem == nullptr || endItem == nullptr || textItem == nullptr) {
            continue;
        }
        bool okS = false;
        bool okE = false;
        const double startSec = startItem->text().trimmed().toDouble(&okS);
        const double endSec = endItem->text().trimmed().toDouble(&okE);
        const QString text = textItem->text().trimmed();
        if (!okS || !okE || text.isEmpty()) {
            continue;
        }
        const std::int64_t sMs = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::llround(startSec * 1000.0)));
        const std::int64_t eMs =
            std::max<std::int64_t>(sMs + 100, static_cast<std::int64_t>(std::llround(endSec * 1000.0)));
        updated.push_back(core::SrtCue{sMs, eMs, text.toStdString()});
    }
    m_subtitle->setCues(std::move(updated));
    refreshLiveSubtitlePreview();
}

void PlayerEditorDialog::refreshLiveSubtitlePreview() {
    if (m_videoSurface == nullptr || !m_subtitle) {
        return;
    }
    const std::int64_t pos = m_player ? m_player->currentPositionMs() : 0;
    m_videoSurface->setSubtitleText(QString::fromStdString(m_subtitle->subtitleAtMs(pos)));
}

void PlayerEditorDialog::onAddSubtitleCue() {
    if (m_subtitleTable == nullptr || !m_subtitle) {
        return;
    }
    const std::int64_t curPos = m_player ? std::max<std::int64_t>(0, m_player->currentPositionMs()) : 0;
    const std::int64_t endPos =
        (m_durationMs > 0) ? std::min<std::int64_t>(m_durationMs, curPos + 2500) : (curPos + 2500);
    std::vector<core::SrtCue> list = m_subtitle->cues();
    list.push_back(core::SrtCue{curPos, std::max(curPos + 300, endPos), "新字幕内容"});
    m_subtitle->setCues(std::move(list));
    reloadSubtitleTableFromParser();
    if (m_subtitleTable->rowCount() > 0) {
        const int lastRow = m_subtitleTable->rowCount() - 1;
        m_subtitleTable->selectRow(lastRow);
    }
    refreshLiveSubtitlePreview();
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(QStringLiteral("已新增字幕条目（共 %1 条），双击文本可直接编辑并实时预览")
                                   .arg(m_subtitle->cues().size()));
    }
}

void PlayerEditorDialog::onDeleteSelectedSubtitleCue() {
    if (m_subtitleTable == nullptr) {
        return;
    }
    const int row = m_subtitleTable->currentRow();
    if (row < 0 || row >= m_subtitleTable->rowCount()) {
        return;
    }
    m_updatingSubTable = true;
    m_subtitleTable->removeRow(row);
    for (int i = 0; i < m_subtitleTable->rowCount(); ++i) {
        if (auto* idxItem = m_subtitleTable->item(i, 0)) {
            idxItem->setText(QString::number(i + 1));
        }
    }
    m_updatingSubTable = false;
    syncSubtitleTableToParser();
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(QStringLiteral("已删除选中字幕条目（剩余 %1 条）").arg(m_subtitle->cues().size()));
    }
}

void PlayerEditorDialog::onPickSubtitleTime(bool isStart) {
    if (m_subtitleTable == nullptr || !m_player) {
        return;
    }
    const int row = m_subtitleTable->currentRow();
    if (row < 0 || row >= m_subtitleTable->rowCount()) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("请先在字幕表格中选中一行"));
        }
        return;
    }
    const double curSec = static_cast<double>(std::max<std::int64_t>(0, m_player->currentPositionMs())) / 1000.0;
    const int col = isStart ? 1 : 2;
    if (auto* item = m_subtitleTable->item(row, col)) {
        item->setText(QString::number(curSec, 'f', 2));
    }
    syncSubtitleTableToParser();
}

void PlayerEditorDialog::onSaveSubtitleFile() {
    syncSubtitleTableToParser();
    if (!m_subtitle || m_subtitle->empty()) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("当前没有可保存的字幕条目"));
        }
        return;
    }
    const QString defaultPath = makeUniqueExportPath(QStringLiteral("subtitle"), QStringLiteral("srt"));
    const QString savePath = QFileDialog::getSaveFileName(this, QStringLiteral("导出 SRT 字幕文件"), defaultPath,
                                                          QStringLiteral("SRT 字幕 (*.srt)"));
    if (savePath.isEmpty()) {
        return;
    }
    std::string err;
    if (!m_subtitle->saveToFile(toWide(savePath), &err)) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("保存 SRT 失败：%1").arg(QString::fromStdString(err)));
        }
        return;
    }
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(QStringLiteral("已保存 SRT 字幕：%1").arg(QFileInfo(savePath).fileName()));
    }
}

void PlayerEditorDialog::onBurnHardSubtitles() {
    if (m_editBusy || m_currentFilePath.isEmpty()) {
        return;
    }
    syncSubtitleTableToParser();
    const std::vector<core::SrtCue> cues = m_subtitle ? m_subtitle->cues() : std::vector<core::SrtCue>{};
    if (cues.empty()) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("请先导入或添加至少一条字幕，再执行硬字幕烧录"));
        }
        return;
    }
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
    }

    joinEditThread();
    m_editCancel.store(false, std::memory_order_release);

    core::HardSubtitleRequest req;
    req.inputVideoPath = toWide(m_currentFilePath);
    req.cues = cues;
    const QString outPath = makeUniqueExportPath(QStringLiteral("hardsub"), QStringLiteral("mp4"));
    req.outputPath = toWide(outPath);

    setEditingBusy(true, QStringLiteral("正在烧录硬字幕（共 %1 条，音频无损直拷）...").arg(cues.size()));
    m_editThread = std::thread([this, req, outPath]() {
        std::string err;
        const bool ok = core::MediaEditorEngine::burnHardSubtitles(
            req,
            [this](int pct) {
                QMetaObject::invokeMethod(
                    this,
                    [this, pct]() {
                        if (m_progressBar != nullptr) {
                            m_progressBar->setValue(pct);
                        }
                    },
                    Qt::QueuedConnection);
            },
            m_editCancel, &err);
        QMetaObject::invokeMethod(
            this,
            [this, ok, outPath, err]() {
                const QString msg = ok ? QStringLiteral("硬字幕烧录导出成功：%1").arg(QFileInfo(outPath).fileName())
                                       : QStringLiteral("硬字幕烧录失败：%1").arg(QString::fromStdString(err));
                finishEditTask(ok, msg, ok ? outPath : QString());
            },
            Qt::QueuedConnection);
    });
}

void PlayerEditorDialog::loadTtsVoicesLazy() {
    m_ttsVoicesLoaded = true;
    if (m_ttsVoiceCombo == nullptr) {
        return;
    }
    m_ttsVoiceCombo->clear();
    std::string err;
    const std::vector<core::TtsVoiceInfo> voices = core::TtsNarrationEngine::enumerateVoices(&err);
    if (voices.empty()) {
        m_ttsVoiceCombo->addItem(QStringLiteral("系统默认语音（未检测到额外音色）"), QString());
        if (m_statusLabel != nullptr && !err.empty()) {
            m_statusLabel->setText(QStringLiteral("语音探测提示：%1").arg(QString::fromStdString(err)));
        }
        return;
    }
    for (const core::TtsVoiceInfo& v : voices) {
        m_ttsVoiceCombo->addItem(QString::fromStdString(v.name), QString::fromStdString(v.id));
    }
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(QStringLiteral("已就绪：探测到 %1 个本机 Windows SAPI 5 离线音色").arg(voices.size()));
    }
}

void PlayerEditorDialog::cleanupTtsPreview() {
    ::PlaySoundW(nullptr, nullptr, 0);
    if (!m_ttsPreviewWavPath.isEmpty()) {
        QFile::remove(m_ttsPreviewWavPath);
        m_ttsPreviewWavPath.clear();
    }
}

void PlayerEditorDialog::onTtsPreviewClicked() {
    if (m_editBusy || m_ttsScriptEdit == nullptr) {
        return;
    }
    if (!m_ttsVoicesLoaded) {
        loadTtsVoicesLazy();
    }
    const QString script = m_ttsScriptEdit->toPlainText().trimmed();
    if (script.isEmpty()) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("请先输入旁白脚本文本再试听"));
        }
        return;
    }

    cleanupTtsPreview();
    joinEditThread();
    m_editCancel.store(false, std::memory_order_release);

    QString previewDir;
    if (!m_outputDir.isEmpty()) {
        QDir outQDir(m_outputDir);
        if (outQDir.exists() || outQDir.mkpath(m_outputDir)) {
            const std::wstring probeCandidate =
                toWide(QDir::toNativeSeparators(outQDir.filePath(QStringLiteral(".wpsrec_probe"))));
            if (wpsrecorder::common::SecureFileGuard::validateOutputParentDirectory(probeCandidate)) {
                previewDir = m_outputDir;
            }
        }
    }
    if (previewDir.isEmpty()) {
        const std::wstring writableData =
            wpsrecorder::common::SecureFileGuard::resolveWritableDataDir(toWide(QCoreApplication::applicationDirPath()));
        if (!writableData.empty()) {
            previewDir = fromWide(writableData);
        }
    }
    if (previewDir.isEmpty()) {
        previewDir = QDir::tempPath();
    }
    const QString previewPath = QDir::toNativeSeparators(
        QDir(previewDir).filePath(QStringLiteral(".wpsrec_tts_preview_%1.wav").arg(QDateTime::currentMSecsSinceEpoch())));
    core::TtsSynthesizeRequest ttsReq;
    ttsReq.textUtf8 = script.toStdString();
    ttsReq.voiceId =
        m_ttsVoiceCombo != nullptr ? m_ttsVoiceCombo->currentData().toString().toStdString() : std::string();
    ttsReq.rateDelta = m_ttsRateCombo != nullptr ? m_ttsRateCombo->currentData().toInt() : 0;
    ttsReq.volumePct = 100;
    ttsReq.outputWavPath = toWide(previewPath);

    setEditingBusy(true, QStringLiteral("正在合成旁白试听音频..."));
    m_editThread = std::thread([this, ttsReq, previewPath]() {
        std::string err;
        const bool ok = core::TtsNarrationEngine::synthesizeToWav(ttsReq, &err);
        QMetaObject::invokeMethod(
            this,
            [this, ok, previewPath, err]() {
                setEditingBusy(false,
                               ok ? QStringLiteral("旁白试听合成完成，正在播放...")
                                  : QStringLiteral("旁白试听失败：%1").arg(QString::fromStdString(err)));
                if (ok && QFileInfo::exists(previewPath)) {
                    m_ttsPreviewWavPath = previewPath;
                    const std::wstring wPath = toWide(previewPath);
                    ::PlaySoundW(wPath.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
                }
            },
            Qt::QueuedConnection);
    });
}

void PlayerEditorDialog::onTtsMixExportClicked() {
    if (m_editBusy || m_currentFilePath.isEmpty() || m_ttsScriptEdit == nullptr) {
        return;
    }
    if (!m_ttsVoicesLoaded) {
        loadTtsVoicesLazy();
    }
    const QString script = m_ttsScriptEdit->toPlainText().trimmed();
    if (script.isEmpty()) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("请先输入旁白脚本文本再执行混音导出"));
        }
        return;
    }
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
    }
    cleanupTtsPreview();
    joinEditThread();
    m_editCancel.store(false, std::memory_order_release);

    const QString tempWav =
        QDir::toNativeSeparators(QDir(m_outputDir).filePath(QStringLiteral(".wpsrec_tts_%1.wav")
                                                                .arg(QDateTime::currentMSecsSinceEpoch())));
    const QString outPath = makeUniqueExportPath(QStringLiteral("narration"), QStringLiteral("mp4"));

    core::TtsSynthesizeRequest ttsReq;
    ttsReq.textUtf8 = script.toStdString();
    ttsReq.voiceId =
        m_ttsVoiceCombo != nullptr ? m_ttsVoiceCombo->currentData().toString().toStdString() : std::string();
    ttsReq.rateDelta = m_ttsRateCombo != nullptr ? m_ttsRateCombo->currentData().toInt() : 0;
    ttsReq.volumePct = 100;
    ttsReq.outputWavPath = toWide(tempWav);

    core::MixNarrationRequest mixReq;
    mixReq.inputVideoPath = toWide(m_currentFilePath);
    mixReq.narrationWavPath = toWide(tempWav);
    mixReq.outputPath = toWide(outPath);
    mixReq.insertOffsetMs =
        m_ttsOffsetSpin != nullptr ? static_cast<std::int64_t>(std::llround(m_ttsOffsetSpin->value() * 1000.0)) : 0;
    mixReq.originalVolume =
        m_ttsOrigVolSlider != nullptr ? static_cast<float>(m_ttsOrigVolSlider->value()) / 100.0f : 0.6f;
    mixReq.narrationVolume =
        m_ttsNarrVolSlider != nullptr ? static_cast<float>(m_ttsNarrVolSlider->value()) / 100.0f : 1.0f;

    setEditingBusy(true, QStringLiteral("正在离线合成旁白并与原视频混音导出..."));
    m_editThread = std::thread([this, ttsReq, mixReq, tempWav, outPath]() {
        struct TempWavGuard {
            QString path;
            ~TempWavGuard() {
                if (!path.isEmpty()) {
                    QFile::remove(path);
                }
            }
        } guard{tempWav};

        std::string err;
        bool ok = core::TtsNarrationEngine::synthesizeToWav(ttsReq, &err);
        if (ok && !m_editCancel.load(std::memory_order_acquire)) {
            QMetaObject::invokeMethod(
                this,
                [this]() {
                    if (m_progressBar != nullptr) {
                        m_progressBar->setValue(20);
                    }
                },
                Qt::QueuedConnection);
            ok = core::MediaEditorEngine::mixNarrationAudio(
                mixReq,
                [this](int pct) {
                    const int mapped = 20 + (std::clamp(pct, 0, 100) * 80) / 100;
                    QMetaObject::invokeMethod(
                        this,
                        [this, mapped]() {
                            if (m_progressBar != nullptr) {
                                m_progressBar->setValue(mapped);
                            }
                        },
                        Qt::QueuedConnection);
                },
                m_editCancel, &err);
        }
        QMetaObject::invokeMethod(
            this,
            [this, ok, outPath, err]() {
                const QString msg = ok ? QStringLiteral("AI 旁白混音导出成功：%1").arg(QFileInfo(outPath).fileName())
                                       : QStringLiteral("AI 旁白混音失败：%1").arg(QString::fromStdString(err));
                finishEditTask(ok, msg, ok ? outPath : QString());
            },
            Qt::QueuedConnection);
    });
}

void PlayerEditorDialog::onSplitAtPlayhead() {
    if (m_timeline == nullptr) {
        return;
    }
    if (!m_timeline->splitAtPlayhead()) {
        m_statusLabel->setText(QStringLiteral("请在片段中间位置拖动红线游标后再执行拆分（距首尾需 >= 0.2 秒）"));
        return;
    }
    m_statusLabel->setText(QStringLiteral("已在游标处拆分为 %1 段，可选中任意段落剔除或拖动把手微调")
                               .arg(m_timeline->clips().size()));
}

void PlayerEditorDialog::onToggleExcludeSelected() {
    if (m_timeline == nullptr || !m_timeline->toggleSelectedExcluded()) {
        return;
    }
    updateTimelineSummary();
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        const auto& clips = m_timeline->clips();
        if (m_activeClipIndex >= 0 && static_cast<std::size_t>(m_activeClipIndex) < clips.size() &&
            clips[static_cast<std::size_t>(m_activeClipIndex)].excluded) {
            advancePlaybackToNextKeptClip();
        }
    }
}

void PlayerEditorDialog::appendFileToTimeline(const QString& filePath) {
    if (m_timeline == nullptr || filePath.isEmpty() || !QFileInfo::exists(filePath)) {
        return;
    }
    core::FFmpegPlayerEngine probe;
    std::string err;
    if (!probe.open(toWide(filePath), &err)) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("追加失败：%1").arg(QString::fromStdString(err)));
        }
        return;
    }
    const core::MediaInfo info = probe.mediaInfo();
    probe.close();
    if (info.durationMs <= 0) {
        if (m_statusLabel != nullptr) {
            m_statusLabel->setText(QStringLiteral("无法读取所选视频时长"));
        }
        return;
    }
    m_timeline->appendSource(filePath, info.durationMs);
    if (info.hasVideo) {
        enqueueThumbnailsForFile(filePath);
    }
    updateTransportUi();
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(
            QStringLiteral("已追加片段到轨道：%1（共 %2 段）").arg(QFileInfo(filePath).fileName()).arg(m_timeline->clips().size()));
    }
}

void PlayerEditorDialog::onShowAppendMenu() {
    if (m_appendMenuBtn == nullptr) {
        return;
    }
    QMenu menu(this);
    menu.setStyleSheet(QStringLiteral(
        "QMenu { background-color: #1A202C; color: #E7EDF7; border: 1px solid #344056; padding: 4px; }"
        "QMenu::item { padding: 6px 14px; border-radius: 4px; }"
        "QMenu::item:selected { background-color: #274B87; color: #FFFFFF; }"));

    QDir dir(m_outputDir);
    const QStringList filters = {QStringLiteral("*.mp4"), QStringLiteral("*.mov"), QStringLiteral("*.avi"),
                                 QStringLiteral("*.flv"), QStringLiteral("*.wav")};
    const QFileInfoList entries = dir.entryInfoList(filters, QDir::Files | QDir::Readable, QDir::Time);
    for (const QFileInfo& info : entries) {
        const QString absPath = QDir::toNativeSeparators(info.absoluteFilePath());
        QAction* act = menu.addAction(QStringLiteral("%1  (%2)").arg(info.fileName(), formatFileSize(info.size())));
        connect(act, &QAction::triggered, this, [this, absPath]() { appendFileToTimeline(absPath); });
    }
    if (!entries.isEmpty()) {
        menu.addSeparator();
    }
    QAction* extAct = menu.addAction(QStringLiteral("导入外部视频…"));
    connect(extAct, &QAction::triggered, this, &PlayerEditorDialog::onAppendExternalToTimeline);
    menu.exec(m_appendMenuBtn->mapToGlobal(QPoint(0, m_appendMenuBtn->height())));
}

void PlayerEditorDialog::onAppendExternalToTimeline() {
    if (m_timeline == nullptr) {
        return;
    }
    const QStringList files = QFileDialog::getOpenFileNames(
        this, QStringLiteral("选择要追加到时间轴的媒体文件"), m_outputDir,
        QStringLiteral("媒体文件 (*.mp4 *.mov *.avi *.flv *.wav);;所有文件 (*.*)"));
    int added = 0;
    for (const QString& raw : files) {
        const QString path = QDir::toNativeSeparators(raw);
        const std::size_t before = m_timeline->clips().size();
        appendFileToTimeline(path);
        if (m_timeline->clips().size() > before) {
            ++added;
        }
    }
    if (added > 0 && m_statusLabel != nullptr) {
        m_statusLabel->setText(QStringLiteral("已向时间轴追加 %1 个外部片段").arg(added));
    }
}

void PlayerEditorDialog::onResetTimeline() {
    if (m_timeline != nullptr && !m_currentFilePath.isEmpty() && m_durationMs > 0) {
        m_timeline->setSingleSource(m_currentFilePath, m_durationMs);
        m_statusLabel->setText(QStringLiteral("时间轴已重置为当前完整视频"));
    }
}

void PlayerEditorDialog::onExportTimelineMerged() {
    if (m_editBusy || m_timeline == nullptr) {
        return;
    }
    const std::vector<TimelineClip> kept = collectKeptClips(m_timeline->clips());
    if (kept.empty()) {
        m_statusLabel->setText(QStringLiteral("所有片段均已被剔除，请至少保留 1 个有效片段"));
        return;
    }
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
    }

    joinEditThread();
    m_editCancel.store(false, std::memory_order_release);

    core::TimelineExportRequest req;
    req.losslessPreferred = m_exportModeCombo->currentData().toBool();
    for (const TimelineClip& clip : kept) {
        req.clips.push_back(core::TimelineClipSpec{clip.filePath, clip.inMs, clip.outMs});
    }
    const QString outPath = makeUniqueExportPath(QStringLiteral("edit"), QStringLiteral("mp4"));
    req.outputPath = toWide(outPath);

    setEditingBusy(true, QStringLiteral("正在导出时间轴成片（共 %1 段）…").arg(kept.size()));
    m_editThread = std::thread([this, req, outPath]() {
        std::string err;
        const bool ok = core::MediaEditorEngine::exportTimeline(
            req,
            [this](int pct) {
                QMetaObject::invokeMethod(
                    this,
                    [this, pct]() {
                        if (m_progressBar != nullptr) {
                            m_progressBar->setValue(pct);
                        }
                    },
                    Qt::QueuedConnection);
            },
            m_editCancel, &err);
        const QString msg = ok ? QStringLiteral("成片导出完成：%1").arg(QFileInfo(outPath).fileName())
                               : QStringLiteral("导出失败：%1").arg(QString::fromStdString(err));
        QMetaObject::invokeMethod(
            this, [this, ok, msg, outPath]() { finishEditTask(ok, msg, outPath); }, Qt::QueuedConnection);
    });
}

void PlayerEditorDialog::onExportTimelineParts() {
    if (m_editBusy || m_timeline == nullptr) {
        return;
    }
    const std::vector<TimelineClip> kept = collectKeptClips(m_timeline->clips());
    if (kept.empty()) {
        m_statusLabel->setText(QStringLiteral("请至少保留 1 个有效片段后再导出各段"));
        return;
    }
    if (m_player && m_player->state() == core::PlayerState::Playing) {
        m_player->pause();
    }

    joinEditThread();
    m_editCancel.store(false, std::memory_order_release);

    const bool lossless = m_exportModeCombo->currentData().toBool();
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HHmmss"));
    const QString outDir = m_outputDir;

    setEditingBusy(true, QStringLiteral("正在分别导出 %1 个时间轴片段…").arg(kept.size()));
    m_editThread = std::thread([this, kept, lossless, stamp, outDir]() {
        bool allSameFile = true;
        for (std::size_t i = 1; i < kept.size(); ++i) {
            if (kept[i].filePath != kept[0].filePath) {
                allSameFile = false;
                break;
            }
        }

        std::string err;
        QString firstOut;
        std::size_t produced = 0;
        bool ok = true;

        if (allSameFile) {
            core::SplitRequest req;
            req.inputPath = kept[0].filePath;
            req.outputDir = toWide(outDir);
            const QFileInfo fi(fromWide(kept[0].filePath));
            req.baseName = toWide(QStringLiteral("%1_part_%2").arg(fi.completeBaseName(), stamp));
            req.losslessStreamCopy = lossless;
            for (const TimelineClip& clip : kept) {
                req.intervalsMs.emplace_back(clip.inMs, clip.outMs);
            }
            std::vector<std::wstring> parts;
            ok = core::MediaEditorEngine::split(
                req, parts,
                [this](int pct) {
                    QMetaObject::invokeMethod(
                        this,
                        [this, pct]() {
                            if (m_progressBar != nullptr) {
                                m_progressBar->setValue(pct);
                            }
                        },
                        Qt::QueuedConnection);
                },
                m_editCancel, &err);
            produced = parts.size();
            if (!parts.empty()) {
                firstOut = fromWide(parts.front());
            }
        } else {
            for (std::size_t i = 0; i < kept.size(); ++i) {
                if (m_editCancel.load(std::memory_order_acquire)) {
                    ok = false;
                    err = "导出已取消";
                    break;
                }
                const QFileInfo fi(fromWide(kept[i].filePath));
                const QString partPath = QDir::toNativeSeparators(
                    QStringLiteral("%1/%2_clip%3_%4.mp4").arg(outDir, fi.completeBaseName()).arg(i + 1).arg(stamp));
                core::TrimRequest tReq;
                tReq.inputPath = kept[i].filePath;
                tReq.outputPath = toWide(partPath);
                tReq.startMs = kept[i].inMs;
                tReq.endMs = kept[i].outMs;
                tReq.losslessStreamCopy = lossless;
                ok = core::MediaEditorEngine::trim(
                    tReq,
                    [this, i, total = kept.size()](int subPct) {
                        const int overall = static_cast<int>((i * 100u + static_cast<std::size_t>(subPct)) / total);
                        QMetaObject::invokeMethod(
                            this,
                            [this, overall]() {
                                if (m_progressBar != nullptr) {
                                    m_progressBar->setValue(std::clamp(overall, 0, 100));
                                }
                            },
                            Qt::QueuedConnection);
                    },
                    m_editCancel, &err);
                if (!ok) {
                    break;
                }
                if (firstOut.isEmpty()) {
                    firstOut = partPath;
                }
                ++produced;
            }
        }

        const QString msg = ok ? QStringLiteral("已导出 %1 段独立视频").arg(produced)
                               : QStringLiteral("分段导出失败：%1").arg(QString::fromStdString(err));
        QMetaObject::invokeMethod(
            this, [this, ok, msg, firstOut]() { finishEditTask(ok, msg, firstOut); }, Qt::QueuedConnection);
    });
}

}  // namespace wpsrecorder::gui
