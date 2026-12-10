#include "FloatingBallWidget.h"

#include <windows.h>

#include <QApplication>
#include <QContextMenuEvent>
#include <QCursor>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QLinearGradient>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>
#include <QScreen>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QToolTip>
#include <QVariantAnimation>

#include <algorithm>
#include <cmath>

#include "WindowInteractionPolicy.h"
#include "common/DynamicApiLoader.h"

namespace wpsrecorder::gui {
namespace {

constexpr int kBallDiameter = kFloatingBallDiameter;
constexpr int kBallMargin = kFloatingBallMargin;
constexpr int kBallZone = kFloatingBallZone;  // 66：收起态窗口宽/高
constexpr int kWindowHeight = kBallZone;
constexpr int kExpandedWidth = kFloatingBallExpandedWidth;  // 224：4 枚按钮展开总宽
constexpr int kCapsuleHeight = 46;
constexpr int kCapsuleRadius = kCapsuleHeight / 2;
constexpr int kButtonSize = kFloatingBallButtonSize;
constexpr int kButtonGap = kFloatingBallButtonGap;
constexpr int kButtonPad = kFloatingBallButtonPad;  // 4×34 + 3×4 + 2×5 = 158 = 展开附加宽度
constexpr int kScreenMargin = 24;
constexpr int kExpandDurationMs = 150;
constexpr int kCollapseDelayMs = 260;
constexpr int kEdgeMargin = 8;
constexpr int kCapsuleButtonCount = kFloatingBallButtonCount;

using SetWindowDisplayAffinityFn = BOOL(WINAPI*)(HWND, DWORD);

}  // namespace

FloatingBallWidget::FloatingBallWidget(QWidget* parent) : QWidget(parent) {
    setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool |
                   Qt::WindowDoesNotAcceptFocus);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setAttribute(Qt::WA_QuitOnClose, false);
    setMouseTracking(true);
    setFixedHeight(kWindowHeight);
    resize(kBallZone, kWindowHeight);
    m_ballLeft = kBallMargin;
    setToolTip(QStringLiteral(
        "WPSRecorder 悬浮球：单击开始/暂停/继续，拖动换位置，悬停展开工具栏，右键更多操作"));
    positionAtDefault();

    m_breathTimer = new QTimer(this);
    m_breathTimer->setInterval(40);
    connect(m_breathTimer, &QTimer::timeout, this, [this]() {
        m_breathPhase += 0.16;
        if (m_breathPhase > 6.283185307179586) {
            m_breathPhase -= 6.283185307179586;
        }
        update();
    });

    m_collapseTimer = new QTimer(this);
    m_collapseTimer->setSingleShot(true);
    m_collapseTimer->setInterval(kCollapseDelayMs);
    connect(m_collapseTimer, &QTimer::timeout, this, [this]() {
        if (!m_dragging) {
            setExpanded(false);
        }
    });

    m_expandAnimation = new QVariantAnimation(this);
    m_expandAnimation->setDuration(kExpandDurationMs);
    m_expandAnimation->setEasingCurve(QEasingCurve::OutCubic);
    connect(m_expandAnimation, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        m_expandProgress = std::clamp(value.toReal(), 0.0, 1.0);
        applyExpansionGeometry();
    });
    connect(m_expandAnimation, &QVariantAnimation::finished, this, [this]() {
        if (!m_expanded) {
            m_expandProgress = 0.0;
            m_ballLeft = kBallMargin;
            applyExpansionGeometry();
        }
        m_hoveredButton = -1;
        update();
    });
}

FloatingBallWidget::~FloatingBallWidget() {
    if (m_trayIcon != nullptr) {
        m_trayIcon->hide();
    }
}

void FloatingBallWidget::positionAtDefault() {
    QScreen* screen = QApplication::primaryScreen();
    if (screen == nullptr) {
        return;
    }
    const QRect available = screen->availableGeometry();
    move(available.right() - kBallZone - kScreenMargin, available.bottom() - kWindowHeight - kScreenMargin);
}

