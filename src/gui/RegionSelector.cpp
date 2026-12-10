#include "RegionSelector.h"

#include <windows.h>

#include <QCursor>
#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPen>
#include <QPixmap>
#include <QRect>
#include <QScreen>
#include <QString>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace wpsrecorder::gui {
namespace {

constexpr int kDefaultWidth = 640;
constexpr int kDefaultHeight = 480;
constexpr int kMinimumSize = 64;
constexpr int kDragStartThreshold = 4;
constexpr int kHandleSize = 8;
constexpr int kEdgeTolerance = 5;
constexpr int kButtonWidth = 120;
constexpr int kButtonHeight = 36;
constexpr int kHintBarHeight = 28;
constexpr int kEdgePadding = 8;

const QColor kDimColor(0, 0, 0, 120);
const QColor kFallbackBg(18, 22, 29);
const QColor kBorderColor(229, 72, 77);
const QColor kTextColor(231, 237, 247);
const QColor kHintTextColor(204, 214, 228);
const QColor kPanelColor(15, 17, 21, 232);

const QString& hintBarText() {
    static const QString kText = QStringLiteral(
        "拖动边框/角调整 · 拖动内部移动 · 方向键微调（Shift+方向键移动10格） · 回车确认选区并返回主控台");
    return kText;
}

struct MonitorQuery {
    QString deviceName;
    RECT physicalRect = {};
    bool found = false;
};

BOOL CALLBACK queryMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM param) {
    auto* query = reinterpret_cast<MonitorQuery*>(param);
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    const QString name = QString::fromWCharArray(info.szDevice);
    if (name.compare(query->deviceName, Qt::CaseInsensitive) == 0) {
        query->physicalRect = info.rcMonitor;
        query->found = true;
        return FALSE;
    }
    return TRUE;
}

core::RectI queryScreenPhysicalRect(QScreen* screen) {
    core::RectI result;
    if (screen == nullptr) {
        return result;
    }
    MonitorQuery query;
    query.deviceName = screen->name();
    EnumDisplayMonitors(nullptr, nullptr, queryMonitorProc, reinterpret_cast<LPARAM>(&query));
    if (query.found) {
        result.x = static_cast<int>(query.physicalRect.left);
        result.y = static_cast<int>(query.physicalRect.top);
        result.width = static_cast<int>(query.physicalRect.right - query.physicalRect.left);
        result.height = static_cast<int>(query.physicalRect.bottom - query.physicalRect.top);
        return result;
    }
    const qreal dpr = std::max<qreal>(1.0, screen->devicePixelRatio());
    const QRect geo = screen->geometry();
    result.x = qRound(geo.x() * dpr);
    result.y = qRound(geo.y() * dpr);
    result.width = qRound(geo.width() * dpr);
    result.height = qRound(geo.height() * dpr);
    return result;
}

QPixmap grabPhysicalRect(const core::RectI& physicalRect, qreal dpr) {
    if (physicalRect.width <= 0 || physicalRect.height <= 0) {
        return QPixmap();
    }
    HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return QPixmap();
    }
    HDC memDc = CreateCompatibleDC(screenDc);
    if (memDc == nullptr) {
        ReleaseDC(nullptr, screenDc);
        return QPixmap();
    }

    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = physicalRect.width;
    info.bmiHeader.biHeight = -physicalRect.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    QImage image;
    if (dib != nullptr && bits != nullptr) {
        HBITMAP old = static_cast<HBITMAP>(SelectObject(memDc, dib));
        if (BitBlt(memDc, 0, 0, physicalRect.width, physicalRect.height, screenDc, physicalRect.x,
                   physicalRect.y, SRCCOPY)) {
            image = QImage(physicalRect.width, physicalRect.height, QImage::Format_RGB32);
            if (!image.isNull()) {
                const int stride = physicalRect.width * 4;
                const auto* src = static_cast<const std::uint8_t*>(bits);
                for (int row = 0; row < physicalRect.height; ++row) {
                    std::memcpy(image.scanLine(row),
                                src + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride),
                                static_cast<std::size_t>(stride));
                }
            }
        }
        SelectObject(memDc, old);
    }
    if (dib != nullptr) {
        DeleteObject(dib);
    }
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);

    if (image.isNull()) {
        return QPixmap();
    }
    QPixmap pixmap = QPixmap::fromImage(image);
    pixmap.setDevicePixelRatio(dpr);
    return pixmap;
}

}  // namespace

