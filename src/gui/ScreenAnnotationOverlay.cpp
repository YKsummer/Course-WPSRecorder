#include "ScreenAnnotationOverlay.h"

#include <windows.h>

#include <algorithm>
#include <cmath>

#include <QButtonGroup>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPolygonF>
#include <QPushButton>
#include <QScreen>
#include <QShowEvent>

namespace wpsrecorder::gui {
namespace {

constexpr int kStrokeColorCount = 4;
const QColor kStrokeColors[kStrokeColorCount] = {QColor(0xEF, 0x44, 0x44), QColor(0x3B, 0x82, 0xF6),
                                                 QColor(0xF5, 0x9E, 0x0B), QColor(0x10, 0xB9, 0x81)};
// 采样滤波半径：笔迹点间距小于 2px 不再追加，避免 4K 高刷鼠标堆出上万冗余点
constexpr qreal kSampleStepPx = 2.0;

const char* const kToolbarStyle =
    "QWidget#annotationBar { background-color: #1E2430; border: 1px solid #343F52; border-radius: 8px; }"
    "QLabel#dragLabel { color: #93A2B8; font-size: 12px; }"
    "QPushButton { background-color: #262E3C; color: #E2E8F0; border: 1px solid #343F52;"
    " border-radius: 6px; padding: 3px 7px; font-size: 12px; }"
    "QPushButton:hover { background-color: #303A4C; }"
    "QPushButton:checked { background-color: #3B82F6; color: #FFFFFF; border-color: #3B82F6; }";

// 笔迹外扩包围盒（含箭头双翼、笔宽与抗锯齿余量），用于拖拽与橡皮擦局部刷新
QRect strokeBoundingRect(const AnnotationStroke& stroke) {
    const AnnotationRectF bounds = computeAnnotationStrokeBounds(stroke);
    if (!bounds.valid) {
        return QRect();
    }
    return QRectF(QPointF(bounds.left, bounds.top), QPointF(bounds.right, bounds.bottom)).toAlignedRect();
}

void applyExcludeFromCapture(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }
    using SetWindowDisplayAffinityFn = BOOL(WINAPI*)(HWND, DWORD);
    const HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr) {
        return;
    }
    const auto setAffinity = reinterpret_cast<SetWindowDisplayAffinityFn>(
        ::GetProcAddress(user32, "SetWindowDisplayAffinity"));
    if (setAffinity != nullptr) {
        constexpr DWORD kWdaExcludeFromCapture = 0x00000011;
        setAffinity(hwnd, kWdaExcludeFromCapture);  // 低版本系统失败不影响画板功能
    }
}

}  // namespace