void FloatingBallWidget::applyPolicy(const FloatingBallDecision& decision) {
    m_decision = decision;
    if (m_decision.callDisplayAffinity) {
        applyExcludeFromCapture();
    }
    // allowMonitorAffinity 恒为 false：任何代际都不得调用 WDA_MONITOR
}

void FloatingBallWidget::applyExcludeFromCapture() {
    const auto setAffinity =
        wpsrecorder::common::DynamicApiLoader::resolve<SetWindowDisplayAffinityFn>(L"user32.dll",
                                                                                  "SetWindowDisplayAffinity");
    if (setAffinity == nullptr) {
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    if (hwnd == nullptr) {
        return;
    }
    setAffinity(hwnd, static_cast<DWORD>(FloatingBallPolicy::kExcludeFromCaptureAffinity));
}

void FloatingBallWidget::setRecordingState(bool recording, bool paused) {
    m_recording = recording;
    m_paused = paused;
    if (m_recording && !m_paused) {
        m_breathTimer->start();
    } else {
        m_breathTimer->stop();
    }
    if (!m_recording) {
        m_elapsedSeconds = 0;
    }
    updateTrayMenu();
    update();
}

void FloatingBallWidget::setElapsedSeconds(int seconds) {
    if (m_elapsedSeconds == seconds) {
        return;
    }
    m_elapsedSeconds = seconds;
    update();
}

void FloatingBallWidget::ensureTrayIcon() {
    if (m_trayIcon != nullptr) {
        return;
    }
    m_trayMenu = new QMenu(this);
    m_trayIcon = new QSystemTrayIcon(QIcon(QStringLiteral(":/icons/logo.svg")), this);
    m_trayIcon->setToolTip(QStringLiteral("WPSRecorder 正在录制"));
    m_trayIcon->setContextMenu(m_trayMenu);
    connect(m_trayIcon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::DoubleClick) {
            emit showMainRequested();
        }
    });
    updateTrayMenu();
}

void FloatingBallWidget::updateTrayMenu() {
    if (m_trayMenu == nullptr) {
        return;
    }
    m_trayMenu->clear();
    QAction* showAction = m_trayMenu->addAction(QStringLiteral("显示主控台"));
    connect(showAction, &QAction::triggered, this, &FloatingBallWidget::showMainRequested);
    if (recordingActive()) {
        QAction* pauseAction =
            m_trayMenu->addAction(m_paused ? QStringLiteral("继续录制") : QStringLiteral("暂停录制"));
        connect(pauseAction, &QAction::triggered, this, &FloatingBallWidget::pauseResumeRequested);
        QAction* stopAction = m_trayMenu->addAction(QStringLiteral("停止录制"));
        connect(stopAction, &QAction::triggered, this, &FloatingBallWidget::stopRequested);
    } else {
        QAction* startAction = m_trayMenu->addAction(QStringLiteral("开始录制"));
        connect(startAction, &QAction::triggered, this, &FloatingBallWidget::startRequested);
    }
    m_trayMenu->addSeparator();
    QAction* screenshotAction =
        m_trayMenu->addAction(QStringLiteral("截屏（保存 %1）").arg(m_screenshotFormat));
    connect(screenshotAction, &QAction::triggered, this, &FloatingBallWidget::screenshotRequested);
    QAction* quitAction = m_trayMenu->addAction(QStringLiteral("退出 WPSRecorder"));
    connect(quitAction, &QAction::triggered, this, &FloatingBallWidget::quitRequested);
}

void FloatingBallWidget::setScreenshotFormatLabel(const QString& format) {
    const QString upper = format.trimmed().toUpper();
    m_screenshotFormat = (upper == QStringLiteral("JPG") || upper == QStringLiteral("BMP"))
                             ? upper
                             : QStringLiteral("PNG");
    updateTrayMenu();
}

