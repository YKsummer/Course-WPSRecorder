#pragma once

#include <algorithm>
#include <cmath>

// 非对称双段音量曲线（设计文档 v12 第 3.1.4 节）：纯逻辑，零 Qt 依赖，
// 滑块刻度 0 ~ 1000，中点 500 为 100% (0.0 dB)，右半区按 0.2 dB 步进至 +10.0 dB。
namespace wpsrecorder::gui {

struct VolumeMapping {
    double linearGain = 1.0;  // 送入混音器的振幅乘子（静音时为 0.0）
    double dbValue = 0.0;     // 仅右半区 > 0（步进 0.2 dB，上限 +10.0 dB）
    int percent = 100;        // 仅左半区 0 ~ 100
    bool isBoost = false;
};

// 中点磁吸：仅在滑块释放时调用，吸附区间 [488, 512] -> 500；
// 拖拽过程不做吸附，保证 +0.2 dB 等最小增益档位可达。
inline int snapVolumeSlider(int sliderValue) {
    sliderValue = std::clamp(sliderValue, 0, 1000);
    if (sliderValue >= 488 && sliderValue <= 512) {
        return 500;
    }
    return sliderValue;
}

inline VolumeMapping mapSliderToVolume(int sliderValue, bool muted) {
    sliderValue = std::clamp(sliderValue, 0, 1000);
    VolumeMapping mapping{};
    if (sliderValue <= 500) {
        const double position = static_cast<double>(sliderValue) / 500.0;  // [0.0, 1.0]
        mapping.percent = static_cast<int>(std::lround(position * 100.0));
        mapping.linearGain = muted ? 0.0 : (static_cast<double>(mapping.percent) / 100.0);
        mapping.isBoost = false;
        mapping.dbValue = 0.0;
    } else {
        const double position = static_cast<double>(sliderValue - 500) / 500.0;  // (0.0, 1.0]
        // 按 0.2 dB 步进量化：共 50 档（+0.2 dB ~ +10.0 dB）
        const int steps = std::max(1, static_cast<int>(std::lround(position * 50.0)));
        mapping.dbValue = steps * 0.2;
        mapping.percent = 100;
        mapping.isBoost = true;
        mapping.linearGain = muted ? 0.0 : std::pow(10.0, mapping.dbValue / 20.0);
    }
    return mapping;
}

}  // namespace wpsrecorder::gui
