#include "PreviewCanvasWidget.h"

#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <cstring>

#include <QAction>
#include <QContextMenuEvent>
#include <QHideEvent>
#include <QImage>
#include <QMenu>
#include <QMouseEvent>
#include <QMoveEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QShowEvent>
#include <QWheelEvent>

#include "common/DiagnosticLogger.h"

namespace wpsrecorder::gui {
namespace {

template <typename T>
void safeRelease(T*& pointer) {
    if (pointer != nullptr) {
        pointer->Release();
        pointer = nullptr;
    }
}

constexpr wchar_t kPreviewHostClass[] = L"WPSRecorderD3DPreviewHost";

// 裸 Win32 宿主窗口：只承载 SwapChain，鼠标事件全部穿透给 Qt
LRESULT CALLBACK previewHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

ATOM ensurePreviewHostClassRegistered() {
    static ATOM atom = 0;
    if (atom != 0) {
        return atom;
    }
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = previewHostWndProc;
    windowClass.hInstance = ::GetModuleHandleW(nullptr);
    windowClass.lpszClassName = kPreviewHostClass;
    atom = ::RegisterClassExW(&windowClass);
    return atom;
}

PreviewRectF toFloatRect(const QRect& rect) {
    return PreviewRectF{static_cast<float>(rect.x()), static_cast<float>(rect.y()),
                        static_cast<float>(rect.width()), static_cast<float>(rect.height())};
}

// 8 向手柄 → 系统缩放光标
Qt::CursorShape cursorForHandle(ResizeHandle handle) {
    switch (handle) {
        case ResizeHandle::TopLeft:
        case ResizeHandle::BottomRight:
            return Qt::SizeFDiagCursor;
        case ResizeHandle::TopRight:
        case ResizeHandle::BottomLeft:
            return Qt::SizeBDiagCursor;
        case ResizeHandle::Top:
        case ResizeHandle::Bottom:
            return Qt::SizeVerCursor;
        case ResizeHandle::Left:
        case ResizeHandle::Right:
            return Qt::SizeHorCursor;
        default:
            return Qt::ArrowCursor;
    }
}

}  // namespace

PreviewCanvasWidget::PreviewCanvasWidget(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("previewCanvas"));
    setMinimumHeight(160);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_presentTimer.setInterval(33);
    connect(&m_presentTimer, &QTimer::timeout, this, &PreviewCanvasWidget::onPresentTick);
}

PreviewCanvasWidget::~PreviewCanvasWidget() {
    m_presentTimer.stop();
    if (m_overlaySyncTimer != nullptr) {
        m_overlaySyncTimer->stop();
    }
    if (m_editOverlay != nullptr) {
        m_editOverlay->hide();
        delete m_editOverlay;
        m_editOverlay = nullptr;
    }
    destroyNativeHost();
}

// 顶层透明交互覆盖层：天然位于裸 Win32 D3D 子窗口之上，半透明自绘不受 HWND 合成遮挡。
// 铁律：严禁 WindowStaysOnTopHint / HWND_TOPMOST —— 本窗只是主控台的 Owned 非置顶工具窗，
// 主控台失焦或打开子弹窗时立即隐藏，绝不浮在其他进程/弹窗之上截获点击。
class WatermarkEditOverlay : public QWidget {
public:
    explicit WatermarkEditOverlay(PreviewCanvasWidget* owner)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus), m_owner(owner) {
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        setAttribute(Qt::WA_QuitOnClose, false);
        setMouseTracking(true);
        setFocusPolicy(Qt::NoFocus);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        m_owner->paintWatermarkOverlay(painter);
    }
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            m_owner->editOverlayPress(event->pos());
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        m_owner->editOverlayMove(event->pos());
        event->accept();
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            m_owner->editOverlayRelease(event->pos());
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }
    void wheelEvent(QWheelEvent* event) override {
        m_owner->editOverlayWheel(event->position().toPoint(), event->angleDelta().y());
        event->accept();
    }
    void contextMenuEvent(QContextMenuEvent* event) override {
        m_owner->editOverlayContextMenu(event->pos(), event->globalPos());
        event->accept();
    }
    void leaveEvent(QEvent* event) override {
        m_owner->editOverlayLeave();
        QWidget::leaveEvent(event);
    }

private:
    PreviewCanvasWidget* m_owner = nullptr;
};

QRect PreviewCanvasWidget::computeAspectFitRect(int srcW, int srcH, int dstW, int dstH) {
    const PreviewRect fitted = wpsrecorder::gui::computeAspectFitRect(srcW, srcH, dstW, dstH);
    return QRect(fitted.x, fitted.y, fitted.width, fitted.height);
}

