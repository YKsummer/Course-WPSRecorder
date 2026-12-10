#pragma once

#include <algorithm>

// M1 交互体验收口：主控台显隐决策与悬浮球边界钳位（纯逻辑，无 Qt 依赖，便于无头单测）
namespace wpsrecorder::gui {

struct IntPoint {
    int x = 0;
    int y = 0;
};

// 开始录制成功后是否需要把主控台隐藏到系统托盘（受设置项 General/MinimizeMainOnRecord 控制）
inline bool shouldHideMainOnRecordStart(bool minimizeSettingEnabled) {
    return minimizeSettingEnabled;
}

// 结束录制（或启动失败回退空闲）后是否需要呼出主控台：自动最小化过或当前不可见都必须呼出
inline bool shouldRestoreMainOnRecordStop(bool autoMinimized, bool mainVisible) {
    return autoMinimized || !mainVisible;
}

// 拖拽防误触：按下后累计位移达到阈值才视为拖拽，避免单击被吃掉
inline bool isDragGesture(int deltaX, int deltaY, int threshold) {
    const long long limit = std::max(1, threshold);
    const long long dx = deltaX;
    const long long dy = deltaY;
    return dx * dx + dy * dy >= limit * limit;
}

// 悬浮球边界钳位：左上角限制在屏幕可用区内，保证整球不会拖出任务栏或屏幕外
inline IntPoint clampFloatingBallToArea(int x, int y, int ballWidth, int ballHeight, int areaX, int areaY,
                                        int areaWidth, int areaHeight) {
    const int maxX = areaX + std::max(0, areaWidth - std::max(0, ballWidth));
    const int maxY = areaY + std::max(0, areaHeight - std::max(0, ballHeight));
    return IntPoint{std::clamp(x, areaX, maxX), std::clamp(y, areaY, maxY)};
}

}  // namespace wpsrecorder::gui
