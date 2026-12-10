#pragma once

#include <QObject>

#include <vector>

#include "common/CoreTypes.h"

namespace wpsrecorder::gui {

class RegionScreenOverlay;

// 多屏异构 DPI 区域选择器协调器：
// 为每块物理显示器分别创建一个独立的纯不透明全屏遮罩窗口，彻底消除 Qt 5.15 下
// 单个 QWidget 横跨不同 DPI 屏幕（如主屏 125% + 副屏竖屏 100%）造成的准星与选框偏移。
class RegionSelector : public QObject {
    Q_OBJECT

public:
    explicit RegionSelector(QObject* parent = nullptr);
    ~RegionSelector() override;

    void begin();
    void closeAll();

signals:
    void recordRequested(const wpsrecorder::core::RectI& physicalRect);
    void selectionCanceled();

private:
    friend class RegionScreenOverlay;

    void onOverlayActivated(RegionScreenOverlay* activeOverlay);
    void onOverlayCommit(const wpsrecorder::core::RectI& physicalRect);
    void onOverlayCancel();
    void teardownOverlays();

    std::vector<RegionScreenOverlay*> m_overlays;
    bool m_finished = false;
};

}  // namespace wpsrecorder::gui