// 单屏独立遮罩窗口：坐标 100% 为本屏局部逻辑像素，原生绑定本屏 DPR，彻底消灭多屏异构 DPI 偏移
class RegionScreenOverlay final : public QWidget {
public:
    RegionScreenOverlay(RegionSelector* coordinator, QScreen* screen)
        : QWidget(nullptr), m_coordinator(coordinator), m_screen(screen) {
        setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
        setAttribute(Qt::WA_QuitOnClose, false);
        setCursor(Qt::CrossCursor);
        setMouseTracking(true);

        m_logicalGeo = screen != nullptr ? screen->geometry() : QRect(0, 0, 1920, 1080);
        m_dpr = screen != nullptr ? std::max<qreal>(1.0, screen->devicePixelRatio()) : 1.0;
        m_physicalMonitor = queryScreenPhysicalRect(screen);

        m_bright = grabPhysicalRect(m_physicalMonitor, m_dpr);
        if (!m_bright.isNull()) {
            m_dimmed = m_bright;
            QPainter dimPainter(&m_dimmed);
            dimPainter.fillRect(QRect(0, 0, m_logicalGeo.width() + 2, m_logicalGeo.height() + 2), kDimColor);
            dimPainter.end();
        }
        setGeometry(m_logicalGeo);
        if (windowHandle() != nullptr && screen != nullptr) {
            windowHandle()->setScreen(screen);
        }
    }

    void setInitialDefaultSelection() {
        const QRect bounds = rect();
        QRect sel(0, 0, std::min(kDefaultWidth, bounds.width()), std::min(kDefaultHeight, bounds.height()));
        sel.moveCenter(bounds.center());
        m_selection = clampSelection(sel);
        m_promptVisible = false;
        m_dragMode = DragMode::None;
        update();
    }

    void clearSelectionAndPrompt() {
        m_selection = QRect();
        m_promptVisible = false;
        m_dragMode = DragMode::None;
        m_hasDragged = false;
        setCursor(Qt::CrossCursor);
        update();
    }

    void releaseSnapshots() {
        m_bright = QPixmap();
        m_dimmed = QPixmap();
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        const QRect dirty = event != nullptr ? event->rect() : rect();
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, false);
        painter.setClipRect(dirty);

        if (!m_dimmed.isNull()) {
            painter.drawPixmap(rect(), m_dimmed);
        } else {
            painter.fillRect(dirty, kFallbackBg);
        }

        const QRect sel = m_selection.intersected(rect());
        if (!sel.isEmpty()) {
            if (!m_bright.isNull()) {
                painter.save();
                painter.setClipRect(sel.intersected(dirty));
                painter.drawPixmap(rect(), m_bright);
                painter.restore();
            }

            QPen borderPen(kBorderColor, 2, Qt::DashLine);
            borderPen.setDashPattern({5, 3});
            painter.setPen(borderPen);
            painter.setBrush(Qt::NoBrush);
            painter.drawRect(sel.adjusted(0, 0, -1, -1));

            for (int index = 0; index < 8; ++index) {
                painter.setPen(QPen(kBorderColor, 1));
                painter.setBrush(kBorderColor);
                painter.drawRect(handleRect(sel, index));
            }

            const core::RectI physical = localSelectionToPhysical(sel);
            const QString sizeText = QStringLiteral("%1 × %2").arg(physical.width).arg(physical.height);
            const QRect badge = sizeBadgeRect(sel);
            painter.setPen(Qt::NoPen);
            painter.setBrush(kPanelColor);
            painter.drawRoundedRect(badge, 4, 4);
            painter.setPen(kTextColor);
            painter.drawText(badge, Qt::AlignCenter, sizeText);

            if (m_dragMode != DragMode::NewSelection) {
                const QRect hint = hintBarRect(sel);
                painter.setPen(Qt::NoPen);
                painter.setBrush(kPanelColor);
                painter.drawRoundedRect(hint, 6, 6);
                painter.setPen(kHintTextColor);
                painter.drawText(hint, Qt::AlignCenter, hintBarText());

                const QRect button = startButtonRect(sel);
                painter.setPen(Qt::NoPen);
                painter.setBrush(kBorderColor);
                painter.drawRoundedRect(button, 6, 6);
                painter.setPen(Qt::white);
                QFont buttonFont = painter.font();
                buttonFont.setBold(true);
                painter.setFont(buttonFont);
                painter.drawText(button, Qt::AlignCenter, QStringLiteral("确认框选"));
            }
        }

