#pragma once

#include <QRect>
#include <QTimer>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <vector>

#include "PreviewFrameSlot.h"
#include "PreviewWatermarkGeometry.h"

class QPainter;

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11VideoContext;
struct ID3D11VideoDevice;
struct ID3D11VideoProcessor;
struct ID3D11VideoProcessorEnumerator;
struct ID3D11VideoProcessorInputView;
struct ID3D11VideoProcessorOutputView;
struct IDXGISwapChain;

namespace wpsrecorder::gui {

class WatermarkEditOverlay;

// 预览画布可编辑水印：归一化边界 + 当前透明度（0% 不透明 / 100% 全透明）
struct EditableWatermark {
    int index = -1;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
    bool isImage = false;
    bool isCamera = false;
    bool lockAspectRatio = false;
    int transparencyPercent = 0;
};

// 纯 D3D11 实时预览画布（M2-S3a-3）：
// - 裸 Win32 WS_CHILD 宿主窗口按需创建/销毁，绝不给 Qt 控件打 WA_NativeWindow 标记；
// - 录制/待机线程只做单槽覆盖式递交（丢旧保新），UI 33ms 定时器消费，预览绝不反压编码；
// - D3D11/交换链任何失败均记录日志并回退 QPainter 软绘，停止/关闭预览立即释放 GPU 与暂存内存。
class PreviewCanvasWidget : public QWidget {
    Q_OBJECT

public:
    explicit PreviewCanvasWidget(QWidget* parent = nullptr);
    ~PreviewCanvasWidget() override;

    // 录制线程安全调用：丢旧保新，绝不阻塞
    void submitFrameBgra(const std::uint8_t* bgra, int width, int height, int stride);

    // 仅在录制中/待机取景且预览开启时置 true；停止或关闭预览时立即释放所有 GPU/CPU 缓冲
    void setPreviewActive(bool active);
    bool isPreviewActive() const { return m_active; }
    bool isUsingD3D11() const { return m_d3dReady; }

    // 无画面场景（纯音频/窗口关闭/预览关闭）的居中提示文案
    void setIdleHintText(const QString& text);

    // 纯数学辅助（便于单测）：计算等比居中目标矩形（黑边填充）
    static QRect computeAspectFitRect(int srcW, int srcH, int dstW, int dstH);

    // 预览画布交互式水印场景编辑（拖拽移动/8 向手柄缩放/滚轮调透明度/右键隐藏或删除）
    void setEditableWatermarks(const std::vector<EditableWatermark>& items);
    int selectedWatermarkIndex() const { return m_selectedWatermark; }
    // 点击画布以外区域 / 主控台失焦时立即取消蓝框选中
    void clearWatermarkSelection();

signals:
    void watermarkBoundsEdited(int index, float x, float y, float width, float height);
    void watermarkOpacityEdited(int index, int transparencyPercent);
    void watermarkVisibilityToggled(int index, bool visible);
    void watermarkDeleted(int index);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void moveEvent(QMoveEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private slots:
    void onPresentTick();

private:
    friend class WatermarkEditOverlay;

    // 覆盖层（原生 Qt 子窗口，SetWindowPos 提到裸 Win32 D3D 宿主之上）回调
    void paintWatermarkOverlay(QPainter& painter);
    void editOverlayPress(const QPoint& pos);
    void editOverlayMove(const QPoint& pos);
    void editOverlayRelease(const QPoint& pos);
    void editOverlayWheel(const QPoint& pos, int delta);
    void editOverlayLeave();
    void editOverlayContextMenu(const QPoint& pos, const QPoint& globalPos);
    void ensureEditOverlay();
    void syncEditOverlay();
    void updateOverlayVisibility();
    // 严格前景门控：主控台必须是 ForegroundWindow 且可见/非最小化，覆盖层才允许出现
    bool isMainWindowForeground();
    QRect editableRect(const EditableWatermark& item) const;
    int watermarkHitTest(const QPoint& pos) const;

    bool initD3D11();
    bool ensureD3D11InputResources(int srcW, int srcH);
    bool resizeSwapChainIfNeeded(int dstW, int dstH);
    bool renderFrameD3D11(const std::uint8_t* bgra, int srcW, int srcH);
    void releaseD3D11();
    void ensureNativeHost();
    void syncNativeHostGeometry();
    void destroyNativeHost();

    void* m_renderHwnd = nullptr;  // HWND：按需创建的裸 Win32 子窗口
    QRect m_hostPhysRect;
    QString m_idleHintText;
    QTimer m_presentTimer;
    std::atomic<bool> m_presentScheduled{false};
    bool m_active = false;
    bool m_d3dAttempted = false;
    bool m_d3dReady = false;

    PreviewFrameSlot m_frameSlot;
    std::vector<std::uint8_t> m_renderScratch;  // UI 线程复用，零热路径分配
    std::vector<std::uint8_t> m_fallbackBgra;   // 软绘兜底最近一帧
    int m_fallbackW = 0;
    int m_fallbackH = 0;

    // 交互式水印编辑状态
    QWidget* m_editOverlay = nullptr;
    QTimer* m_overlaySyncTimer = nullptr;
    std::vector<EditableWatermark> m_editables;
    int m_sourceW = 0;  // 最近一帧源尺寸（UI 线程更新）
    int m_sourceH = 0;
    int m_selectedWatermark = -1;
    int m_hoveredWatermark = -1;
    bool m_draggingWatermark = false;
    bool m_resizingWatermark = false;
    ResizeHandle m_activeHandle = ResizeHandle::None;
    bool m_overlayMenuOpen = false;  // 右键菜单弹出期间禁止前景门控隐藏覆盖层
    PreviewPointF m_dragStartNorm;
    PreviewRectF m_dragOriginBounds;

    // D3D11 对象（严格懒加载，待机/预览关闭时全为 nullptr）
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    IDXGISwapChain* m_swapChain = nullptr;
    ID3D11VideoDevice* m_videoDevice = nullptr;
    ID3D11VideoContext* m_videoContext = nullptr;
    ID3D11VideoProcessorEnumerator* m_vpEnum = nullptr;
    ID3D11VideoProcessor* m_vp = nullptr;
    ID3D11VideoProcessorOutputView* m_vpOutView = nullptr;
    ID3D11Texture2D* m_inputTex = nullptr;
    ID3D11VideoProcessorInputView* m_inputView = nullptr;
    int m_texW = 0;
    int m_texH = 0;
    int m_swapW = 0;
    int m_swapH = 0;
};

}  // namespace wpsrecorder::gui