void FloatingBallWidget::setExpandedImmediateForTest(bool expandLeft) {
    m_expandAnimation->stop();
    m_collapseTimer->stop();
    m_expanded = true;
    m_expandLeft = expandLeft;
    m_expandProgress = 1.0;
    m_ballLeft = expandLeft ? (kExpandedWidth - kBallZone + kBallMargin) : kBallMargin;
    resize(kExpandedWidth, kWindowHeight);
    update();
}

void FloatingBallWidget::refreshTrayVisibility() {
    const bool needTray = m_mainWindowHidden || m_trayFallbackActive;
    if (!needTray) {
        if (m_trayIcon != nullptr) {
            m_trayIcon->hide();
        }
        return;
    }
    ensureTrayIcon();
    if (m_trayIcon != nullptr) {
        m_trayIcon->show();
    }
}

void FloatingBallWidget::setMainWindowHidden(bool hidden) {
    m_mainWindowHidden = hidden;
    refreshTrayVisibility();
    updateTrayMenu();
}

void FloatingBallWidget::setTrayFallbackActive(bool active) {
    m_trayFallbackActive = active;
    if (active) {
        refreshTrayVisibility();
        collapseImmediately();
        hide();
        return;
    }
    refreshTrayVisibility();
    if (m_userVisible) {
        show();
    }
}

void FloatingBallWidget::setUserVisible(bool visible) {
    m_userVisible = visible;
    if (!visible) {
        collapseImmediately();
        hide();
        return;
    }
    show();
}

void FloatingBallWidget::setAnnotationActive(bool active) {
    if (m_annotationActive == active) {
        return;
    }
    m_annotationActive = active;
    update();
}

bool FloatingBallWidget::nativeEvent(const QByteArray& eventType, void* message, long* result) {
    if (eventType == QByteArrayLiteral("windows_generic_MSG") ||
        eventType == QByteArrayLiteral("windows_dispatcher_MSG")) {
        auto* msg = static_cast<MSG*>(message);
        if (msg != nullptr && msg->message == WM_MOUSEACTIVATE) {
            // 点击/拖动悬浮球时既不激活自身，也不拉起主控台
            *result = MA_NOACTIVATE;
            return true;
        }
    }
    return QWidget::nativeEvent(eventType, message, result);
}

QRect FloatingBallWidget::ballRect() const {
    return QRect(m_ballLeft, kBallMargin, kBallDiameter, kBallDiameter);
}

QRect FloatingBallWidget::capsuleButtonRect(int index) const {
    const int base = m_expandLeft ? 0 : kBallZone;  // 另一侧 66px 永远留给蓝球
    const int x = base + kButtonPad + index * (kButtonSize + kButtonGap);
    const int y = (kWindowHeight - kButtonSize) / 2;
    return QRect(x, y, kButtonSize, kButtonSize);
}

int FloatingBallWidget::capsuleButtonAt(const QPoint& local) const {
    if (!m_expanded || m_expandProgress < 0.35) {
        return -1;
    }
    for (int index = 0; index < kCapsuleButtonCount; ++index) {
        if (capsuleButtonRect(index).contains(local)) {
            return index;
        }
    }
    return -1;
}

void FloatingBallWidget::setExpanded(bool expanded) {
    if (m_expanded == expanded) {
        return;
    }
    m_expanded = expanded;
    if (m_collapseTimer != nullptr) {
        m_collapseTimer->stop();
    }
    if (expanded) {
        // 仅在收起静止态记录锚点：动画进行中反复进出绝不覆盖，杜绝贴右缘快进快出漂移
        if (m_expandProgress <= 0.0) {
            m_anchorWindowX = x();
        }
        QScreen* screen = QGuiApplication::screenAt(
            QPoint(m_anchorWindowX + kBallMargin + kBallDiameter / 2, y() + kWindowHeight / 2));
        if (screen == nullptr) {
            screen = QApplication::primaryScreen();
        }
        if (screen != nullptr) {
            const QRect area = screen->availableGeometry();
            const FloatingBallExpandedLayout layout =
                computeExpandedLayout(m_anchorWindowX + kBallMargin, area.left(), area.right() + 1, kBallZone,
                                      kExpandedWidth, kEdgeMargin);
            m_expandLeft = layout.expandLeft;
        } else {
            m_expandLeft = false;
        }
    }
    m_expandAnimation->stop();
    m_expandAnimation->setStartValue(m_expandProgress);
    m_expandAnimation->setEndValue(expanded ? 1.0 : 0.0);
    m_expandAnimation->start();
}

