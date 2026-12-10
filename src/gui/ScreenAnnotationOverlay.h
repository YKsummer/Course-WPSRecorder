#pragma once

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QWidget>

#include <vector>

#include "AnnotationGeometry.h"

class QHideEvent;
class QPainter;
class QShowEvent;

namespace wpsrecorder::gui {

class AnnotationToolbar;

// 屏幕实时标注画板：全屏透明画布 + 独立深色工具条（排除捕获，只录笔迹）。
// 严格懒加载：仅首次开启时构造，关闭即清空笔迹/撤销栈并销毁。
class ScreenAnnotationOverlay : public QWidget {
    Q_OBJECT

public:
    explicit ScreenAnnotationOverlay(QWidget* parent = nullptr);
    ~ScreenAnnotationOverlay() override;

    // 供主控台/悬浮球主动收起（等价 Esc）
    void closeAnnotation();

signals:
    void closed();
    // 画幕被抬到最前（显示/按下开始绘制）：主控台据此把悬浮球重新顶到最上层
    void overlayRaised();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    friend class AnnotationToolbar;

    void setTool(AnnotationTool tool);
    void setColorIndex(int index);
    void setWidthLevel(int level);
    void undo();
    void clearAll();
    void setClickThrough(bool enabled);
    void refreshAfterEdit();
    void pushUndoSnapshot();
    void eraseAt(const QPointF& pos);
    AnnotationPointF toStrokePoint(const QPointF& pos) const;

    // Win32 层级：工具条绑定为画幕 Owned 窗口（内核保证 Owned 恒在 Owner 之上），
    // 并广播 overlayRaised 让悬浮球回到 TOPMOST
    void ensureZOrder();
    // 已结束笔迹烘焙到离屏 QImage：拖拽期只重绘当前一笔，2K/4K 下不再整屏重绘全部笔迹
    void rebuildBakedCache();
    void drawSingleStroke(QPainter& painter, const AnnotationStroke& stroke) const;
    void updateEraserCursor(const QPointF& pos);
    void clearEraserCursorArtifacts();

    AnnotationToolbar* m_toolbar = nullptr;
    std::vector<AnnotationStroke> m_strokes;
    std::vector<std::vector<AnnotationStroke>> m_undoStack;  // 快照上限 30 步

    AnnotationTool m_tool = AnnotationTool::Pen;
    int m_colorIndex = 0;
    int m_widthLevel = 1;  // 默认中号 5px
    bool m_clickThrough = false;
    bool m_drawing = false;
    bool m_erasing = false;
    bool m_eraseSnapshotPushed = false;
    QPointF m_lastPoint;
    QPointF m_eraserCursor;
    bool m_showEraserCursor = false;

    QImage m_bakedCache;
    bool m_cacheDirty = true;
    QPointF m_lastSamplePt;
    QRect m_lastEraserCursorRect;
};

}  // namespace wpsrecorder::gui