        if (m_promptVisible) {
            const QString prompt = QStringLiteral("按住鼠标左键拖拽，框选要录制的区域");
            QFont promptFont = painter.font();
            promptFont.setPixelSize(22);
            promptFont.setBold(true);
            painter.setFont(promptFont);
            const QFontMetrics metrics(promptFont);
            const int boxW = std::min(metrics.horizontalAdvance(prompt) + 56, std::max(240, width() - 24));
            const int boxH = 62;
            const QRect promptRect((width() - boxW) / 2, (height() - boxH) / 2, boxW, boxH);
            painter.setPen(Qt::NoPen);
            painter.setBrush(kPanelColor);
            painter.drawRoundedRect(promptRect, 8, 8);
            painter.setPen(kTextColor);
            painter.drawText(promptRect, Qt::AlignCenter, prompt);
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::RightButton) {
            m_coordinator->onOverlayCancel();
            return;
        }
        if (event->button() != Qt::LeftButton) {
            return;
        }
        activateWindow();
        setFocus(Qt::MouseFocusReason);
        m_coordinator->onOverlayActivated(this);

        const QPoint pos = event->pos();
        const QRect sel = m_selection.intersected(rect());
        if (!sel.isEmpty() && startButtonRect(sel).contains(pos)) {
            commitSelection();
            return;
        }

        m_pressPos = pos;
        m_pressSelection = sel;
        m_hasDragged = false;

        const DragMode hit = hitTest(sel, pos);
        if (hit != DragMode::None) {
            m_dragMode = hit;
            m_promptVisible = false;
        } else {
            // 点击框外：清空选框（绝不生成 1x1），并在本屏正中央显示拖拽提示
            m_dragMode = DragMode::NewSelection;
            m_selection = QRect();
            m_promptVisible = true;
        }
        updateHoverCursor(pos);
        update();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const QPoint pos = event->pos();
        if (m_dragMode == DragMode::None) {
            updateHoverCursor(pos);
            return;
        }

        const QPoint delta = pos - m_pressPos;
        if (m_dragMode == DragMode::NewSelection) {
            if (!m_hasDragged && std::abs(delta.x()) < kDragStartThreshold &&
                std::abs(delta.y()) < kDragStartThreshold) {
                return;
            }
            m_hasDragged = true;
            m_promptVisible = false;
            m_selection = QRect(m_pressPos, pos).normalized().intersected(rect());
            update();
            return;
        }