void FloatingBallWidget::collapseImmediately() {
    if (m_expandAnimation != nullptr) {
        m_expandAnimation->stop();
    }
    if (m_collapseTimer != nullptr) {
        m_collapseTimer->stop();
    }
    if (m_expandProgress > 0.0) {
        // 以球当前屏幕位置反推收起态窗口 X，保证瞬时收起时圆球不跳位
        m_anchorWindowX = x() + m_ballLeft - kBallMargin;
    }
    m_expanded = false;
    m_expandProgress = 0.0;
    m_expandLeft = false;
    m_ballLeft = kBallMargin;
    m_hoveredButton = -1;
    m_pressedButton = -1;
    setGeometry(m_anchorWindowX, y(), kBallZone, kWindowHeight);
    update();
}

void FloatingBallWidget::applyExpansionGeometry() {
    const int extra = kExpandedWidth - kBallZone;
    const int width = kBallZone + static_cast<int>(std::lround(extra * m_expandProgress));
    const int targetX = m_expandLeft ? m_anchorWindowX - extra : m_anchorWindowX;
    const int windowX = m_anchorWindowX + static_cast<int>(std::lround((targetX - m_anchorWindowX) * m_expandProgress));
    m_ballLeft = kBallMargin;
    if (m_expandLeft) {
        m_ballLeft += static_cast<int>(std::lround(extra * m_expandProgress));
    }
    setGeometry(windowX, y(), width, kWindowHeight);
    update();
}

