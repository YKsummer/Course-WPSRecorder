#pragma once

#include "common/SystemProbe.h"

// 悬浮球跨代隐身策略（设计文档 v12 第 2.1 / 3.3 节）：
// Win10 2004+ 动态调用 SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) 隐身；
// Win7 SP1 / Win10 1803~1909 严禁回退 WDA_MONITOR，录制期间必须收起至系统托盘。
namespace wpsrecorder::gui {

// 侧拉胶囊标准尺寸常量（4 枚 34px 矢量按钮：启停/停止/画板/截屏），供控件与单测同源共享
inline constexpr int kFloatingBallDiameter = 54;
inline constexpr int kFloatingBallMargin = 6;
inline constexpr int kFloatingBallZone = kFloatingBallDiameter + kFloatingBallMargin * 2;  // 66
inline constexpr int kFloatingBallButtonSize = 34;
inline constexpr int kFloatingBallButtonGap = 4;
inline constexpr int kFloatingBallButtonPad = 5;
inline constexpr int kFloatingBallButtonCount = 4;
inline constexpr int kFloatingBallExtraWidth = kFloatingBallButtonCount * kFloatingBallButtonSize +
                                               (kFloatingBallButtonCount - 1) * kFloatingBallButtonGap +
                                               2 * kFloatingBallButtonPad;  // 158
inline constexpr int kFloatingBallExpandedWidth = kFloatingBallZone + kFloatingBallExtraWidth;  // 224

// 侧拉胶囊展开几何：纯数学计算，便于单测锁定「球锚点绝对坐标纹丝不动」
struct FloatingBallExpandedLayout {
    bool expandLeft = false;  // true：胶囊向球左侧展开；false：向右侧展开
    int windowX = 0;          // 展开态窗口左上角 X（窗口宽度 = expandedWidth）
    int ballLeft = 0;         // 圆球在本窗口内的 left（窗口宽度变化时同步平移，保证屏幕坐标不变）
};

// ballScreenX：收起态球在屏幕上的 left；workLeft/workRight：所在屏可用工作区左右边界；
// ballZone：球体占位宽度（收起态窗口宽＝该值）；expandedWidth：展开态总宽；edgeMargin：贴边安全余量
inline FloatingBallExpandedLayout computeExpandedLayout(int ballScreenX, int workLeft, int workRight,
                                                        int ballZone, int expandedWidth, int edgeMargin) {
    FloatingBallExpandedLayout layout;
    const int extra = expandedWidth - ballZone;
    const int rightSpace = workRight - (ballScreenX + ballZone);
    const bool preferLeft = rightSpace < extra + edgeMargin;
    if (preferLeft) {
        const int leftWindowX = ballScreenX - extra;
        // 左右都不足时仍保持右侧展开（宁溢出屏幕也不让球在展开瞬间跳位）
        if (leftWindowX >= workLeft) {
            layout.expandLeft = true;
            layout.windowX = leftWindowX;
            layout.ballLeft = extra;
            return layout;
        }
    }
    layout.expandLeft = false;
    layout.windowX = ballScreenX;
    layout.ballLeft = 0;
    return layout;
}

enum class FloatingBallStrategy {
    ExcludeFromCapture = 0,  // 悬浮球常驻桌面但不进入录屏画面
    TrayFallback = 1,        // 录制期间隐藏悬浮球，改由系统托盘接管控制
};

struct FloatingBallDecision {
    FloatingBallStrategy strategy = FloatingBallStrategy::TrayFallback;
    bool callDisplayAffinity = false;  // 是否动态调用 SetWindowDisplayAffinity
    bool hideDuringRecording = true;   // 录制期间是否隐藏悬浮球
    // 任何代际都不得调用 WDA_MONITOR（0x00000001），否则录屏画面出现黑圆块
    bool allowMonitorAffinity = false;
};

class FloatingBallPolicy {
public:
    // WDA_EXCLUDEFROMCAPTURE：Win10 2004 (Build 19041) 起支持
    static constexpr unsigned long kExcludeFromCaptureAffinity = 0x00000011;

    static FloatingBallDecision decide(const common::OsVersionInfo& version) {
        const bool supportsExcludeFromCapture =
            version.major > 10 || (version.major == 10 && version.build >= 19041) ||
            version.isWin10_2004OrGreater;
        FloatingBallDecision decision;
        if (supportsExcludeFromCapture) {
            decision.strategy = FloatingBallStrategy::ExcludeFromCapture;
            decision.callDisplayAffinity = true;
            decision.hideDuringRecording = false;
        } else {
            decision.strategy = FloatingBallStrategy::TrayFallback;
            decision.callDisplayAffinity = false;
            decision.hideDuringRecording = true;
        }
        decision.allowMonitorAffinity = false;
        return decision;
    }
};

}  // namespace wpsrecorder::gui
