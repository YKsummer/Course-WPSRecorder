#pragma once

#include <QWidget>

#include "FloatingBallPolicy.h"

class QMenu;
class QSystemTrayIcon;
class QTimer;
class QVariantAnimation;

namespace wpsrecorder::gui {

// 54px 蓝渐变桌面悬浮球：Idle 显示 --:--、录制 MM:SS、暂停加琥珀点；
// 悬停 150ms 侧拉胶囊（4 个 34×34 图标按钮，含快速截屏相机图标，贴边自动翻转且球锚点绝对坐标不动）。
// 独立常驻（parent=nullptr）+ MA_NOACTIVATE：点击/拖动/双击绝不唤起主控台。
class FloatingBallWidget : public QWidget {
    Q_OBJECT

public:
    explicit FloatingBallWidget(QWidget* parent = nullptr);
    ~FloatingBallWidget() override;

    void applyPolicy(const FloatingBallDecision& decision);
    void setRecordingState(bool recording, bool paused);
    void setElapsedSeconds(int seconds);
    // 托盘退避：录制开始收起悬浮球并激活托盘图标，停止后恢复
    void setTrayFallbackActive(bool active);
    // 主控台隐藏到托盘期间保持托盘图标可见；主控台呼出后按录制状态回收托盘图标
    void setMainWindowHidden(bool hidden);
    // 用户级显隐（设置页「显示桌面悬浮球」/ 右键「隐藏悬浮球」）：与托盘退避互不覆盖
    void setUserVisible(bool visible);
    bool isUserVisible() const { return m_userVisible; }
    // 画板开启态：第 3 枚按钮高亮为主控台蓝
    void setAnnotationActive(bool active);
    // 联动同步截屏格式文案（PNG / JPG / BMP）至右键菜单与系统托盘菜单
    void setScreenshotFormatLabel(const QString& format);
    // 供 --self-test-ball 在不弱化 WDA_EXCLUDEFROMCAPTURE 的前提下自绘展开态 4 按钮验收图
    void setExpandedImmediateForTest(bool expandLeft);

signals:
    void showMainRequested();
    void startRequested();
    void pauseResumeRequested();
    void stopRequested();
    void annotationToggleRequested();
    void screenshotRequested();
    void hideBallRequested();
    void quitRequested();

protected:
    bool nativeEvent(const QByteArray& eventType, void* message, long* result) override;
    void paintEvent(QPaintEvent* event) override;
    void enterEvent(QEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    void positionAtDefault();
    void applyExcludeFromCapture();
    void updateTrayMenu();
    void ensureTrayIcon();
    void refreshTrayVisibility();
    void showContextMenu(const QPoint& globalPos);
    void clampToVisibleArea();
    int dragThreshold() const;

    void setExpanded(bool expanded);
    void collapseImmediately();
    void applyExpansionGeometry();
    QRect ballRect() const;
    QRect capsuleButtonRect(int index) const;
    int capsuleButtonAt(const QPoint& local) const;
    void triggerCapsuleButton(int index);
    void triggerBallAction();
    QString timeText() const;
    bool recordingActive() const { return m_recording || m_paused; }

    FloatingBallDecision m_decision;
    QTimer* m_breathTimer = nullptr;
    QTimer* m_collapseTimer = nullptr;
    QVariantAnimation* m_expandAnimation = nullptr;
    QSystemTrayIcon* m_trayIcon = nullptr;
    QMenu* m_trayMenu = nullptr;
    QPoint m_dragOffset;
    QPoint m_dragStartGlobalPos;
    bool m_dragging = false;
    bool m_hasDragged = false;
    bool m_mainWindowHidden = false;
    bool m_trayFallbackActive = false;
    bool m_userVisible = true;
    bool m_recording = false;
    bool m_paused = false;
    bool m_annotationActive = false;
    bool m_expanded = false;
    bool m_expandLeft = false;
    int m_anchorWindowX = 0;  // 收起态窗口 X：展开/收起全过程球屏幕坐标不变的锚点
    int m_ballLeft = 0;       // 圆球在窗口内的 left（随展开进度平移）
    int m_hoveredButton = -1;
    int m_pressedButton = -1;
    int m_elapsedSeconds = 0;
    qreal m_breathPhase = 0.0;
    qreal m_expandProgress = 0.0;
    QString m_screenshotFormat = QStringLiteral("PNG");
};

}  // namespace wpsrecorder::gui