        m_hasDragged = true;
        QRect next = m_pressSelection;
        const int minW = std::min(kMinimumSize, width());
        const int minH = std::min(kMinimumSize, height());
        switch (m_dragMode) {
            case DragMode::Move:
                next = m_pressSelection.translated(delta);
                break;
            case DragMode::ResizeLeft:
                next.setLeft(std::clamp(next.left() + delta.x(), 0, next.right() - minW + 1));
                break;
            case DragMode::ResizeRight:
                next.setRight(std::clamp(next.right() + delta.x(), next.left() + minW - 1, width() - 1));
                break;
            case DragMode::ResizeTop:
                next.setTop(std::clamp(next.top() + delta.y(), 0, next.bottom() - minH + 1));
                break;
            case DragMode::ResizeBottom:
                next.setBottom(std::clamp(next.bottom() + delta.y(), next.top() + minH - 1, height() - 1));
                break;
            case DragMode::ResizeTopLeft:
                next.setLeft(std::clamp(next.left() + delta.x(), 0, next.right() - minW + 1));
                next.setTop(std::clamp(next.top() + delta.y(), 0, next.bottom() - minH + 1));
                break;
            case DragMode::ResizeTopRight:
                next.setRight(std::clamp(next.right() + delta.x(), next.left() + minW - 1, width() - 1));
                next.setTop(std::clamp(next.top() + delta.y(), 0, next.bottom() - minH + 1));
                break;
            case DragMode::ResizeBottomLeft:
                next.setLeft(std::clamp(next.left() + delta.x(), 0, next.right() - minW + 1));
                next.setBottom(std::clamp(next.bottom() + delta.y(), next.top() + minH - 1, height() - 1));
                break;
            case DragMode::ResizeBottomRight:
                next.setRight(std::clamp(next.right() + delta.x(), next.left() + minW - 1, width() - 1));
                next.setBottom(std::clamp(next.bottom() + delta.y(), next.top() + minH - 1, height() - 1));
                break;
            default:
                break;
        }
        m_selection = clampSelection(next);
        update();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() != Qt::LeftButton || m_dragMode == DragMode::None) {
            return;
        }
        if (m_dragMode == DragMode::NewSelection) {
            if (!m_hasDragged || m_selection.width() < kMinimumSize || m_selection.height() < kMinimumSize) {
                m_selection = QRect();
                m_promptVisible = true;
            } else {
                m_selection = clampSelection(m_selection);
                m_promptVisible = false;
            }
        }
        m_dragMode = DragMode::None;
        m_hasDragged = false;
        updateHoverCursor(event->pos());
        update();
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (event->key() == Qt::Key_Escape) {
            m_coordinator->onOverlayCancel();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (!m_selection.isEmpty()) {
                commitSelection();
                event->accept();
            }
            return;
        }
        if (m_selection.isEmpty()) {
            QWidget::keyPressEvent(event);
            return;
        }
        const int step = (event->modifiers() & Qt::ShiftModifier) != 0 ? 10 : 1;
        QRect next = m_selection;
        switch (event->key()) {
            case Qt::Key_Left: next.translate(-step, 0); break;
            case Qt::Key_Right: next.translate(step, 0); break;
            case Qt::Key_Up: next.translate(0, -step); break;
            case Qt::Key_Down: next.translate(0, step); break;
            default:
                QWidget::keyPressEvent(event);
                return;
        }
        m_selection = clampSelection(next);
        update();
        event->accept();
    }

    void leaveEvent(QEvent*) override {
        if (m_dragMode == DragMode::None) {
            setCursor(Qt::CrossCursor);
        }
    }