QString FloatingBallWidget::timeText() const {
    if (!recordingActive()) {
        return QStringLiteral("--:--");
    }
    const int total = std::max(0, m_elapsedSeconds);
    if (total >= 3600) {
        return QStringLiteral("%1:%2")
            .arg(total / 3600, 2, 10, QLatin1Char('0'))
            .arg((total / 60) % 60, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2")
        .arg(total / 60, 2, 10, QLatin1Char('0'))
        .arg(total % 60, 2, 10, QLatin1Char('0'));
}

void FloatingBallWidget::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    // 深灰磨砂一体化胶囊底板（与主控台深色科技面板同语言）
    if (m_expandProgress > 0.01) {
        const QRectF capsule(0.5, (kWindowHeight - kCapsuleHeight) / 2.0 + 0.5, width() - 1.0,
                             kCapsuleHeight - 1.0);
        painter.setPen(QPen(QColor(0x34, 0x3F, 0x52), 1.0));
        painter.setBrush(QColor(0x1E, 0x24, 0x30));
        painter.drawRoundedRect(capsule, kCapsuleRadius, kCapsuleRadius);
    }

    // 深空金属底盘：顶部 #262D3B → 底部 #181D26 + 1.5px 暗银描边
    const QRectF ball = ballRect();
    QLinearGradient gradient(ball.topLeft(), ball.bottomLeft());
    gradient.setColorAt(0.0, QColor(0x26, 0x2D, 0x3B));
    gradient.setColorAt(1.0, QColor(0x18, 0x1D, 0x26));
    painter.setPen(QPen(QColor(0x33, 0x3D, 0x4F), 1.5));
    painter.setBrush(gradient);
    painter.drawEllipse(ball.adjusted(0.75, 0.75, -0.75, -0.75));

    // 内圈状态光环：Idle 科技冷蓝 / Recording 珊瑚红呼吸 / Paused 琥珀橙
    const QRectF ringRect = ball.adjusted(3.0, 3.0, -3.0, -3.0);
    if (m_recording && !m_paused) {
        const qreal breath = 0.5 + 0.5 * std::sin(m_breathPhase);
        QColor ring(0xEF, 0x44, 0x44);
        ring.setAlphaF(0.55 + 0.45 * breath);
        painter.setPen(QPen(ring, 2.5));
    } else {
        painter.setPen(QPen(QColor(m_paused ? 0xF5 : 0x3B, m_paused ? 0x9E : 0x82, m_paused ? 0x0B : 0xF6), 2.5));
    }
    painter.setBrush(Qt::NoBrush);
    painter.drawEllipse(ringRect);

    // 录制中左上角小红点
    if (m_recording && !m_paused) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0xEF, 0x44, 0x44));
        painter.drawEllipse(QPointF(ball.left() + 12.0, ball.top() + 12.0), 3.0, 3.0);
    }

    // 球心白色等宽时间文本：Idle --:-- / 录制 MM:SS / 暂停 MM:SS + 底部暂停指示条
    QFont timeFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    timeFont.setPixelSize(14);
    timeFont.setBold(true);
    painter.setFont(timeFont);
    painter.setPen(QColor(0xF8, 0xFA, 0xFC));
    painter.drawText(ball, Qt::AlignCenter, timeText());
    if (m_paused) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0xF5, 0x9E, 0x0B));
        painter.drawRoundedRect(QRectF(ball.center().x() - 5.0, ball.bottom() - 10.0, 3.0, 5.0), 1.0, 1.0);
        painter.drawRoundedRect(QRectF(ball.center().x() + 2.0, ball.bottom() - 10.0, 3.0, 5.0), 1.0, 1.0);
    }

    // 胶囊 4 枚圆形矢量图标按钮：播放/暂停/继续、停止、屏幕标注画板、快速截屏
    if (m_expandProgress > 0.35) {
        painter.setOpacity(m_expandProgress);
        for (int index = 0; index < kCapsuleButtonCount; ++index) {
            const QRect rect = capsuleButtonRect(index);
            if (m_pressedButton == index || m_hoveredButton == index || (index == 2 && m_annotationActive)) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(index == 2 && m_annotationActive ? QColor(0x3B, 0x82, 0xF6)
                                                                  : QColor(0x2B, 0x35, 0x48));
                painter.drawEllipse(rect);
            }
            QColor iconColor(0xE5, 0xE7, 0xEB);
            if (index == 0 && !recordingActive()) {
                iconColor = QColor(0x3B, 0x82, 0xF6);  // Idle：主控台同色强调录制
            } else if (index == 1) {
                iconColor = recordingActive() ? QColor(0xEF, 0x44, 0x44) : QColor(0x4B, 0x55, 0x63);
            } else if (index == 2 && m_annotationActive) {
                iconColor = QColor(0xFF, 0xFF, 0xFF);
            }
            painter.setPen(Qt::NoPen);
            painter.setBrush(iconColor);
            const QPointF center = rect.center();
            if (index == 0) {
                if (m_recording && !m_paused) {
                    painter.drawRoundedRect(QRectF(center.x() - 6.0, center.y() - 6.0, 4.5, 12.0), 1.5, 1.5);
                    painter.drawRoundedRect(QRectF(center.x() + 1.5, center.y() - 6.0, 4.5, 12.0), 1.5, 1.5);
                } else {
                    QPolygonF triangle;
                    triangle << QPointF(center.x() - 5.0, center.y() - 7.0) << QPointF(center.x() + 7.0, center.y())
                             << QPointF(center.x() - 5.0, center.y() + 7.0);
                    painter.drawPolygon(triangle);
                }
            } else if (index == 1) {
                painter.drawRoundedRect(QRectF(center.x() - 6.0, center.y() - 6.0, 12.0, 12.0), 2.5, 2.5);
            } else if (index == 2) {
                // 画板：外框 + 笔尖
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(iconColor, 1.6));
                painter.drawRoundedRect(QRectF(center.x() - 7.0, center.y() - 6.0, 14.0, 12.0), 2.0, 2.0);
                painter.setPen(Qt::NoPen);
                painter.setBrush(iconColor);
                QPolygonF pencil;
                pencil << QPointF(center.x() - 3.0, center.y() + 3.0) << QPointF(center.x() - 1.0, center.y() - 1.0)
                       << QPointF(center.x() + 3.0, center.y() - 4.0) << QPointF(center.x() + 1.0, center.y() + 1.0);
                painter.drawPolygon(pencil);
            } else if (index == 3) {
                // 快速截屏：矢量相机机身 + 顶部取景器凸起 + 中央镜头圆环 + 右上快门点
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(iconColor, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                painter.drawRoundedRect(QRectF(center.x() - 7.5, center.y() - 4.2, 15.0, 10.6), 2.2, 2.2);
                QPolygonF finder;
                finder << QPointF(center.x() - 3.6, center.y() - 4.2) << QPointF(center.x() - 2.2, center.y() - 6.8)
                       << QPointF(center.x() + 2.2, center.y() - 6.8) << QPointF(center.x() + 3.6, center.y() - 4.2);
                painter.drawPolyline(finder);
                painter.drawEllipse(QPointF(center.x(), center.y() + 1.1), 3.1, 3.1);
                painter.setPen(Qt::NoPen);
                painter.setBrush(iconColor);
                painter.drawEllipse(QPointF(center.x() + 4.8, center.y() - 1.7), 1.0, 1.0);
            }
        }
        painter.setOpacity(1.0);
    }
}