// 深色紧凑工具条：独立 Tool 窗，始终可点击（画布穿透也不影响），并排除录屏捕获
class AnnotationToolbar : public QWidget {
public:
    explicit AnnotationToolbar(ScreenAnnotationOverlay* owner)
        : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                              Qt::WindowDoesNotAcceptFocus),
          m_owner(owner) {
        // 点按钮永不激活工具条自身，画幕的键盘焦点（Ctrl+Z / Esc）不被抢走
        setAttribute(Qt::WA_ShowWithoutActivating, true);
        setObjectName(QStringLiteral("annotationBar"));
        setAttribute(Qt::WA_StyledBackground, true);
        setStyleSheet(QString::fromLatin1(kToolbarStyle));
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(8, 5, 8, 5);
        layout->setSpacing(5);

        auto* drag = new QLabel(QStringLiteral("标注"), this);
        drag->setObjectName(QStringLiteral("dragLabel"));
        drag->setToolTip(QStringLiteral("按住拖动工具条"));
        layout->addWidget(drag);

        auto* toolGroup = new QButtonGroup(this);
        toolGroup->setExclusive(true);
        const auto addTool = [&](const QString& text, const QString& tip, AnnotationTool tool) {
            auto* button = new QPushButton(text, this);
            button->setCheckable(true);
            button->setToolTip(tip);
            button->setChecked(tool == AnnotationTool::Pen);
            toolGroup->addButton(button);
            layout->addWidget(button);
            connect(button, &QPushButton::clicked, this, [this, tool]() { m_owner->setTool(tool); });
        };
        addTool(QStringLiteral("画笔"), QStringLiteral("画笔"), AnnotationTool::Pen);
        addTool(QStringLiteral("荧光"), QStringLiteral("荧光笔（宽笔触 40% 透明）"), AnnotationTool::Highlighter);
        addTool(QStringLiteral("矩形"), QStringLiteral("矩形"), AnnotationTool::Rectangle);
        addTool(QStringLiteral("箭头"), QStringLiteral("箭头"), AnnotationTool::Arrow);
        addTool(QStringLiteral("橡皮"), QStringLiteral("橡皮擦（整条笔迹擦除）"), AnnotationTool::Eraser);

        layout->addWidget(new QLabel(QStringLiteral("|"), this));
        m_colorGroup = new QButtonGroup(this);
        m_colorGroup->setExclusive(true);
        for (int index = 0; index < kStrokeColorCount; ++index) {
            auto* button = new QPushButton(this);
            button->setFixedSize(20, 20);
            button->setToolTip(QStringLiteral("颜色 %1").arg(index + 1));
            const QColor color = kStrokeColors[index];
            button->setStyleSheet(QStringLiteral("QPushButton { background-color: %1; border: 1px solid #0F131A;"
                                                 " border-radius: 10px; }"
                                                 "QPushButton:checked { border: 2px solid #FFFFFF; }")
                                      .arg(color.name()));
            button->setCheckable(true);
            button->setChecked(index == 0);
            m_colorGroup->addButton(button);
            layout->addWidget(button);
            connect(button, &QPushButton::clicked, this, [this, index]() { m_owner->setColorIndex(index); });
        }

        layout->addWidget(new QLabel(QStringLiteral("|"), this));
        m_widthGroup = new QButtonGroup(this);
        m_widthGroup->setExclusive(true);
        const auto addWidth = [&](const QString& text, int level) {
            auto* button = new QPushButton(text, this);
            button->setCheckable(true);
            button->setChecked(level == 1);
            button->setToolTip(QStringLiteral("线宽 %1px").arg(annotationWidthForLevel(level)));
            m_widthGroup->addButton(button);
            layout->addWidget(button);
            connect(button, &QPushButton::clicked, this, [this, level]() { m_owner->setWidthLevel(level); });
        };
        addWidth(QStringLiteral("细"), 0);
        addWidth(QStringLiteral("中"), 1);
        addWidth(QStringLiteral("粗"), 2);

        layout->addWidget(new QLabel(QStringLiteral("|"), this));
        auto* undoButton = new QPushButton(QStringLiteral("撤销"), this);
        undoButton->setToolTip(QStringLiteral("撤销（Ctrl+Z）"));
        layout->addWidget(undoButton);
        connect(undoButton, &QPushButton::clicked, this, [this]() { m_owner->undo(); });

        auto* clearButton = new QPushButton(QStringLiteral("清屏"), this);
        clearButton->setToolTip(QStringLiteral("清空全部笔迹（可撤销）"));
        layout->addWidget(clearButton);
        connect(clearButton, &QPushButton::clicked, this, [this]() { m_owner->clearAll(); });

        m_clickThroughButton = new QPushButton(QStringLiteral("穿透"), this);
        m_clickThroughButton->setCheckable(true);
        m_clickThroughButton->setToolTip(QStringLiteral("鼠标穿透：可操作桌面，笔迹保留"));
        layout->addWidget(m_clickThroughButton);
        connect(m_clickThroughButton, &QPushButton::clicked, this,
                [this](bool checked) { m_owner->setClickThrough(checked); });

        auto* exitButton = new QPushButton(QStringLiteral("退出"), this);
        exitButton->setToolTip(QStringLiteral("退出画板（Esc）"));
        layout->addWidget(exitButton);
        connect(exitButton, &QPushButton::clicked, this, [this]() { m_owner->closeAnnotation(); });

        adjustSize();
        applyExcludeFromCapture(reinterpret_cast<HWND>(winId()));
    }

    void syncClickThrough(bool enabled) {
        if (m_clickThroughButton != nullptr && m_clickThroughButton->isChecked() != enabled) {
            m_clickThroughButton->setChecked(enabled);
        }
    }

