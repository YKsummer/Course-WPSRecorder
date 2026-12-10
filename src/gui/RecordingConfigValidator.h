#pragma once

#include <string>

#include "codec/MediaEncoderMuxer.h"
#include "common/CoreTypes.h"

// 录制参数互斥防呆状态机（设计文档 v12 第 3.1 节）：
// “不录屏”与“不录音频”严禁同时生效；非法变更一律拒绝并回滚，由 UI 弹出琥珀色警示横幅。
namespace wpsrecorder::gui {

enum class CaptureMode {
    FullScreen = 0,
    Window = 1,
    Region = 2,
    None = 3,  // 不录屏（纯音频）
};

enum class AudioMode {
    SystemOnly = 0,
    MicrophoneOnly = 1,
    Mixed = 2,
    MixedDualTrack = 3,
    None = 4,  // 不录音频
};

struct RecordingConfigState {
    CaptureMode captureMode = CaptureMode::FullScreen;
    AudioMode audioMode = AudioMode::Mixed;
    core::ContainerFormat container = core::ContainerFormat::Mp4;
};

// 设置页开放的录制参数（帧率/采样率/编码器偏好），缺省与非法值统一回退默认
struct CaptureProfile {
    int fps = 30;
    int audioSampleRate = 48000;
    core::VideoEncoderPreference encoderPreference = core::VideoEncoderPreference::Auto;
};

inline bool isSupportedCaptureFps(int fps) {
    return fps == 15 || fps == 24 || fps == 30 || fps == 45 || fps == 60 || fps == 120;
}

// 设置页视频码率档位（kbps）：0 = 自动/编码器默认，非法值一律回退自动
inline int normalizeVideoBitrateKbps(int kbps) {
    switch (kbps) {
        case 2500:
        case 5000:
        case 10000:
        case 20000:
            return kbps;
        default:
            return 0;
    }
}

// 录制倒计时档位：仅支持关闭/3 秒/5 秒
inline int normalizeCountdownSeconds(int seconds) {
    return (seconds == 3 || seconds == 5) ? seconds : 0;
}

// 鼠标点击高亮：颜色 0..3（科技蓝/珊瑚红/琥珀金/翠绿），半径 28/38/48px
inline int normalizeClickHighlightColor(int index) {
    return (index >= 0 && index <= 3) ? index : 0;
}

inline int normalizeClickHighlightRadius(int radiusPx) {
    return (radiusPx == 28 || radiusPx == 48) ? radiusPx : 38;
}

inline core::ColorRgba cursorClickHighlightColor(int index) {
    switch (index) {
        case 1:
            return core::ColorRgba{239, 68, 68, 220};  // 珊瑚红
        case 2:
            return core::ColorRgba{245, 158, 11, 220};  // 琥珀金
        case 3:
            return core::ColorRgba{16, 185, 129, 220};  // 翠绿
        default:
            return core::ColorRgba{59, 130, 246, 220};  // 科技蓝
    }
}

inline CaptureProfile normalizeCaptureProfile(int fps, int audioSampleRate, int encoderValue) {
    CaptureProfile profile;
    profile.fps = isSupportedCaptureFps(fps) ? fps : 30;
    profile.audioSampleRate = (audioSampleRate == 44100) ? 44100 : 48000;
    if (encoderValue >= static_cast<int>(core::VideoEncoderPreference::Auto) &&
        encoderValue <= static_cast<int>(core::VideoEncoderPreference::SoftwareX264)) {
        profile.encoderPreference = static_cast<core::VideoEncoderPreference>(encoderValue);
    }
    return profile;
}

struct ConfigChangeResult {
    bool accepted = true;
    bool rolledBack = false;   // true 表示触发本次变更的控件必须回滚到上一合法选项
    std::string warning;       // 非阻塞琥珀色横幅文案，空串表示无警告
    RecordingConfigState state;
};

class RecordingConfigValidator {
public:
    static constexpr const char* kBothDisabledWarning = "无法同时关闭录屏与录音，请至少保留一项采集源";
    static constexpr const char* kWavAudioAutoEnabled = "WAV 为纯音频容器，已自动启用系统声采集";

    static ConfigChangeResult applyCaptureMode(const RecordingConfigState& current, CaptureMode next) {
        ConfigChangeResult result;
        result.state = current;
        if (next == CaptureMode::None && current.audioMode == AudioMode::None) {
            result.accepted = false;
            result.rolledBack = true;
            result.warning = kBothDisabledWarning;
            return result;
        }
        result.state.captureMode = next;
        return result;
    }

    static ConfigChangeResult applyAudioMode(const RecordingConfigState& current, AudioMode next) {
        ConfigChangeResult result;
        result.state = current;
        if (next == AudioMode::None && current.captureMode == CaptureMode::None) {
            result.accepted = false;
            result.rolledBack = true;
            result.warning = kBothDisabledWarning;
            return result;
        }
        result.state.audioMode = next;
        return result;
    }

    static ConfigChangeResult applyContainer(const RecordingConfigState& current, core::ContainerFormat next) {
        ConfigChangeResult result;
        result.state = current;
        result.state.container = next;
        // WAV 容器无视频轨：必须保证音频采集开启，否则产物为空
        if (next == core::ContainerFormat::Wav && result.state.audioMode == AudioMode::None) {
            result.state.audioMode = AudioMode::SystemOnly;
            result.warning = kWavAudioAutoEnabled;
        }
        return result;
    }
};

}  // namespace wpsrecorder::gui