void PreviewCanvasWidget::ensureEditOverlay() {
    if (m_editOverlay == nullptr) {
        m_editOverlay = new WatermarkEditOverlay(this);
        m_overlaySyncTimer = new QTimer(this);
        m_overlaySyncTimer->setInterval(120);
        connect(m_overlaySyncTimer, &QTimer::timeout, this, &PreviewCanvasWidget::syncEditOverlay);
    }
    if (m_overlaySyncTimer != nullptr && !m_overlaySyncTimer->isActive()) {
        m_overlaySyncTimer->start();
    }
}

bool PreviewCanvasWidget::isMainWindowForeground() {
    QWidget* top = window();
    if (top == nullptr || !top->isVisible() || top->isMinimized()) {
        return false;
    }
    const HWND topHwnd = reinterpret_cast<HWND>(top->winId());
    return topHwnd != nullptr && ::GetForegroundWindow() == topHwnd;
}

void PreviewCanvasWidget::syncEditOverlay() {
    if (m_editOverlay == nullptr) {
        return;
    }
    // 严格前景门控：主控台一旦失去 ForegroundWindow（打开子弹窗 / Alt+Tab / 最小化），
    // 覆盖层立即取消选中并隐藏，绝不遮挡「关闭」按钮或任何外部软件
    if (!m_active || m_editables.empty() || !isVisible() || !isMainWindowForeground()) {
        if (m_overlayMenuOpen) {
            return;  // 右键菜单自身是 Popup 窗，弹出期间不收起，关闭后下一拍自动隐藏
        }
        if (m_editOverlay->isVisible()) {
            m_selectedWatermark = -1;
            m_hoveredWatermark = -1;
            m_draggingWatermark = false;
            m_resizingWatermark = false;
            m_activeHandle = ResizeHandle::None;
            m_editOverlay->hide();
        }
        return;
    }
    const QPoint globalTopLeft = mapToGlobal(QPoint(0, 0));
    m_editOverlay->setGeometry(QRect(globalTopLeft, size()));
    QWidget* top = window();
    const HWND overlayHwnd = reinterpret_cast<HWND>(m_editOverlay->winId());
    const HWND ownerHwnd = top != nullptr ? reinterpret_cast<HWND>(top->winId()) : nullptr;
    // Owned 工具窗：owner 必须指向主控台（Qt 可能先挂了隐藏 owner，需纠正）
    if (ownerHwnd != nullptr &&
        ::GetWindowLongPtrW(overlayHwnd, GWLP_HWNDPARENT) != reinterpret_cast<LONG_PTR>(ownerHwnd)) {
        ::SetWindowLongPtrW(overlayHwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(ownerHwnd));
    }
    if (!m_editOverlay->isVisible()) {
        m_editOverlay->show();
    }
    // 精确 Z-Order：紧贴主控台正上方，同时严格低于任何高于主控台的 Owned 弹窗（如水印面板），
    // 绝不进入 TOPMOST 带；主控台被激活时系统会把它抬到覆盖层之上，每拍校正一次。
    if (ownerHwnd != nullptr) {
        const HWND prevAboveMain = ::GetWindow(ownerHwnd, GW_HWNDPREV);
        if (prevAboveMain != overlayHwnd) {
            HWND insertAfter = HWND_TOP;
            if (prevAboveMain != nullptr &&
                (::GetWindowLongPtrW(prevAboveMain, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
                insertAfter = prevAboveMain;
            }
            ::SetWindowPos(overlayHwnd, insertAfter, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    m_editOverlay->update();
}

void PreviewCanvasWidget::updateOverlayVisibility() {
    const bool wantOverlay = m_active && isVisible() && m_sourceW > 0 && !m_editables.empty();
    if (wantOverlay) {
        ensureEditOverlay();
        syncEditOverlay();
    } else if (m_editOverlay != nullptr) {
        clearWatermarkSelection();
        m_editOverlay->hide();
        if (m_overlaySyncTimer != nullptr) {
            m_overlaySyncTimer->stop();
        }
    }
}

void PreviewCanvasWidget::setEditableWatermarks(const std::vector<EditableWatermark>& items) {
    m_editables = items;
    if (m_selectedWatermark >= static_cast<int>(m_editables.size())) {
        m_selectedWatermark = -1;
    }
    if (m_selectedWatermark >= 0 && m_editables[static_cast<std::size_t>(m_selectedWatermark)].index < 0) {
        m_selectedWatermark = -1;
    }
    updateOverlayVisibility();
}

void PreviewCanvasWidget::clearWatermarkSelection() {
    const bool hadSelection = m_selectedWatermark >= 0;
    m_selectedWatermark = -1;
    m_hoveredWatermark = -1;
    m_draggingWatermark = false;
    m_resizingWatermark = false;
    m_activeHandle = ResizeHandle::None;
    if (hadSelection && m_editOverlay != nullptr) {
        m_editOverlay->update();
    }
}

QRect PreviewCanvasWidget::editableRect(const EditableWatermark& item) const {
    const PreviewRectF rect = mapNormalizedToWidget(item.x, item.y, item.width, item.height, m_sourceW, m_sourceH,
                                                    width(), height());
    return QRect(static_cast<int>(std::lround(rect.x)), static_cast<int>(std::lround(rect.y)),
                 std::max(1, static_cast<int>(std::lround(rect.width))),
                 std::max(1, static_cast<int>(std::lround(rect.height))));
}

int PreviewCanvasWidget::watermarkHitTest(const QPoint& pos) const {
    for (int index = static_cast<int>(m_editables.size()) - 1; index >= 0; --index) {
        if (editableRect(m_editables[static_cast<std::size_t>(index)]).contains(pos)) {
            return index;
        }
    }
    return -1;
}

void PreviewCanvasWidget::paintWatermarkOverlay(QPainter& painter) {
    // 分层窗口按像素 Alpha 命中：α=0 会被系统判为穿透点击，
    // 先铺 1/255 的近透明底，保证整块预览区域都能接收拖拽/滚轮事件（肉眼不可见）
    painter.fillRect(rect(), QColor(0, 0, 0, 1));
    if (m_sourceW <= 0 || m_sourceH <= 0 || m_editables.empty()) {
        return;
    }
    for (int index = 0; index < static_cast<int>(m_editables.size()); ++index) {
        const bool selected = index == m_selectedWatermark;
        const bool hovered = index == m_hoveredWatermark;
        if (!selected && !hovered) {
            continue;
        }
        const EditableWatermark& item = m_editables[static_cast<std::size_t>(index)];
        const QRect rect = editableRect(item);
        QPen pen(QColor(0x3B, 0x82, 0xF6), 1.5, Qt::DashLine);
        pen.setDashPattern({5.0, 3.0});
        painter.setPen(pen);
        painter.setBrush(selected ? QColor(0x3B, 0x82, 0xF6, 36) : QBrush(Qt::NoBrush));
        painter.drawRect(rect.adjusted(0, 0, -1, -1));
        if (selected) {
            // 锁定比例图层仅绘制 4 枚角手柄，普通水印绘制 8 枚（4 顶点 + 4 边中点）
            const float left = static_cast<float>(rect.x());
            const float top = static_cast<float>(rect.y());
            const float right = left + static_cast<float>(rect.width()) - 1.0f;
            const float bottom = top + static_cast<float>(rect.height()) - 1.0f;
            const float centerX = (left + right) * 0.5f;
            const float centerY = (top + bottom) * 0.5f;
            painter.setPen(QPen(QColor(0x3B, 0x82, 0xF6), 1.0));
            painter.setBrush(QColor(255, 255, 255));
            const QPointF corners[] = {QPointF(left, top), QPointF(right, top), QPointF(right, bottom),
                                       QPointF(left, bottom)};
            for (const QPointF& anchor : corners) {
                painter.drawRect(QRectF(anchor.x() - 4.0, anchor.y() - 4.0, 8.0, 8.0));
            }
            if (!item.lockAspectRatio) {
                const QPointF edges[] = {QPointF(centerX, top), QPointF(right, centerY), QPointF(centerX, bottom),
                                         QPointF(left, centerY)};
                for (const QPointF& anchor : edges) {
                    painter.drawRect(QRectF(anchor.x() - 4.0, anchor.y() - 4.0, 8.0, 8.0));
                }
            }
        }
    }
}

void PreviewCanvasWidget::editOverlayPress(const QPoint& pos) {
    if (m_editables.empty()) {
        return;
    }
    m_dragStartNorm = widgetPointToNormalized(static_cast<float>(pos.x()), static_cast<float>(pos.y()), m_sourceW,
                                              m_sourceH, width(), height());
    // 优先命中已选中水印的 8 向缩放手柄
    if (m_selectedWatermark >= 0 && m_selectedWatermark < static_cast<int>(m_editables.size())) {
        const EditableWatermark& selected = m_editables[static_cast<std::size_t>(m_selectedWatermark)];
        const ResizeHandle handle =
            hitTestResizeHandle(toFloatRect(editableRect(selected)), static_cast<float>(pos.x()),
                                static_cast<float>(pos.y()), 8.0f, selected.lockAspectRatio);
        if (handle != ResizeHandle::None) {
            m_activeHandle = handle;
            m_resizingWatermark = true;
            m_draggingWatermark = false;
            m_dragOriginBounds = PreviewRectF{selected.x, selected.y, selected.width, selected.height};
            if (m_editOverlay != nullptr) {
                m_editOverlay->setCursor(cursorForHandle(handle));
            }
            return;
        }
    }
    const int hit = watermarkHitTest(pos);
    if (hit >= 0) {
        m_selectedWatermark = hit;
        m_hoveredWatermark = hit;
        m_draggingWatermark = true;
        m_resizingWatermark = false;
        m_activeHandle = ResizeHandle::None;
        const EditableWatermark& item = m_editables[static_cast<std::size_t>(hit)];
        m_dragOriginBounds = PreviewRectF{item.x, item.y, item.width, item.height};
        if (m_editOverlay != nullptr) {
            m_editOverlay->setCursor(Qt::ClosedHandCursor);
        }
    } else {
        clearWatermarkSelection();
    }
    if (m_editOverlay != nullptr) {
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::editOverlayMove(const QPoint& pos) {
    if (!m_draggingWatermark && !m_resizingWatermark) {
        // 悬停态：已选中水印的手柄光标优先于整体移动光标
        if (m_selectedWatermark >= 0 && m_selectedWatermark < static_cast<int>(m_editables.size())) {
            const EditableWatermark& selected = m_editables[static_cast<std::size_t>(m_selectedWatermark)];
            const ResizeHandle handle = hitTestResizeHandle(
                toFloatRect(editableRect(selected)), static_cast<float>(pos.x()), static_cast<float>(pos.y()),
                8.0f, selected.lockAspectRatio);
            if (handle != ResizeHandle::None) {
                if (m_editOverlay != nullptr) {
                    m_editOverlay->setCursor(cursorForHandle(handle));
                }
                return;
            }
        }
        const int hit = watermarkHitTest(pos);
        if (m_editOverlay != nullptr) {
            m_editOverlay->setCursor(hit >= 0 ? Qt::OpenHandCursor : Qt::ArrowCursor);
        }
        if (hit != m_hoveredWatermark) {
            m_hoveredWatermark = hit;
            if (m_editOverlay != nullptr) {
                m_editOverlay->update();
            }
        }
        return;
    }
    if (m_selectedWatermark < 0 || m_selectedWatermark >= static_cast<int>(m_editables.size())) {
        return;
    }
    const PreviewPointF norm = widgetPointToNormalized(static_cast<float>(pos.x()), static_cast<float>(pos.y()),
                                                       m_sourceW, m_sourceH, width(), height());
    const float deltaX = norm.x - m_dragStartNorm.x;
    const float deltaY = norm.y - m_dragStartNorm.y;
    EditableWatermark& item = m_editables[static_cast<std::size_t>(m_selectedWatermark)];
    const int layerIndex = item.index;

    if (m_resizingWatermark) {
        PreviewRectF bounds = m_dragOriginBounds;
        if (item.lockAspectRatio) {
            const float normAspect =
                m_dragOriginBounds.height > 1e-5f ? (m_dragOriginBounds.width / m_dragOriginBounds.height) : 1.0f;
            applyAspectLockedResize(bounds, m_activeHandle, deltaX, deltaY, normAspect);
        } else {
            applyEightWayResize(bounds, m_activeHandle, deltaX, deltaY);
        }
        item.x = bounds.x;
        item.y = bounds.y;
        item.width = bounds.width;
        item.height = bounds.height;
        emit watermarkBoundsEdited(layerIndex, bounds.x, bounds.y, bounds.width, bounds.height);
    } else {
        // 框内拖动钳位：绝不把水印拖出预览画面
        const float nextX = std::clamp(m_dragOriginBounds.x + deltaX, 0.0f, 1.0f - m_dragOriginBounds.width);
        const float nextY = std::clamp(m_dragOriginBounds.y + deltaY, 0.0f, 1.0f - m_dragOriginBounds.height);
        item.x = nextX;
        item.y = nextY;
        item.width = m_dragOriginBounds.width;
        item.height = m_dragOriginBounds.height;
        emit watermarkBoundsEdited(layerIndex, nextX, nextY, m_dragOriginBounds.width, m_dragOriginBounds.height);
    }
    if (m_editOverlay != nullptr) {
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::editOverlayRelease(const QPoint& pos) {
    Q_UNUSED(pos);
    m_draggingWatermark = false;
    m_resizingWatermark = false;
    m_activeHandle = ResizeHandle::None;
    if (m_editOverlay != nullptr) {
        m_editOverlay->setCursor(m_hoveredWatermark >= 0 ? Qt::OpenHandCursor : Qt::ArrowCursor);
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::editOverlayContextMenu(const QPoint& pos, const QPoint& globalPos) {
    if (!isMainWindowForeground()) {
        return;
    }
    const int hit = watermarkHitTest(pos);
    if (hit < 0 || hit >= static_cast<int>(m_editables.size())) {
        return;
    }
    m_selectedWatermark = hit;
    m_hoveredWatermark = hit;
    const EditableWatermark& targetItem = m_editables[static_cast<std::size_t>(hit)];
    const int layerIndex = targetItem.index;
    const bool isCamera = targetItem.isCamera;
    if (m_editOverlay != nullptr) {
        m_editOverlay->update();
    }
    QMenu menu;
    QAction* hideAction =
        menu.addAction(isCamera ? QStringLiteral("隐藏摄像头") : QStringLiteral("隐藏水印"));
    QAction* deleteAction =
        menu.addAction(isCamera ? QStringLiteral("移除摄像头") : QStringLiteral("删除水印"));
    m_overlayMenuOpen = true;
    QAction* chosen = menu.exec(globalPos);
    m_overlayMenuOpen = false;
    if (chosen == hideAction) {
        emit watermarkVisibilityToggled(layerIndex, false);
    } else if (chosen == deleteAction) {
        emit watermarkDeleted(layerIndex);
    }
    if (m_editOverlay != nullptr) {
        m_editOverlay->setCursor(Qt::ArrowCursor);
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::editOverlayWheel(const QPoint& pos, int delta) {
    if (delta == 0) {
        return;
    }
    int target = watermarkHitTest(pos);
    if (target < 0) {
        target = m_selectedWatermark;
    }
    if (target < 0 || target >= static_cast<int>(m_editables.size())) {
        return;
    }
    EditableWatermark& item = m_editables[static_cast<std::size_t>(target)];
    const int step = (delta / 120) * 5;
    item.transparencyPercent = std::clamp(item.transparencyPercent + step, 0, 100);
    emit watermarkOpacityEdited(item.index, item.transparencyPercent);
    if (m_editOverlay != nullptr) {
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::editOverlayLeave() {
    m_hoveredWatermark = -1;
    if (m_editOverlay != nullptr) {
        m_editOverlay->setCursor(Qt::ArrowCursor);
        m_editOverlay->update();
    }
}

void PreviewCanvasWidget::setIdleHintText(const QString& text) {
    if (m_idleHintText == text) {
        return;
    }
    m_idleHintText = text;
    update();
}

void PreviewCanvasWidget::submitFrameBgra(const std::uint8_t* bgra, int width, int height, int stride) {
    if (!m_active) {
        return;
    }
    m_frameSlot.submit(bgra, width, height, stride);
    // 零等待呈现调度：合并投递到主线程立即上屏，不再白等 33ms 定时器心跳
    if (!m_presentScheduled.exchange(true, std::memory_order_acq_rel)) {
        QMetaObject::invokeMethod(
            this,
            [this]() {
                m_presentScheduled.store(false, std::memory_order_release);
                onPresentTick();
            },
            Qt::QueuedConnection);
    }
}

void PreviewCanvasWidget::setPreviewActive(bool active) {
    if (m_active == active) {
        if (active && !m_presentTimer.isActive()) {
            m_presentTimer.start();
        }
        return;
    }
    m_active = active;
    if (active) {
        if (!m_d3dAttempted) {
            initD3D11();
        }
        if (m_d3dReady) {
            ensureNativeHost();
        }
        m_presentTimer.start();
        updateOverlayVisibility();
    } else {
        m_presentTimer.stop();
        destroyNativeHost();
        m_frameSlot.clearAndShrink();
        m_renderScratch.clear();
        m_renderScratch.shrink_to_fit();
        m_fallbackBgra.clear();
        m_fallbackBgra.shrink_to_fit();
        m_fallbackW = 0;
        m_fallbackH = 0;
        m_sourceW = 0;
        m_sourceH = 0;
        m_selectedWatermark = -1;
        m_hoveredWatermark = -1;
        updateOverlayVisibility();
        // 停用后重置试探标记：下次重开预览允许重新尝试 D3D11（本次会话内失败不回退为死循环重试）
        m_d3dAttempted = false;
    }
    update();
}

void PreviewCanvasWidget::ensureNativeHost() {
    if (m_renderHwnd != nullptr || !m_active || !m_d3dReady || !isVisible()) {
        return;
    }
    if (ensurePreviewHostClassRegistered() == 0) {
        return;
    }
    QWidget* topLevel = window();
    if (topLevel == nullptr) {
        return;
    }
    HWND parentHwnd = reinterpret_cast<HWND>(topLevel->winId());
    if (parentHwnd == nullptr) {
        return;
    }
    const QPoint topLeft = mapTo(topLevel, QPoint(0, 0));
    const qreal ratio = devicePixelRatioF();
    m_hostPhysRect = QRect(qRound(topLeft.x() * ratio), qRound(topLeft.y() * ratio),
                           std::max(0, qRound(width() * ratio)), std::max(0, qRound(height() * ratio)));
    const HWND host = ::CreateWindowExW(0, kPreviewHostClass, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                        m_hostPhysRect.x(), m_hostPhysRect.y(),
                                        std::max(1, m_hostPhysRect.width()), std::max(1, m_hostPhysRect.height()),
                                        parentHwnd, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (host == nullptr) {
        m_hostPhysRect = QRect();
        return;
    }
    m_renderHwnd = host;
}

void PreviewCanvasWidget::syncNativeHostGeometry() {
    if (m_renderHwnd == nullptr) {
        return;
    }
    QWidget* topLevel = window();
    if (topLevel == nullptr) {
        return;
    }
    const QPoint topLeft = mapTo(topLevel, QPoint(0, 0));
    const qreal ratio = devicePixelRatioF();
    const QRect physical(qRound(topLeft.x() * ratio), qRound(topLeft.y() * ratio),
                         std::max(0, qRound(width() * ratio)), std::max(0, qRound(height() * ratio)));
    if (physical == m_hostPhysRect) {
        return;
    }
    m_hostPhysRect = physical;
    ::MoveWindow(static_cast<HWND>(m_renderHwnd), physical.x(), physical.y(),
                 std::max(1, physical.width()), std::max(1, physical.height()), FALSE);
}

void PreviewCanvasWidget::destroyNativeHost() {
    releaseD3D11();
    if (m_renderHwnd != nullptr) {
        ::DestroyWindow(static_cast<HWND>(m_renderHwnd));
        m_renderHwnd = nullptr;
    }
    m_hostPhysRect = QRect();
}

void PreviewCanvasWidget::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    syncNativeHostGeometry();
    syncEditOverlay();
}

void PreviewCanvasWidget::moveEvent(QMoveEvent* event) {
    QWidget::moveEvent(event);
    syncNativeHostGeometry();
    syncEditOverlay();
}

void PreviewCanvasWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (m_active && m_d3dReady) {
        ensureNativeHost();
        if (m_renderHwnd != nullptr) {
            syncNativeHostGeometry();
            ::ShowWindow(static_cast<HWND>(m_renderHwnd), SW_SHOWNA);
        }
    }
    updateOverlayVisibility();
}

void PreviewCanvasWidget::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    if (m_renderHwnd != nullptr) {
        ::ShowWindow(static_cast<HWND>(m_renderHwnd), SW_HIDE);
    }
    updateOverlayVisibility();
}

bool PreviewCanvasWidget::initD3D11() {
    m_d3dAttempted = true;
    const D3D_FEATURE_LEVEL featureLevels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                               D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_1};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_9_1;
    HRESULT result = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, featureLevels,
                                         ARRAYSIZE(featureLevels), D3D11_SDK_VERSION, &m_device, &achieved,
                                         &m_context);
    if (FAILED(result)) {
        result = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, featureLevels,
                                     ARRAYSIZE(featureLevels), D3D11_SDK_VERSION, &m_device, &achieved, &m_context);
    }
    if (FAILED(result) || m_device == nullptr || m_context == nullptr) {
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            "D3D11 设备创建失败，实时预览回退 QPainter 软绘");
        releaseD3D11();
        return false;
    }
    if (FAILED(m_device->QueryInterface(__uuidof(ID3D11VideoDevice),
                                        reinterpret_cast<void**>(&m_videoDevice))) ||
        FAILED(m_context->QueryInterface(__uuidof(ID3D11VideoContext),
                                         reinterpret_cast<void**>(&m_videoContext))) ||
        m_videoDevice == nullptr || m_videoContext == nullptr) {
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            "D3D11 VideoProcessor 不可用，实时预览回退 QPainter 软绘");
        releaseD3D11();
        return false;
    }
    m_d3dReady = true;
    common::DiagnosticLogger::instance().logf(common::DiagnosticLogger::Level::Info,
                                              "实时预览已启用 D3D11 硬件缩放路径（feature_level=0x%x）",
                                              static_cast<unsigned int>(achieved));
    return true;
}

bool PreviewCanvasWidget::ensureD3D11InputResources(int srcW, int srcH) {
    if (m_device == nullptr) {
        return false;
    }
    if (m_inputTex != nullptr && m_texW == srcW && m_texH == srcH) {
        return true;
    }
    // 输入分辨率变化：纹理/输入视图/处理器内容描述都必须重建
    safeRelease(m_inputView);
    safeRelease(m_inputTex);
    safeRelease(m_vpOutView);
    safeRelease(m_vp);
    safeRelease(m_vpEnum);
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(srcW);
    desc.Height = static_cast<UINT>(srcH);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_inputTex))) {
        return false;
    }
    m_texW = srcW;
    m_texH = srcH;
    return true;
}

bool PreviewCanvasWidget::resizeSwapChainIfNeeded(int dstW, int dstH) {
    if (m_swapChain == nullptr) {
        if (m_renderHwnd == nullptr) {
            return false;
        }
        IDXGIDevice* dxgiDevice = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory* factory = nullptr;
        DXGI_SWAP_CHAIN_DESC swapDesc = {};
        swapDesc.BufferCount = 2;
        swapDesc.BufferDesc.Width = static_cast<UINT>(dstW);
        swapDesc.BufferDesc.Height = static_cast<UINT>(dstH);
        swapDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapDesc.OutputWindow = static_cast<HWND>(m_renderHwnd);
        swapDesc.SampleDesc.Count = 1;
        swapDesc.Windowed = TRUE;
        swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        bool created = false;
        // Win7 红线：仅使用 DXGI 1.0 IDXGIFactory::CreateSwapChain，严禁 CreateSwapChainForHwnd
        if (SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) && dxgiDevice != nullptr &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter != nullptr &&
            SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory))) && factory != nullptr) {
            created = SUCCEEDED(factory->CreateSwapChain(m_device, &swapDesc, &m_swapChain));
        }
        safeRelease(factory);
        safeRelease(adapter);
        safeRelease(dxgiDevice);
        if (!created || m_swapChain == nullptr) {
            common::DiagnosticLogger::instance().log(
                common::DiagnosticLogger::Level::Warning,
                "DXGI 1.0 交换链创建失败，实时预览回退 QPainter 软绘");
            destroyNativeHost();
            return false;
        }
        m_swapW = dstW;
        m_swapH = dstH;
        return true;
    }
    if (m_swapW == dstW && m_swapH == dstH) {
        return true;
    }
    // 缩放前释放所有依赖旧输出尺寸的处理器/视图，下一帧按新尺寸重建
    safeRelease(m_vpOutView);
    safeRelease(m_inputView);
    safeRelease(m_vp);
    safeRelease(m_vpEnum);
    if (FAILED(m_swapChain->ResizeBuffers(0, static_cast<UINT>(dstW), static_cast<UINT>(dstH),
                                          DXGI_FORMAT_UNKNOWN, 0))) {
        destroyNativeHost();
        return false;
    }
    m_swapW = dstW;
    m_swapH = dstH;
    return true;
}

bool PreviewCanvasWidget::renderFrameD3D11(const std::uint8_t* bgra, int srcW, int srcH) {
    if (!m_d3dReady || m_renderHwnd == nullptr || m_device == nullptr) {
        return false;
    }
    if (!::IsWindowVisible(static_cast<HWND>(m_renderHwnd))) {
        return false;
    }
    const double ratio = devicePixelRatioF();
    const int dstW = std::max(1, qRound(width() * ratio));
    const int dstH = std::max(1, qRound(height() * ratio));
    if (dstW < 2 || dstH < 2) {
        return false;
    }
    if (!resizeSwapChainIfNeeded(dstW, dstH) || !ensureD3D11InputResources(srcW, srcH)) {
        return false;
    }

    m_context->UpdateSubresource(m_inputTex, 0, nullptr, bgra, static_cast<UINT>(srcW) * 4u, 0);

    if (m_vp == nullptr || m_vpEnum == nullptr) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDesc = {};
        contentDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        contentDesc.InputWidth = static_cast<UINT>(srcW);
        contentDesc.InputHeight = static_cast<UINT>(srcH);
        contentDesc.OutputWidth = static_cast<UINT>(dstW);
        contentDesc.OutputHeight = static_cast<UINT>(dstH);
        contentDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(m_videoDevice->CreateVideoProcessorEnumerator(&contentDesc, &m_vpEnum)) ||
            m_vpEnum == nullptr ||
            FAILED(m_videoDevice->CreateVideoProcessor(m_vpEnum, 0, &m_vp)) || m_vp == nullptr) {
            common::DiagnosticLogger::instance().log(
                common::DiagnosticLogger::Level::Warning,
                "D3D11 VideoProcessor 创建失败，实时预览回退 QPainter 软绘");
            destroyNativeHost();
            return false;
        }
    }

    if (m_inputView == nullptr) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
        inputDesc.FourCC = 0;
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDesc.Texture2D.MipSlice = 0;
        if (FAILED(m_videoDevice->CreateVideoProcessorInputView(m_inputTex, m_vpEnum, &inputDesc, &m_inputView))) {
            return false;
        }
    }

    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) || backBuffer == nullptr) {
        return false;
    }
    if (m_vpOutView == nullptr) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outputDesc.Texture2D.MipSlice = 0;
        const HRESULT viewResult =
            m_videoDevice->CreateVideoProcessorOutputView(backBuffer, m_vpEnum, &outputDesc, &m_vpOutView);
        backBuffer->Release();
        if (FAILED(viewResult) || m_vpOutView == nullptr) {
            return false;
        }
    } else {
        backBuffer->Release();
    }

    RECT sourceRect = {0, 0, srcW, srcH};
    m_videoContext->VideoProcessorSetStreamSourceRect(m_vp, 0, TRUE, &sourceRect);
    const QRect fitted = computeAspectFitRect(srcW, srcH, dstW, dstH);
    const RECT destRect = {fitted.left(), fitted.top(), fitted.right() + 1, fitted.bottom() + 1};
    m_videoContext->VideoProcessorSetStreamDestRect(m_vp, 0, TRUE, &destRect);
    D3D11_VIDEO_COLOR background = {};
    background.RGBA.A = 1.0f;
    m_videoContext->VideoProcessorSetOutputBackgroundColor(m_vp, FALSE, &background);
    // 显式锁死 Full-Range RGB（0-255），杜绝驱动自动 Limited→Full 拉伸造成泛白/洋红
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE colorSpace = {};
    colorSpace.Usage = 0;
    colorSpace.RGB_Range = 0;
    colorSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    m_videoContext->VideoProcessorSetStreamColorSpace(m_vp, 0, &colorSpace);
    m_videoContext->VideoProcessorSetOutputColorSpace(m_vp, &colorSpace);

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.PastFrames = 0;
    stream.FutureFrames = 0;
    stream.pInputSurface = m_inputView;
    if (FAILED(m_videoContext->VideoProcessorBlt(m_vp, m_vpOutView, 0, 1, &stream))) {
        return false;
    }

    const HRESULT present = m_swapChain->Present(0, 0);
    if (present == DXGI_ERROR_DEVICE_REMOVED || present == DXGI_ERROR_DEVICE_RESET) {
        common::DiagnosticLogger::instance().log(
            common::DiagnosticLogger::Level::Warning,
            "D3D11 设备丢失，实时预览已释放 GPU 资源并回退 QPainter 软绘");
        destroyNativeHost();
        update();
        return false;
    }
    return SUCCEEDED(present);
}