protected:
    // 点击工具条按钮只处理鼠标，绝不激活、绝不触发 Z-Order 翻转（画幕保持键盘焦点）
    bool nativeEvent(const QByteArray& eventType, void* message, long* result) override {
        if (eventType == QByteArrayLiteral("windows_generic_MSG") ||
            eventType == QByteArrayLiteral("windows_dispatcher_MSG")) {
            auto* msg = static_cast<MSG*>(message);
            if (msg != nullptr && msg->message == WM_MOUSEACTIVATE && result != nullptr) {
                *result = MA_NOACTIVATE;
                return true;
            }
        }
        return QWidget::nativeEvent(eventType, message, result);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            m_dragging = true;
            m_dragOffset = event->globalPos() - frameGeometry().topLeft();
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        if (m_dragging) {
            move(event->globalPos() - m_dragOffset);
            event->accept();
            return;
        }
        QWidget::mouseMoveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        m_dragging = false;
        QWidget::mouseReleaseEvent(event);
    }

private:
    ScreenAnnotationOverlay* m_owner = nullptr;
    QButtonGroup* m_colorGroup = nullptr;
    QButtonGroup* m_widthGroup = nullptr;
    QPushButton* m_clickThroughButton = nullptr;
    bool m_dragging = false;
    QPoint m_dragOffset;
};

ScreenAnnotationOverlay::ScreenAnnotationOverlay(QWidget* parent)
    : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool) {
    setObjectName(QStringLiteral("screenAnnotationOverlay"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_QuitOnClose, false);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    QScreen* screen = QGuiApplication::primaryScreen();
    if (screen != nullptr) {
        setGeometry(screen->geometry());
    }
    m_toolbar = new AnnotationToolbar(this);
    m_toolbar->hide();
}

ScreenAnnotationOverlay::~ScreenAnnotationOverlay() {
    m_strokes.clear();
    m_strokes.shrink_to_fit();
    m_undoStack.clear();
    m_undoStack.shrink_to_fit();
    if (m_toolbar != nullptr) {
        m_toolbar->hide();
        delete m_toolbar;
        m_toolbar = nullptr;
    }
}

void ScreenAnnotationOverlay::closeAnnotation() {
    if (m_toolbar != nullptr) {
        m_toolbar->hide();
    }
    hide();
    emit closed();
}

void ScreenAnnotationOverlay::setTool(AnnotationTool tool) {
    m_tool = tool;
    m_showEraserCursor = false;
    setCursor(tool == AnnotationTool::Eraser ? Qt::BlankCursor : Qt::CrossCursor);
    update();
}

void ScreenAnnotationOverlay::setColorIndex(int index) {
    m_colorIndex = std::clamp(index, 0, kStrokeColorCount - 1);
}

void ScreenAnnotationOverlay::setWidthLevel(int level) {
    m_widthLevel = std::clamp(level, 0, 2);
}

void ScreenAnnotationOverlay::pushUndoSnapshot() {
    annotationPushUndo(m_undoStack, m_strokes);
}

void ScreenAnnotationOverlay::undo() {
    if (!annotationUndo(m_undoStack, m_strokes)) {
        return;
    }
    m_cacheDirty = true;
    update();
}

void ScreenAnnotationOverlay::clearAll() {
    if (m_strokes.empty()) {
        return;
    }
    pushUndoSnapshot();
    m_strokes.clear();
    m_cacheDirty = true;
    update();
}

void ScreenAnnotationOverlay::setClickThrough(bool enabled) {
    m_clickThrough = enabled;
    setAttribute(Qt::WA_TransparentForMouseEvents, enabled);
    // 顶层透明窗的 WA_TransparentForMouseEvents 在部分 Qt/Windows 组合下不会落到扩展样式，
    // 显式维护 WS_EX_TRANSPARENT，确保穿透态下鼠标真正直达桌面
    const HWND hwnd = reinterpret_cast<HWND>(winId());
    LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (enabled) {
        exStyle |= WS_EX_TRANSPARENT;
    } else {
        exStyle &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    }
    ::SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle);
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (m_toolbar != nullptr) {
        m_toolbar->syncClickThrough(enabled);
    }
    update();
}