int FloatingBallWidget::dragThreshold() const {
    return std::max(5, QApplication::startDragDistance());
}

void FloatingBallWidget::clampToVisibleArea() {
    QScreen* screen = QGuiApplication::screenAt(frameGeometry().center());
    if (screen == nullptr) {
        screen = QApplication::primaryScreen();
    }
    if (screen == nullptr) {
        return;
    }
    const QRect area = screen->availableGeometry();
    const IntPoint clamped =
        clampFloatingBallToArea(x(), y(), width(), height(), area.x(), area.y(), area.width(), area.height());
    move(clamped.x, clamped.y);
    m_anchorWindowX = clamped.x;
}

void FloatingBallWidget::enterEvent(QEvent* event) {
    if (m_collapseTimer != nullptr) {
        m_collapseTimer->stop();
    }
    if (m_userVisible && !m_trayFallbackActive) {
        setExpanded(true);
    }
    QWidget::enterEvent(event);
}

void FloatingBallWidget::leaveEvent(QEvent* event) {
    if (m_expanded && !m_dragging && m_collapseTimer != nullptr) {
        m_collapseTimer->start(kCollapseDelayMs);  // 260ms 防抖收起
    }
    QWidget::leaveEvent(event);
}

void FloatingBallWidget::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    const int button = capsuleButtonAt(event->pos());
    if (button >= 0) {
        m_pressedButton = button;
        update();
        event->accept();
        return;
    }
    if (ballRect().contains(event->pos())) {
        m_dragging = true;
        m_hasDragged = false;
        m_dragStartGlobalPos = event->globalPos();
        // 统一以「球窗口（收起态）左上角」为基准记录偏移：收起态恰好等于 frameGeometry().topLeft()，
        // 展开态则自动扣除球在胶囊内的位移，拖动开始瞬时收起时不再出现 kBallMargin 的 6px 微跳
        const QPoint ballZoneOrigin(x() + m_ballLeft - kBallMargin, y());
        m_dragOffset = event->globalPos() - ballZoneOrigin;
    }
    event->accept();
}