private:
    enum class DragMode {
        None = 0,
        Move,
        NewSelection,
        ResizeLeft,
        ResizeRight,
        ResizeTop,
        ResizeBottom,
        ResizeTopLeft,
        ResizeTopRight,
        ResizeBottomLeft,
        ResizeBottomRight,
    };

    QRect clampSelection(const QRect& sel) const {
        const QRect bounds = rect();
        const int minW = std::min(kMinimumSize, bounds.width());
        const int minH = std::min(kMinimumSize, bounds.height());
        QRect clamped = sel;
        clamped.setWidth(std::clamp(clamped.width(), minW, bounds.width()));
        clamped.setHeight(std::clamp(clamped.height(), minH, bounds.height()));
        if (clamped.right() > bounds.right()) clamped.moveRight(bounds.right());
        if (clamped.bottom() > bounds.bottom()) clamped.moveBottom(bounds.bottom());
        if (clamped.left() < bounds.left()) clamped.moveLeft(bounds.left());
        if (clamped.top() < bounds.top()) clamped.moveTop(bounds.top());
        return clamped;
    }

    QRect handleRect(const QRect& sel, int index) const {
        const int half = kHandleSize / 2;
        const int l = sel.left(), r = sel.right(), t = sel.top(), b = sel.bottom();
        const QPoint centers[8] = {
            QPoint(l, t), QPoint((l + r) / 2, t), QPoint(r, t),
            QPoint(l, b), QPoint((l + r) / 2, b), QPoint(r, b),
            QPoint(l, (t + b) / 2), QPoint(r, (t + b) / 2),
        };
        const QPoint c = centers[std::clamp(index, 0, 7)];
        return QRect(c.x() - half, c.y() - half, kHandleSize, kHandleSize);
    }

    DragMode hitTest(const QRect& sel, const QPoint& pos) const {
        if (sel.isEmpty()) {
            return DragMode::None;
        }
        static const DragMode kHandleModes[8] = {
            DragMode::ResizeTopLeft, DragMode::ResizeTop, DragMode::ResizeTopRight,
            DragMode::ResizeBottomLeft, DragMode::ResizeBottom, DragMode::ResizeBottomRight,
            DragMode::ResizeLeft, DragMode::ResizeRight,
        };
        for (int i = 0; i < 8; ++i) {
            if (handleRect(sel, i).adjusted(-4, -4, 4, 4).contains(pos)) {
                return kHandleModes[i];
            }
        }
        const bool inX = pos.x() >= sel.left() - kEdgeTolerance && pos.x() <= sel.right() + kEdgeTolerance;
        const bool inY = pos.y() >= sel.top() - kEdgeTolerance && pos.y() <= sel.bottom() + kEdgeTolerance;
        if (inX && std::abs(pos.y() - sel.top()) <= kEdgeTolerance) return DragMode::ResizeTop;
        if (inX && std::abs(pos.y() - sel.bottom()) <= kEdgeTolerance) return DragMode::ResizeBottom;
        if (inY && std::abs(pos.x() - sel.left()) <= kEdgeTolerance) return DragMode::ResizeLeft;
        if (inY && std::abs(pos.x() - sel.right()) <= kEdgeTolerance) return DragMode::ResizeRight;
        if (sel.contains(pos)) return DragMode::Move;
        return DragMode::None;
    }

    QRect sizeBadgeRect(const QRect& sel) const {
        const int w = 136, h = 24;
        const int x = std::clamp(sel.left(), kEdgePadding, std::max(kEdgePadding, width() - w - kEdgePadding));
        int y = sel.top() - h - 6;
        if (y < kEdgePadding) {
            y = std::clamp(sel.top() + 6, kEdgePadding, std::max(kEdgePadding, height() - h - kEdgePadding));
        }
        return QRect(x, y, w, h);
    }

    QRect hintBarRect(const QRect& sel) const {
        const QFontMetrics metrics(font());
        const int desiredW = metrics.horizontalAdvance(hintBarText()) + 32;
        const int barW = std::min(desiredW, std::max(220, width() - kEdgePadding * 2));
        const int x = std::clamp(sel.center().x() - barW / 2, kEdgePadding,
                                 std::max(kEdgePadding, width() - barW - kEdgePadding));
        const int belowNeed = 8 + kHintBarHeight + 8 + kButtonHeight + kEdgePadding;
        int y = sel.bottom() + 8;
        if (sel.bottom() + belowNeed > height()) {
            const int aboveY = sel.top() - 8 - kHintBarHeight;
            y = (aboveY >= kEdgePadding + kButtonHeight + 8)
                    ? aboveY
                    : std::max(kEdgePadding, sel.bottom() - kButtonHeight - 8 - kHintBarHeight - 10);
        }
        return QRect(x, y, barW, kHintBarHeight);
    }

    QRect startButtonRect(const QRect& sel) const {
        const QRect hint = hintBarRect(sel);
        const int x = std::clamp(sel.center().x() - kButtonWidth / 2, kEdgePadding,
                                 std::max(kEdgePadding, width() - kButtonWidth - kEdgePadding));
        int y = hint.bottom() + 8;
        if (y + kButtonHeight > height() - kEdgePadding) {
            y = std::max(kEdgePadding, hint.top() - 8 - kButtonHeight);
        }
        return QRect(x, y, kButtonWidth, kButtonHeight);
    }

    core::RectI localSelectionToPhysical(const QRect& sel) const {
        core::RectI phys;
        if (sel.isEmpty() || m_physicalMonitor.width <= 0 || m_physicalMonitor.height <= 0) {
            return phys;
        }
        const int px = m_physicalMonitor.x + qRound(sel.left() * m_dpr);
        const int py = m_physicalMonitor.y + qRound(sel.top() * m_dpr);
        const int pw = qRound(sel.width() * m_dpr);
        const int ph = qRound(sel.height() * m_dpr);
        const int clampedL = std::clamp(px, m_physicalMonitor.x, m_physicalMonitor.x + m_physicalMonitor.width - 2);
        const int clampedT = std::clamp(py, m_physicalMonitor.y, m_physicalMonitor.y + m_physicalMonitor.height - 2);
        const int clampedR = std::clamp(px + pw, clampedL + 2, m_physicalMonitor.x + m_physicalMonitor.width);
        const int clampedB = std::clamp(py + ph, clampedT + 2, m_physicalMonitor.y + m_physicalMonitor.height);
        phys.x = clampedL;
        phys.y = clampedT;
        phys.width = clampedR - clampedL;
        phys.height = clampedB - clampedT;
        return phys;
    }

    void updateHoverCursor(const QPoint& pos) {
        const QRect sel = m_selection.intersected(rect());
        if (!sel.isEmpty() && m_dragMode != DragMode::NewSelection && startButtonRect(sel).contains(pos)) {
            setCursor(Qt::PointingHandCursor);
            return;
        }
        const DragMode mode = (m_dragMode != DragMode::None) ? m_dragMode : hitTest(sel, pos);
        switch (mode) {
            case DragMode::ResizeTopLeft:
            case DragMode::ResizeBottomRight: setCursor(Qt::SizeFDiagCursor); break;
            case DragMode::ResizeTopRight:
            case DragMode::ResizeBottomLeft: setCursor(Qt::SizeBDiagCursor); break;
            case DragMode::ResizeTop:
            case DragMode::ResizeBottom: setCursor(Qt::SizeVerCursor); break;
            case DragMode::ResizeLeft:
            case DragMode::ResizeRight: setCursor(Qt::SizeHorCursor); break;
            case DragMode::Move: setCursor(Qt::SizeAllCursor); break;
            default: setCursor(Qt::CrossCursor); break;
        }
    }

    void commitSelection() {
        const QRect sel = m_selection.intersected(rect());
        if (sel.isEmpty()) {
            return;
        }
        m_coordinator->onOverlayCommit(localSelectionToPhysical(sel));
    }

    RegionSelector* m_coordinator = nullptr;
    QScreen* m_screen = nullptr;
    QRect m_logicalGeo;
    qreal m_dpr = 1.0;
    core::RectI m_physicalMonitor;
    QPixmap m_bright;
    QPixmap m_dimmed;
    QRect m_selection;
    QRect m_pressSelection;
    QPoint m_pressPos;
    DragMode m_dragMode = DragMode::None;
    bool m_promptVisible = false;
    bool m_hasDragged = false;
};