void ScreenAnnotationOverlay::refreshAfterEdit() {
    m_cacheDirty = true;
    update();
}

AnnotationPointF ScreenAnnotationOverlay::toStrokePoint(const QPointF& pos) const {
    AnnotationPointF point;
    point.x = pos.x();
    point.y = pos.y();
    return point;
}

void ScreenAnnotationOverlay::eraseAt(const QPointF& pos) {
    if (m_strokes.empty()) {
        return;
    }
    const AnnotationPointF point = toStrokePoint(pos);
    const double radius = static_cast<double>(annotationEraserRadiusForLevel(m_widthLevel));
    // 先算出将被删笔迹的包围盒：删完只重绘这些区域，避免整屏刷新
    QRect removedArea;
    for (const AnnotationStroke& stroke : m_strokes) {
        if (hitTestAnnotationStroke(stroke, point, radius)) {
            removedArea = removedArea.isNull() ? strokeBoundingRect(stroke)
                                               : removedArea.united(strokeBoundingRect(stroke));
        }
    }
    if (annotationEraseAt(m_strokes, m_undoStack, point, radius, m_eraseSnapshotPushed) > 0) {
        m_cacheDirty = true;
        if (!removedArea.isNull()) {
            update(removedArea);
        }
    }
}

void ScreenAnnotationOverlay::drawSingleStroke(QPainter& painter, const AnnotationStroke& stroke) const {
    if (stroke.points.empty()) {
        return;
    }
    QColor color(stroke.r, stroke.g, stroke.b, stroke.a);
    QPen pen(color, stroke.widthPx, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    if (stroke.tool == AnnotationTool::Highlighter) {
        color.setAlpha(102);  // 40% 透明宽笔触
        pen.setColor(color);
        pen.setWidthF(annotationStrokeRenderWidth(stroke));
    }
    painter.setPen(pen);
    if (stroke.tool == AnnotationTool::Pen || stroke.tool == AnnotationTool::Highlighter) {
        QPolygonF polygon;
        polygon.reserve(static_cast<int>(stroke.points.size()));
        for (const AnnotationPointF& point : stroke.points) {
            polygon << QPointF(point.x, point.y);
        }
        if (polygon.size() == 1) {
            painter.drawPoint(polygon[0]);
        } else {
            painter.drawPolyline(polygon);
        }
    } else if (stroke.tool == AnnotationTool::Rectangle) {
        painter.setBrush(Qt::NoBrush);
        const AnnotationPointF& first = stroke.points.front();
        const AnnotationPointF& last = stroke.points.back();
        painter.drawRect(QRectF(QPointF(first.x, first.y), QPointF(last.x, last.y)).normalized());
    } else if (stroke.tool == AnnotationTool::Arrow) {
        const AnnotationPointF& from = stroke.points.front();
        const AnnotationPointF& to = stroke.points.back();
        painter.drawLine(QPointF(from.x, from.y), QPointF(to.x, to.y));
        const AnnotationArrowHead head = computeAnnotationArrowHead(from, to);
        if (head.valid) {
            painter.drawLine(QPointF(to.x, to.y), QPointF(head.left.x, head.left.y));
            painter.drawLine(QPointF(to.x, to.y), QPointF(head.right.x, head.right.y));
        }
    }
}

void ScreenAnnotationOverlay::rebuildBakedCache() {
    const qreal dpr = devicePixelRatioF();
    const QSize physSize(std::max(1, qRound(width() * dpr)), std::max(1, qRound(height() * dpr)));
    if (m_bakedCache.size() != physSize) {
        m_bakedCache = QImage(physSize, QImage::Format_ARGB32_Premultiplied);
    }
    m_bakedCache.fill(Qt::transparent);
    {
        QPainter painter(&m_bakedCache);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.scale(dpr, dpr);
        // 正在拖拽的最后一笔不入缓存：它每帧单独绘制在缓存之上
        const std::size_t count =
            m_drawing && !m_strokes.empty() ? (m_strokes.size() - 1) : m_strokes.size();
        for (std::size_t index = 0; index < count; ++index) {
            drawSingleStroke(painter, m_strokes[index]);
        }
    }
    m_cacheDirty = false;
}

void ScreenAnnotationOverlay::ensureZOrder() {
    const HWND overlayHwnd = reinterpret_cast<HWND>(winId());
    if (overlayHwnd == nullptr) {
        return;
    }
    if (m_toolbar != nullptr && m_toolbar->isVisible()) {
        const HWND toolbarHwnd = reinterpret_cast<HWND>(m_toolbar->winId());
        if (toolbarHwnd != nullptr) {
            // 工具条绑定为画幕的 Owned 窗口：Windows 内核保证 Owned 永远位于 Owner 之上
            ::SetWindowLongPtrW(toolbarHwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(overlayHwnd));
            ::SetWindowPos(toolbarHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    emit overlayRaised();
}

void ScreenAnnotationOverlay::updateEraserCursor(const QPointF& pos) {
    m_showEraserCursor = true;
    m_eraserCursor = pos;
    const int radius = annotationEraserRadiusForLevel(m_widthLevel);
    const QRect cursorRect = QRect(QPoint(static_cast<int>(pos.x()) - radius - 2,
                                          static_cast<int>(pos.y()) - radius - 2),
                                   QSize(radius * 2 + 4, radius * 2 + 4));
    update(m_lastEraserCursorRect.isNull() ? cursorRect : cursorRect.united(m_lastEraserCursorRect));
    m_lastEraserCursorRect = cursorRect;
}

void ScreenAnnotationOverlay::clearEraserCursorArtifacts() {
    if (!m_lastEraserCursorRect.isNull()) {
        update(m_lastEraserCursorRect);
        m_lastEraserCursorRect = QRect();
    }
    m_showEraserCursor = false;
}

void ScreenAnnotationOverlay::paintEvent(QPaintEvent* event) {
    if (m_cacheDirty) {
        rebuildBakedCache();
    }
    QPainter painter(this);
    const QRect dirty = event->rect();
    if (!m_clickThrough) {
        // 1/255 近透明底：整屏可拦截鼠标，肉眼不可见且会正常录入视频
        painter.fillRect(dirty, QColor(0, 0, 0, 1));
    }
    if (!m_bakedCache.isNull()) {
        const qreal dpr = devicePixelRatioF();
        const QRectF srcRect(dirty.x() * dpr, dirty.y() * dpr, dirty.width() * dpr, dirty.height() * dpr);
        painter.drawImage(QRectF(dirty), m_bakedCache, srcRect);
    }
    painter.setRenderHint(QPainter::Antialiasing, true);
    if (m_drawing && !m_strokes.empty()) {
        drawSingleStroke(painter, m_strokes.back());
    }
    if (m_tool == AnnotationTool::Eraser && m_showEraserCursor) {
        const double radius = static_cast<double>(annotationEraserRadiusForLevel(m_widthLevel));
        painter.setBrush(Qt::NoBrush);
        QPen cursorPen(QColor(255, 255, 255, 190), 1.2, Qt::DashLine);
        painter.setPen(cursorPen);
        painter.drawEllipse(m_eraserCursor, radius, radius);
    }
}

void ScreenAnnotationOverlay::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }
    setFocus();
    m_lastPoint = event->pos();
    if (m_tool == AnnotationTool::Eraser) {
        m_erasing = true;
        m_eraseSnapshotPushed = false;
        updateEraserCursor(event->pos());
        eraseAt(event->pos());
        ensureZOrder();
        event->accept();
        return;
    }
    m_drawing = true;
    m_lastSamplePt = event->pos();
    // 先压快照再落笔：第 1 笔即可 Ctrl+Z 撤销（抬笔不再压栈，避免重复快照）
    pushUndoSnapshot();
    AnnotationStroke stroke;
    stroke.tool = m_tool;
    const QColor color = kStrokeColors[std::clamp(m_colorIndex, 0, kStrokeColorCount - 1)];
    stroke.r = static_cast<std::uint8_t>(color.red());
    stroke.g = static_cast<std::uint8_t>(color.green());
    stroke.b = static_cast<std::uint8_t>(color.blue());
    stroke.widthPx = annotationWidthForLevel(m_widthLevel);
    stroke.points.push_back(toStrokePoint(event->pos()));
    m_strokes.push_back(std::move(stroke));
    const qreal pad = static_cast<qreal>(annotationWidthForLevel(m_widthLevel)) * 0.5 + 4.0;
    update(QRectF(event->pos(), QSizeF(0.0, 0.0)).adjusted(-pad, -pad, pad, pad).toAlignedRect());
    ensureZOrder();
    event->accept();
}

void ScreenAnnotationOverlay::mouseMoveEvent(QMouseEvent* event) {
    if (m_tool == AnnotationTool::Eraser) {
        updateEraserCursor(event->pos());
        if (m_erasing) {
            eraseAt(event->pos());
        }
    }
    if (!m_drawing || m_strokes.empty()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    AnnotationStroke& stroke = m_strokes.back();
    if (stroke.tool == AnnotationTool::Pen || stroke.tool == AnnotationTool::Highlighter) {
        // 2px 采样滤波：过密采样点对画质无增益，却让 4K 重绘成本翻倍
        if (std::hypot(event->pos().x() - m_lastSamplePt.x(), event->pos().y() - m_lastSamplePt.y()) <
            kSampleStepPx) {
            event->accept();
            return;
        }
        const QPointF previous = m_lastSamplePt;
        m_lastSamplePt = event->pos();
        stroke.points.push_back(toStrokePoint(event->pos()));
        const qreal pad = annotationStrokeRenderWidth(stroke) * 0.5 + 3.0;
        // 仅刷新这一段笔迹的外扩包围盒
        update(QRectF(previous, event->pos()).normalized().adjusted(-pad, -pad, pad, pad).toAlignedRect());
    } else {
        const QRect before = strokeBoundingRect(stroke);
        if (stroke.points.size() >= 2) {
            stroke.points.back() = toStrokePoint(event->pos());
        } else {
            stroke.points.push_back(toStrokePoint(event->pos()));
        }
        const QRect after = strokeBoundingRect(stroke);
        update(before.united(after));
    }
    event->accept();
}

void ScreenAnnotationOverlay::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        QWidget::mouseReleaseEvent(event);
        return;
    }
    if (m_drawing && !m_strokes.empty()) {
        // 抬笔：把完成的这一笔增量烘焙进离屏缓存，下一次拖拽无需重建全部笔迹
        if (!m_cacheDirty && !m_bakedCache.isNull()) {
            const qreal dpr = devicePixelRatioF();
            QPainter painter(&m_bakedCache);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.scale(dpr, dpr);
            drawSingleStroke(painter, m_strokes.back());
        }
    }
    const QRect completedArea =
        (m_drawing && !m_strokes.empty()) ? strokeBoundingRect(m_strokes.back()) : QRect();
    m_drawing = false;
    m_erasing = false;
    m_eraseSnapshotPushed = false;
    if (!completedArea.isNull()) {
        update(completedArea);
    }
    if (m_tool == AnnotationTool::Eraser) {
        clearEraserCursorArtifacts();
    }
    event->accept();
}

void ScreenAnnotationOverlay::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        closeAnnotation();
        event->accept();
        return;
    }
    if (event->matches(QKeySequence::Undo)) {
        undo();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void ScreenAnnotationOverlay::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (m_toolbar == nullptr) {
        return;
    }
    m_toolbar->adjustSize();
    QScreen* screen = QGuiApplication::primaryScreen();
    if (screen != nullptr) {
        const QRect area = screen->availableGeometry();
        m_toolbar->move(area.center().x() - m_toolbar->width() / 2, area.top() + 12);
    }
    m_toolbar->show();
    ensureZOrder();
}

void ScreenAnnotationOverlay::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    if (m_toolbar != nullptr) {
        m_toolbar->hide();
    }
}

}  // namespace wpsrecorder::gui