void PreviewCanvasWidget::releaseD3D11() {
    safeRelease(m_inputView);
    safeRelease(m_inputTex);
    m_texW = 0;
    m_texH = 0;
    safeRelease(m_vpOutView);
    safeRelease(m_vp);
    safeRelease(m_vpEnum);
    safeRelease(m_videoContext);
    safeRelease(m_videoDevice);
    safeRelease(m_swapChain);
    safeRelease(m_context);
    safeRelease(m_device);
    m_swapW = 0;
    m_swapH = 0;
    m_d3dReady = false;
}

void PreviewCanvasWidget::onPresentTick() {
    if (!m_active) {
        m_presentTimer.stop();
        return;
    }
    syncNativeHostGeometry();
    if (m_d3dReady && m_renderHwnd == nullptr) {
        ensureNativeHost();  // D3D 回退后宿主可能已销毁：允许按需重建
    }
    int width = 0;
    int height = 0;
    if (!m_frameSlot.take(m_renderScratch, width, height)) {
        return;
    }
    if (m_sourceW != width || m_sourceH != height) {
        m_sourceW = width;
        m_sourceH = height;
        updateOverlayVisibility();  // 首帧/分辨率变化后编辑覆盖层才能精确映射
    }
    if (m_d3dReady && renderFrameD3D11(m_renderScratch.data(), width, height)) {
        return;
    }
    // 软绘兜底：保留最近一帧供 paintEvent 等比绘制
    if (m_fallbackBgra.size() != m_renderScratch.size()) {
        m_fallbackBgra.resize(m_renderScratch.size());
    }
    if (!m_renderScratch.empty()) {
        std::memcpy(m_fallbackBgra.data(), m_renderScratch.data(), m_renderScratch.size());
    }
    m_fallbackW = width;
    m_fallbackH = height;
    update();
}

void PreviewCanvasWidget::paintEvent(QPaintEvent* event) {
    Q_UNUSED(event);
    QPainter painter(this);
    painter.fillRect(rect(), QColor(0x12, 0x16, 0x1D));
    if (m_active && m_d3dReady && m_renderHwnd != nullptr) {
        return;  // 裸 Win32 宿主窗口覆盖渲染
    }
    if (!m_active || m_fallbackBgra.empty() || m_fallbackW <= 0 || m_fallbackH <= 0) {
        painter.setPen(QColor(0x8B, 0x97, 0xA8));
        const QString hint = !m_active
                                 ? (m_idleHintText.isEmpty() ? QStringLiteral("实时预览已关闭") : m_idleHintText)
                                 : QStringLiteral("正在等待首帧画面…");
        painter.drawText(rect(), Qt::AlignCenter, hint);
        return;
    }
    QImage image(m_fallbackBgra.data(), m_fallbackW, m_fallbackH, m_fallbackW * 4, QImage::Format_ARGB32);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.drawImage(computeAspectFitRect(m_fallbackW, m_fallbackH, width(), height()), image);
}

}  // namespace wpsrecorder::gui