RegionSelector::RegionSelector(QObject* parent) : QObject(parent) {}

RegionSelector::~RegionSelector() {
    teardownOverlays();
}

void RegionSelector::begin() {
    teardownOverlays();
    m_finished = false;

    QScreen* activeScreen = QGuiApplication::screenAt(QCursor::pos());
    if (activeScreen == nullptr) {
        activeScreen = QGuiApplication::primaryScreen();
    }

    RegionScreenOverlay* activeOverlay = nullptr;
    for (QScreen* screen : QGuiApplication::screens()) {
        if (screen == nullptr) {
            continue;
        }
        auto* overlay = new RegionScreenOverlay(this, screen);
        m_overlays.push_back(overlay);
        if (screen == activeScreen) {
            activeOverlay = overlay;
        }
    }
    if (activeOverlay == nullptr && !m_overlays.empty()) {
        activeOverlay = m_overlays.front();
    }

    for (RegionScreenOverlay* overlay : m_overlays) {
        overlay->show();
        overlay->raise();
    }
    if (activeOverlay != nullptr) {
        activeOverlay->setInitialDefaultSelection();
        activeOverlay->activateWindow();
        activeOverlay->setFocus(Qt::OtherFocusReason);
    }
}

void RegionSelector::closeAll() {
    teardownOverlays();
}

void RegionSelector::onOverlayActivated(RegionScreenOverlay* activeOverlay) {
    for (RegionScreenOverlay* overlay : m_overlays) {
        if (overlay != activeOverlay) {
            overlay->clearSelectionAndPrompt();
        }
    }
}

void RegionSelector::onOverlayCommit(const core::RectI& physicalRect) {
    if (m_finished) {
        return;
    }
    m_finished = true;
    teardownOverlays();
    QTimer::singleShot(80, this, [this, physicalRect]() {
        emit recordRequested(physicalRect);
        deleteLater();
    });
}

void RegionSelector::onOverlayCancel() {
    if (m_finished) {
        return;
    }
    m_finished = true;
    teardownOverlays();
    emit selectionCanceled();
    deleteLater();
}

void RegionSelector::teardownOverlays() {
    for (RegionScreenOverlay* overlay : m_overlays) {
        if (overlay != nullptr) {
            overlay->hide();
            overlay->releaseSnapshots();
            overlay->deleteLater();
        }
    }
    m_overlays.clear();
}

}  // namespace wpsrecorder::gui