void FloatingBallWidget::mouseMoveEvent(QMouseEvent* event) {
    if (m_pressedButton >= 0) {
        const int hovered = capsuleButtonAt(event->pos());
        if (hovered != m_hoveredButton) {
            m_hoveredButton = hovered;
            update();
        }
        event->accept();
        return;
    }
    if (!m_dragging) {
        if (m_expanded) {
            const int hovered = capsuleButtonAt(event->pos());
            if (hovered != m_hoveredButton) {
                m_hoveredButton = hovered;
                update();
            }
        }
        QWidget::mouseMoveEvent(event);
        return;
    }
    if (!m_hasDragged) {
        const QPoint delta = event->globalPos() - m_dragStartGlobalPos;
        if (!isDragGesture(delta.x(), delta.y(), dragThreshold())) {
            event->accept();
            return;  // 未超过阈值：按住不动，避免手抖吃掉单击
        }
        m_hasDragged = true;
        collapseImmediately();  // 开始拖动立即收起胶囊，避免拖影
    }
    move(event->globalPos() - m_dragOffset);
    event->accept();
}

void FloatingBallWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        if (m_pressedButton >= 0) {
            const int pressed = m_pressedButton;
            m_pressedButton = -1;
            if (pressed == capsuleButtonAt(event->pos())) {
                triggerCapsuleButton(pressed);
            }
            update();
            event->accept();
            return;
        }
        const bool wasDragged = m_hasDragged;
        m_dragging = false;
        m_hasDragged = false;
        if (wasDragged) {
            clampToVisibleArea();  // 松手即钉回可见区，防止拖出屏幕找不回
        } else if (ballRect().contains(event->pos())) {
            triggerBallAction();
        }
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void FloatingBallWidget::triggerCapsuleButton(int index) {
    if (index == 0) {
        if (recordingActive()) {
            emit pauseResumeRequested();
        } else {
            emit startRequested();
        }
    } else if (index == 1) {
        if (recordingActive()) {
            emit stopRequested();
        }
    } else if (index == 2) {
        emit annotationToggleRequested();
    } else if (index == 3) {
        emit screenshotRequested();
    }
}

void FloatingBallWidget::triggerBallAction() {
    if (recordingActive()) {
        emit pauseResumeRequested();
    } else {
        emit startRequested();
    }
}

void FloatingBallWidget::mouseDoubleClickEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        // 铁律：双击悬浮球绝不唤起主控台（只有右键菜单/托盘/热键才允许）
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void FloatingBallWidget::contextMenuEvent(QContextMenuEvent* event) {
    showContextMenu(event->globalPos());
    event->accept();
}

void FloatingBallWidget::showContextMenu(const QPoint& globalPos) {
    QMenu menu;  // 顶层弹出菜单：不挂父窗口，点外部可正常收起
    QAction* showAction = menu.addAction(QStringLiteral("显示主控台"));
    QAction* screenshotAction = menu.addAction(QStringLiteral("截屏（保存 %1）").arg(m_screenshotFormat));
    QAction* annotationAction = menu.addAction(QStringLiteral("屏幕标注画板（Ctrl+Alt+D）"));
    QAction* hideAction = menu.addAction(QStringLiteral("隐藏悬浮球"));
    menu.addSeparator();
    QAction* quitAction = menu.addAction(QStringLiteral("退出程序"));

    QAction* chosen = menu.exec(globalPos);
    if (chosen == showAction) {
        emit showMainRequested();
    } else if (chosen == screenshotAction) {
        emit screenshotRequested();
    } else if (chosen == annotationAction) {
        emit annotationToggleRequested();
    } else if (chosen == hideAction) {
        emit hideBallRequested();  // 由主控台同步隐藏并持久化 ui/showFloatingBall=false
    } else if (chosen == quitAction) {
        emit quitRequested();
    }
}

}  // namespace wpsrecorder::gui
