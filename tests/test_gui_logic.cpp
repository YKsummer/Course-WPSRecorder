// M1-S4 GUI 纯逻辑与 Win32 热键仲裁单元测试（无需 QApplication 窗口循环）
// 覆盖：VolumeCurve / RecordingConfigValidator / FloatingBallPolicy / HotkeyConflictArbiter / WindowInteractionPolicy

#include <gtest/gtest.h>
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "FloatingBallPolicy.h"
#include "HotkeyConflictArbiter.h"
#include "AnnotationGeometry.h"
#include "PreviewFrameSlot.h"
#include "PreviewWatermarkGeometry.h"
#include "RecordingConfigValidator.h"
#include "TimelineMath.h"
#include "VolumeCurve.h"
#include "WindowInteractionPolicy.h"
#include "common/SystemProbe.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::common::OsVersionInfo;
using wpsrecorder::common::SystemProbe;
using wpsrecorder::core::VideoEncoderPreference;
using wpsrecorder::gui::AudioMode;
using wpsrecorder::gui::CaptureMode;
using wpsrecorder::gui::FloatingBallPolicy;
using wpsrecorder::gui::FloatingBallStrategy;
using wpsrecorder::gui::HotkeyAction;
using wpsrecorder::gui::HotkeyBinding;
using wpsrecorder::gui::HotkeyBindings;
using wpsrecorder::gui::HotkeyConflictArbiter;
using wpsrecorder::gui::HotkeyConflictLevel;
using wpsrecorder::gui::RecordingConfigState;
using wpsrecorder::gui::RecordingConfigValidator;
using wpsrecorder::gui::snapVolumeSlider;

constexpr double kTolerance = 1e-9;
constexpr double kBoostTolerance = 1e-6;

// 热键占坑守卫：确保用例结束必定释放 RegisterHotKey 注册
class ScopedHotkeyRegistration {
public:
    ScopedHotkeyRegistration(int id, UINT modifiers, UINT virtualKey) : m_id(id) {
        m_registered = RegisterHotKey(nullptr, id, modifiers | MOD_NOREPEAT, virtualKey) != FALSE;
    }
    ~ScopedHotkeyRegistration() {
        if (m_registered) {
            UnregisterHotKey(nullptr, m_id);
        }
    }
    ScopedHotkeyRegistration(const ScopedHotkeyRegistration&) = delete;
    ScopedHotkeyRegistration& operator=(const ScopedHotkeyRegistration&) = delete;

    bool isRegistered() const { return m_registered; }

private:
    int m_id = 0;
    bool m_registered = false;
};

}  // namespace

// -------------------- VolumeCurve：非对称双段映射 --------------------

TEST(TVlm001VolumeCurve, LeftHalfMapsLinearlyToPercent) {
    const auto silent = wpsrecorder::gui::mapSliderToVolume(0, false);
    EXPECT_EQ(silent.percent, 0);
    EXPECT_DOUBLE_EQ(silent.linearGain, 0.0);
    EXPECT_FALSE(silent.isBoost);

    const auto half = wpsrecorder::gui::mapSliderToVolume(250, false);
    EXPECT_EQ(half.percent, 50);
    EXPECT_NEAR(half.linearGain, 0.5, kTolerance);
    EXPECT_DOUBLE_EQ(half.dbValue, 0.0);

    const auto unity = wpsrecorder::gui::mapSliderToVolume(500, false);
    EXPECT_EQ(unity.percent, 100);
    EXPECT_NEAR(unity.linearGain, 1.0, kTolerance);
    EXPECT_DOUBLE_EQ(unity.dbValue, 0.0);
    EXPECT_FALSE(unity.isBoost);
}

TEST(TVlm002VolumeCurve, RightHalfStepsTwoTenthsDecibel) {
    const auto firstStep = wpsrecorder::gui::mapSliderToVolume(510, false);
    EXPECT_TRUE(firstStep.isBoost);
    EXPECT_NEAR(firstStep.dbValue, 0.2, kTolerance);
    EXPECT_EQ(firstStep.percent, 100);
    EXPECT_NEAR(firstStep.linearGain, std::pow(10.0, 0.2 / 20.0), kBoostTolerance);

    const auto maximum = wpsrecorder::gui::mapSliderToVolume(1000, false);
    EXPECT_TRUE(maximum.isBoost);
    EXPECT_NEAR(maximum.dbValue, 10.0, kTolerance);
    EXPECT_NEAR(maximum.linearGain, 3.1622776601683795, kBoostTolerance);
}

TEST(TVlm003VolumeCurve, MuteZeroesGainAndClampsOutOfRange) {
    EXPECT_DOUBLE_EQ(wpsrecorder::gui::mapSliderToVolume(500, true).linearGain, 0.0);
    const auto mutedBoost = wpsrecorder::gui::mapSliderToVolume(1000, true);
    EXPECT_DOUBLE_EQ(mutedBoost.linearGain, 0.0);
    EXPECT_NEAR(mutedBoost.dbValue, 10.0, kTolerance);

    const auto belowZero = wpsrecorder::gui::mapSliderToVolume(-120, false);
    EXPECT_EQ(belowZero.percent, 0);
    const auto aboveMax = wpsrecorder::gui::mapSliderToVolume(4000, false);
    EXPECT_NEAR(aboveMax.dbValue, 10.0, kTolerance);
}

TEST(TVlm004VolumeCurve, SnapZoneOnlyAppliesOnSliderRelease) {
    EXPECT_EQ(snapVolumeSlider(488), 500);
    EXPECT_EQ(snapVolumeSlider(500), 500);
    EXPECT_EQ(snapVolumeSlider(512), 500);
    EXPECT_EQ(snapVolumeSlider(487), 487);
    EXPECT_EQ(snapVolumeSlider(513), 513);
    // 映射本身不做磁吸：+0.2 dB 最小档位必须可达
    EXPECT_NEAR(wpsrecorder::gui::mapSliderToVolume(510, false).dbValue, 0.2, kTolerance);
}

// -------------------- RecordingConfigValidator：互斥防呆状态机 --------------------

TEST(TCfg001RecordingConfig, BothDisabledIsRejectedWithRollback) {
    RecordingConfigState state;
    ASSERT_EQ(state.captureMode, CaptureMode::FullScreen);
    ASSERT_EQ(state.audioMode, AudioMode::Mixed);

    const auto toNoCapture = RecordingConfigValidator::applyCaptureMode(state, CaptureMode::None);
    ASSERT_TRUE(toNoCapture.accepted);
    ASSERT_EQ(toNoCapture.state.captureMode, CaptureMode::None);
    EXPECT_TRUE(toNoCapture.warning.empty());
    state = toNoCapture.state;

    const auto toNoAudio = RecordingConfigValidator::applyAudioMode(state, AudioMode::None);
    EXPECT_FALSE(toNoAudio.accepted);
    EXPECT_TRUE(toNoAudio.rolledBack);
    EXPECT_EQ(toNoAudio.warning, RecordingConfigValidator::kBothDisabledWarning);
    EXPECT_EQ(toNoAudio.state.captureMode, CaptureMode::None);
    EXPECT_EQ(toNoAudio.state.audioMode, AudioMode::Mixed);
}

TEST(TCfg002RecordingConfig, ReverseDirectionAlsoRejected) {
    RecordingConfigState state;
    state.audioMode = AudioMode::None;
    const auto toNoCapture = RecordingConfigValidator::applyCaptureMode(state, CaptureMode::None);
    EXPECT_FALSE(toNoCapture.accepted);
    EXPECT_TRUE(toNoCapture.rolledBack);
    EXPECT_EQ(toNoCapture.warning, RecordingConfigValidator::kBothDisabledWarning);
    EXPECT_EQ(toNoCapture.state.captureMode, CaptureMode::FullScreen);
    EXPECT_EQ(toNoCapture.state.audioMode, AudioMode::None);

    // 只关闭录屏（音频仍开启）合法
    RecordingConfigState audioOnlyState;
    audioOnlyState.audioMode = AudioMode::SystemOnly;
    const auto audioOnly = RecordingConfigValidator::applyCaptureMode(audioOnlyState, CaptureMode::None);
    EXPECT_TRUE(audioOnly.accepted);
    EXPECT_FALSE(audioOnly.rolledBack);
    EXPECT_EQ(audioOnly.state.captureMode, CaptureMode::None);
}

TEST(TCfg003RecordingConfig, WavContainerAutoEnablesAudio) {
    RecordingConfigState state;
    state.audioMode = AudioMode::None;
    const auto toWav = RecordingConfigValidator::applyContainer(state, wpsrecorder::core::ContainerFormat::Wav);
    EXPECT_TRUE(toWav.accepted);
    EXPECT_EQ(toWav.state.container, wpsrecorder::core::ContainerFormat::Wav);
    EXPECT_EQ(toWav.state.audioMode, AudioMode::SystemOnly);
    EXPECT_EQ(toWav.warning, RecordingConfigValidator::kWavAudioAutoEnabled);

    RecordingConfigState withAudio;
    const auto keepAudio = RecordingConfigValidator::applyContainer(withAudio, wpsrecorder::core::ContainerFormat::Wav);
    EXPECT_TRUE(keepAudio.accepted);
    EXPECT_EQ(keepAudio.state.audioMode, AudioMode::Mixed);
    EXPECT_TRUE(keepAudio.warning.empty());

    const auto backToMp4 =
        RecordingConfigValidator::applyContainer(keepAudio.state, wpsrecorder::core::ContainerFormat::Mp4);
    EXPECT_TRUE(backToMp4.accepted);
    EXPECT_EQ(backToMp4.state.container, wpsrecorder::core::ContainerFormat::Mp4);
    EXPECT_EQ(backToMp4.state.audioMode, AudioMode::Mixed);
}

// -------------------- CaptureProfile：设置页帧率/采样率/编码器回退 --------------------

TEST(TCfg004CaptureProfile, InvalidValuesFallBackToDefaults) {
    const auto fallback = wpsrecorder::gui::normalizeCaptureProfile(-1, 22050, 99);
    EXPECT_EQ(fallback.fps, 30);
    EXPECT_EQ(fallback.audioSampleRate, 48000);
    EXPECT_EQ(fallback.encoderPreference, VideoEncoderPreference::Auto);

    // 旧配置文件/手改 ini 的越界值同样安全回退
    const auto legacy = wpsrecorder::gui::normalizeCaptureProfile(50, 96000, -3);
    EXPECT_EQ(legacy.fps, 30);
    EXPECT_EQ(legacy.audioSampleRate, 48000);
    EXPECT_EQ(legacy.encoderPreference, VideoEncoderPreference::Auto);
}

TEST(TCfg005CaptureProfile, AcceptsOpenValuesAndAllEncoderPreferences) {
    const auto high = wpsrecorder::gui::normalizeCaptureProfile(
        60, 44100, static_cast<int>(VideoEncoderPreference::HardwareQsv));
    EXPECT_EQ(high.fps, 60);
    EXPECT_EQ(high.audioSampleRate, 44100);
    EXPECT_EQ(high.encoderPreference, VideoEncoderPreference::HardwareQsv);

    for (int value = 0; value <= 4; ++value) {
        EXPECT_EQ(static_cast<int>(
                      wpsrecorder::gui::normalizeCaptureProfile(30, 48000, value).encoderPreference),
                  value);
    }

    // 6 档帧率全部合法，非法值回退 30
    for (const int fps : {15, 24, 30, 45, 60, 120}) {
        EXPECT_EQ(wpsrecorder::gui::normalizeCaptureProfile(fps, 48000, 0).fps, fps);
    }
    EXPECT_EQ(wpsrecorder::gui::normalizeCaptureProfile(50, 48000, 0).fps, 30);
}

// -------------------- PreviewCanvas：等比居中与单槽丢旧保新 --------------------

TEST(TPrv001AspectFitRect, KeepsAspectRatioWithLetterbox) {
    const auto landscape = wpsrecorder::gui::computeAspectFitRect(2560, 1440, 480, 270);
    EXPECT_EQ(landscape.x, 0);
    EXPECT_EQ(landscape.y, 0);
    EXPECT_EQ(landscape.width, 480);
    EXPECT_EQ(landscape.height, 270);

    const auto portrait = wpsrecorder::gui::computeAspectFitRect(1080, 1920, 480, 270);
    EXPECT_EQ(portrait.height, 270);
    EXPECT_GE(portrait.width, 151);
    EXPECT_LE(portrait.width, 152);
    EXPECT_EQ(portrait.x, (480 - portrait.width) / 2);
    EXPECT_EQ(portrait.y, 0);

    const auto invalid = wpsrecorder::gui::computeAspectFitRect(0, 0, 480, 270);
    EXPECT_EQ(invalid.width, 0);
    EXPECT_EQ(invalid.height, 0);
}

TEST(TPrv002DropOldKeepLatest, KeepsOnlyLatestFrameAndClears) {
    wpsrecorder::gui::PreviewFrameSlot slot;
    std::vector<std::uint8_t> output;
    int width = 0;
    int height = 0;
    EXPECT_FALSE(slot.take(output, width, height));

    std::vector<std::uint8_t> first(16, 0x11);
    std::vector<std::uint8_t> second(16, 0x22);
    std::vector<std::uint8_t> third(16, 0x33);
    slot.submit(first.data(), 2, 2, 8);
    slot.submit(second.data(), 2, 2, 8);
    slot.submit(third.data(), 2, 2, 8);

    ASSERT_TRUE(slot.take(output, width, height));
    EXPECT_EQ(width, 2);
    EXPECT_EQ(height, 2);
    ASSERT_EQ(output.size(), 16u);
    EXPECT_EQ(output.front(), 0x33) << "连续递交 3 帧后只保留最新帧";

    EXPECT_FALSE(slot.take(output, width, height));
    slot.clearAndShrink();
    EXPECT_FALSE(slot.hasFrame());
}

// -------------------- FloatingBallPolicy：跨代隐身 vs 托盘退避 --------------------

TEST(TFb001FloatingBallPolicy, Win7AndWin10Pre2004FallBackToTray) {
    const OsVersionInfo win7 = SystemProbe::detectOsVersionFromRaw(6, 1, 7601, 1);
    const auto win7Decision = FloatingBallPolicy::decide(win7);
    EXPECT_EQ(win7Decision.strategy, FloatingBallStrategy::TrayFallback);
    EXPECT_FALSE(win7Decision.callDisplayAffinity);
    EXPECT_TRUE(win7Decision.hideDuringRecording);

    const OsVersionInfo win10_1809 = SystemProbe::detectOsVersionFromRaw(10, 0, 17763, 0);
    EXPECT_EQ(FloatingBallPolicy::decide(win10_1809).strategy, FloatingBallStrategy::TrayFallback);

    const OsVersionInfo win10_1909 = SystemProbe::detectOsVersionFromRaw(10, 0, 18363, 0);
    EXPECT_EQ(FloatingBallPolicy::decide(win10_1909).strategy, FloatingBallStrategy::TrayFallback);
}

TEST(TFb002FloatingBallPolicy, Win10_2004AndWin11UseExcludeFromCapture) {
    const OsVersionInfo win10_2004 = SystemProbe::detectOsVersionFromRaw(10, 0, 19041, 0);
    const auto decision2004 = FloatingBallPolicy::decide(win10_2004);
    EXPECT_EQ(decision2004.strategy, FloatingBallStrategy::ExcludeFromCapture);
    EXPECT_TRUE(decision2004.callDisplayAffinity);
    EXPECT_FALSE(decision2004.hideDuringRecording);

    const OsVersionInfo win11 = SystemProbe::detectOsVersionFromRaw(10, 0, 22621, 0);
    const auto decisionWin11 = FloatingBallPolicy::decide(win11);
    EXPECT_EQ(decisionWin11.strategy, FloatingBallStrategy::ExcludeFromCapture);
    EXPECT_TRUE(decisionWin11.callDisplayAffinity);
}

TEST(TFb003FloatingBallPolicy, MonitorAffinityIsNeverAllowed) {
    const OsVersionInfo versions[] = {
        SystemProbe::detectOsVersionFromRaw(6, 1, 7601, 1),
        SystemProbe::detectOsVersionFromRaw(10, 0, 17763, 0),
        SystemProbe::detectOsVersionFromRaw(10, 0, 19041, 0),
        SystemProbe::detectOsVersionFromRaw(10, 0, 22621, 0),
    };
    for (const OsVersionInfo& version : versions) {
        const auto decision = FloatingBallPolicy::decide(version);
        EXPECT_FALSE(decision.allowMonitorAffinity);
        EXPECT_EQ(FloatingBallPolicy::kExcludeFromCaptureAffinity, 0x11ul);
        EXPECT_NE(FloatingBallPolicy::kExcludeFromCaptureAffinity, 0x01ul);  // 严禁 WDA_MONITOR
    }
}

// -------------------- HotkeyConflictArbiter：三级冲突仲裁 --------------------

TEST(THk001HotkeyArbiter, DefaultBindingsMatchDesign) {
    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();
    EXPECT_EQ(bindings[static_cast<int>(HotkeyAction::StartStop)].toDisplayString(), L"Ctrl+Alt+R");
    EXPECT_EQ(bindings[static_cast<int>(HotkeyAction::PauseResume)].toDisplayString(), L"Ctrl+Alt+P");
    EXPECT_EQ(bindings[static_cast<int>(HotkeyAction::ToggleAnnotation)].toDisplayString(), L"Ctrl+Alt+D");
    EXPECT_EQ(bindings[static_cast<int>(HotkeyAction::ShowHideMain)].toDisplayString(), L"Ctrl+Alt+H");
}

TEST(THk002HotkeyArbiter, RejectsIsolatedModifiersAndBareKeys) {
    std::wstring reason;
    HotkeyBinding modifierOnly;
    modifierOnly.ctrl = true;
    modifierOnly.virtualKey = VK_CONTROL;
    EXPECT_FALSE(HotkeyConflictArbiter::isLegalBinding(modifierOnly, &reason));
    EXPECT_FALSE(reason.empty());

    HotkeyBinding bareKey;
    bareKey.virtualKey = static_cast<unsigned int>('R');
    EXPECT_FALSE(HotkeyConflictArbiter::isLegalBinding(bareKey, &reason));

    HotkeyBinding functionKey;
    functionKey.virtualKey = VK_F5;
    EXPECT_TRUE(HotkeyConflictArbiter::isLegalBinding(functionKey, &reason));

    HotkeyBinding combo;
    combo.ctrl = true;
    combo.shift = true;
    combo.virtualKey = static_cast<unsigned int>('K');
    EXPECT_TRUE(HotkeyConflictArbiter::isLegalBinding(combo, &reason));
}

TEST(THk003HotkeyArbiter, InternalActionConflictIsBlocking) {
    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();
    HotkeyBinding candidate;
    candidate.ctrl = true;
    candidate.alt = true;
    candidate.virtualKey = static_cast<unsigned int>('R');
    const auto result = HotkeyConflictArbiter::validate(HotkeyAction::PauseResume, bindings, candidate);
    EXPECT_EQ(result.level, HotkeyConflictLevel::InternalActionConflict);
    EXPECT_EQ(result.conflictTargetName, L"开始/停止录制");
    EXPECT_FALSE(result.canForceApply);
    EXPECT_TRUE(result.isBlocking());
}

TEST(THk004HotkeyArbiter, SystemReservedBlacklistBlocks) {
    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();

    HotkeyBinding lockScreen;
    lockScreen.win = true;
    lockScreen.virtualKey = static_cast<unsigned int>('L');
    EXPECT_EQ(HotkeyConflictArbiter::validate(HotkeyAction::StartStop, bindings, lockScreen).level,
              HotkeyConflictLevel::SystemReservedBlocked);

    HotkeyBinding closeWindow;
    closeWindow.alt = true;
    closeWindow.virtualKey = VK_F4;
    EXPECT_EQ(HotkeyConflictArbiter::validate(HotkeyAction::StartStop, bindings, closeWindow).level,
              HotkeyConflictLevel::SystemReservedBlocked);

    HotkeyBinding taskManager;
    taskManager.ctrl = true;
    taskManager.shift = true;
    taskManager.virtualKey = VK_ESCAPE;
    EXPECT_EQ(HotkeyConflictArbiter::validate(HotkeyAction::StartStop, bindings, taskManager).level,
              HotkeyConflictLevel::SystemReservedBlocked);

    HotkeyBinding gameBar;
    gameBar.win = true;
    gameBar.virtualKey = static_cast<unsigned int>('G');
    EXPECT_EQ(HotkeyConflictArbiter::validate(HotkeyAction::StartStop, bindings, gameBar).level,
              HotkeyConflictLevel::SystemReservedBlocked);
}

TEST(THk005HotkeyArbiter, FreeCombinationPassesProbe) {
    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();
    HotkeyBinding candidate;
    candidate.ctrl = true;
    candidate.alt = true;
    candidate.virtualKey = static_cast<unsigned int>('K');
    const auto result = HotkeyConflictArbiter::validate(HotkeyAction::ShowHideMain, bindings, candidate);
    EXPECT_EQ(result.level, HotkeyConflictLevel::None);
    EXPECT_FALSE(result.canForceApply);
}

TEST(THk006HotkeyArbiter, RealRegisterHotKeyProbeDetectsExternalOccupancy) {
    // 先自行占坑 Ctrl+Alt+K（模拟微信截图/显卡控制面板等常驻软件）
    ScopedHotkeyRegistration occupant(0x7E01, MOD_CONTROL | MOD_ALT, static_cast<UINT>('K'));
    ASSERT_TRUE(occupant.isRegistered()) << "本机无法注册测试热键，GetLastError=" << GetLastError();

    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();
    HotkeyBinding candidate;
    candidate.ctrl = true;
    candidate.alt = true;
    candidate.virtualKey = static_cast<unsigned int>('K');
    const auto result = HotkeyConflictArbiter::validate(HotkeyAction::ShowHideMain, bindings, candidate);
    EXPECT_EQ(result.level, HotkeyConflictLevel::ExternalAppOccupied);
    EXPECT_EQ(result.conflictTargetName, L"其他后台程序");
    EXPECT_TRUE(result.canForceApply);
    EXPECT_FALSE(result.isBlocking());  // 三级冲突允许用户警告下强制保存
}

TEST(THk007HotkeyArbiter, UnchangedBindingSkipsSelfProbe) {
    // 本进程已把 Ctrl+Alt+R 注册为业务热键时，重新校验同一动作不能误报三级冲突
    ScopedHotkeyRegistration ownRegistration(0x7E02, MOD_CONTROL | MOD_ALT, static_cast<UINT>('R'));
    ASSERT_TRUE(ownRegistration.isRegistered());

    const HotkeyBindings bindings = HotkeyConflictArbiter::defaultBindings();
    const auto result = HotkeyConflictArbiter::validate(HotkeyAction::StartStop, bindings,
                                                        bindings[static_cast<int>(HotkeyAction::StartStop)]);
    EXPECT_EQ(result.level, HotkeyConflictLevel::None);
}

// -------------------- WindowInteractionPolicy：主控台显隐与悬浮球可用性 --------------------

TEST(TUx001WindowVisibility, AutoMinimizeFollowsSettingAndDefaultsOn) {
    using wpsrecorder::gui::shouldHideMainOnRecordStart;
    EXPECT_TRUE(shouldHideMainOnRecordStart(true));   // 默认勾选：开始录制即隐藏到托盘
    EXPECT_FALSE(shouldHideMainOnRecordStart(false));  // 关闭设置项：保持主控台可见
}

TEST(TUx002WindowVisibility, RestoreOnStopWhenAutoMinimizedOrHidden) {
    using wpsrecorder::gui::shouldRestoreMainOnRecordStop;
    EXPECT_TRUE(shouldRestoreMainOnRecordStop(true, true));   // 自动隐藏过必须呼出
    EXPECT_TRUE(shouldRestoreMainOnRecordStop(false, false)); // 非自动隐藏但当前不可见也要呼出
    EXPECT_FALSE(shouldRestoreMainOnRecordStop(false, true)); // 用户自己最小化且未自动隐藏则不打扰
}

TEST(TUx003FloatingBall, ClampKeepsWholeBallInsideAvailableArea) {
    using wpsrecorder::gui::clampFloatingBallToArea;
    const auto bottomRight = clampFloatingBallToArea(5000, 5000, 58, 58, 0, 0, 1920, 1040);
    EXPECT_EQ(bottomRight.x, 1920 - 58);
    EXPECT_EQ(bottomRight.y, 1040 - 58);

    const auto aboveTop = clampFloatingBallToArea(300, -40, 58, 58, 0, 0, 1920, 1040);
    EXPECT_EQ(aboveTop.x, 300);
    EXPECT_EQ(aboveTop.y, 0);

    // 多屏负坐标可用区（副屏在主屏左侧）
    const auto secondary = clampFloatingBallToArea(-2000, 300, 58, 58, -1920, 0, 1920, 1040);
    EXPECT_EQ(secondary.x, -1920);
    EXPECT_EQ(secondary.y, 300);

    // 可用区小于悬浮球时贴左上角，不产生反向越界
    const auto tiny = clampFloatingBallToArea(50, 50, 58, 58, 10, 10, 40, 30);
    EXPECT_EQ(tiny.x, 10);
    EXPECT_EQ(tiny.y, 10);
}

TEST(TUx004FloatingBall, DragGestureNeedsDistanceThreshold) {
    using wpsrecorder::gui::isDragGesture;
    EXPECT_FALSE(isDragGesture(3, 3, 5));   // 手抖 4px 内视为单击
    EXPECT_TRUE(isDragGesture(4, 3, 5));    // 5px 勾股达到阈值即视为拖拽
    EXPECT_TRUE(isDragGesture(-5, 0, 5));
    EXPECT_FALSE(isDragGesture(0, 0, 0));   // 阈值下限为 1，静止不算拖拽
}

TEST(TBall003CapsuleFlip, FlipsAtScreenEdgeWithoutMovingBallAnchor) {    using wpsrecorder::gui::computeExpandedLayout;
    constexpr int ballZone = 66;
    constexpr int expandedWidth = 186;
    constexpr int edgeMargin = 8;
    constexpr int extra = expandedWidth - ballZone;

    // 屏幕左侧空间充足：向右侧展开，球窗口原位不动
    const auto rightSide = computeExpandedLayout(100, 0, 1920, ballZone, expandedWidth, edgeMargin);
    EXPECT_FALSE(rightSide.expandLeft);
    EXPECT_EQ(rightSide.windowX, 100);
    EXPECT_EQ(rightSide.ballLeft, 0);
    EXPECT_EQ(rightSide.windowX + rightSide.ballLeft, 100);

    // 贴近屏幕右缘：自动向左展开，窗口左移但球屏幕坐标纹丝不动
    const int ballNearRight = 1920 - ballZone - 10;
    const auto leftSide = computeExpandedLayout(ballNearRight, 0, 1920, ballZone, expandedWidth, edgeMargin);
    EXPECT_TRUE(leftSide.expandLeft);
    EXPECT_EQ(leftSide.windowX, ballNearRight - extra);
    EXPECT_EQ(leftSide.ballLeft, extra);
    EXPECT_EQ(leftSide.windowX + leftSide.ballLeft, ballNearRight);

    // 左右空间都不足：仍保持右侧展开，绝不把球推出工作区造成展开瞬间跳位
    const auto tiny = computeExpandedLayout(20, 0, 100, ballZone, expandedWidth, edgeMargin);
    EXPECT_FALSE(tiny.expandLeft);
    EXPECT_EQ(tiny.windowX, 20);
    EXPECT_EQ(tiny.ballLeft, 0);
    EXPECT_EQ(tiny.windowX + tiny.ballLeft, 20);
}

// TWmEdit001：预览水印编辑坐标映射严格遵循 AspectFit 黑边矩形，且双向可逆/越界钳位
TEST(TWmEdit001WatermarkGeometry, MapsNormalizedToLetterboxedWidgetAndBack) {
    using wpsrecorder::gui::mapNormalizedToWidget;
    using wpsrecorder::gui::widgetPointToNormalized;

    // 16:9 源 → 1000×1000 画布：上下各 219px 黑边
    const auto fit = wpsrecorder::gui::computeAspectFitRect(1920, 1080, 1000, 1000);
    EXPECT_EQ(fit.width, 1000);
    EXPECT_EQ(fit.height, 562);
    EXPECT_EQ(fit.x, 0);
    EXPECT_EQ(fit.y, 219);

    const auto rect = mapNormalizedToWidget(0.25f, 0.25f, 0.5f, 0.5f, 1920, 1080, 1000, 1000);
    EXPECT_NEAR(rect.x, 250.0f, 0.6f);
    EXPECT_NEAR(rect.y, 359.5f, 0.6f);
    EXPECT_NEAR(rect.width, 500.0f, 0.6f);
    EXPECT_NEAR(rect.height, 281.0f, 0.6f);

    const auto center = widgetPointToNormalized(rect.x + rect.width * 0.5f, rect.y + rect.height * 0.5f,
                                                1920, 1080, 1000, 1000);
    EXPECT_NEAR(center.x, 0.5f, 0.002f);
    EXPECT_NEAR(center.y, 0.5f, 0.002f);

    // 黑边区域与画布外坐标一律钳位到 [0,1]
    const auto topLeft = widgetPointToNormalized(-40.0f, -40.0f, 1920, 1080, 1000, 1000);
    EXPECT_FLOAT_EQ(topLeft.x, 0.0f);
    EXPECT_FLOAT_EQ(topLeft.y, 0.0f);
    const auto bottomRight = widgetPointToNormalized(5000.0f, 5000.0f, 1920, 1080, 1000, 1000);
    EXPECT_FLOAT_EQ(bottomRight.x, 1.0f);
    EXPECT_FLOAT_EQ(bottomRight.y, 1.0f);
}

// TWmEdit002：8 向缩放手柄只移动命中的边/角，最小尺寸与 [0,1] 边界双重钳位
TEST(TWmEdit002EightWayResize, MovesOnlyHitEdgesAndClampsBounds) {
    using wpsrecorder::gui::applyEightWayResize;
    using wpsrecorder::gui::hitTestResizeHandle;
    using wpsrecorder::gui::PreviewRectF;
    using wpsrecorder::gui::ResizeHandle;

    // 右下角放大：left/top 不动，right/bottom 跟随增量
    {
        PreviewRectF rect{0.2f, 0.2f, 0.4f, 0.4f};
        applyEightWayResize(rect, ResizeHandle::BottomRight, 0.1f, 0.05f);
        EXPECT_NEAR(rect.x, 0.2f, 1e-5f);
        EXPECT_NEAR(rect.y, 0.2f, 1e-5f);
        EXPECT_NEAR(rect.width, 0.5f, 1e-5f);
        EXPECT_NEAR(rect.height, 0.45f, 1e-5f);
    }
    // 左上角外扩：right/bottom 不动，left/top 反向移动
    {
        PreviewRectF rect{0.3f, 0.3f, 0.4f, 0.4f};
        applyEightWayResize(rect, ResizeHandle::TopLeft, -0.1f, -0.1f);
        EXPECT_NEAR(rect.x, 0.2f, 1e-5f);
        EXPECT_NEAR(rect.y, 0.2f, 1e-5f);
        EXPECT_NEAR(rect.width, 0.5f, 1e-5f);
        EXPECT_NEAR(rect.height, 0.5f, 1e-5f);
    }
    // 上边中点：只改 top/height，左右完全不参与
    {
        PreviewRectF rect{0.25f, 0.25f, 0.5f, 0.5f};
        applyEightWayResize(rect, ResizeHandle::Top, 0.2f, -0.1f);
        EXPECT_NEAR(rect.x, 0.25f, 1e-5f);
        EXPECT_NEAR(rect.width, 0.5f, 1e-5f);
        EXPECT_NEAR(rect.y, 0.15f, 1e-5f);
        EXPECT_NEAR(rect.height, 0.6f, 1e-5f);
    }
    // 最小尺寸：向左猛拉也不能把宽度压到 0.04 以下
    {
        PreviewRectF rect{0.5f, 0.5f, 0.3f, 0.3f};
        applyEightWayResize(rect, ResizeHandle::Left, 5.0f, 0.0f);
        EXPECT_NEAR(rect.width, 0.04f, 1e-5f);
        EXPECT_NEAR(rect.x, 0.76f, 1e-5f);
    }
    // [0,1] 边界：向右拉出画面必须停在 1.0
    {
        PreviewRectF rect{0.6f, 0.6f, 0.3f, 0.3f};
        applyEightWayResize(rect, ResizeHandle::Right, 5.0f, 0.0f);
        EXPECT_NEAR(rect.x + rect.width, 1.0f, 1e-5f);
    }

    // 命中测试：8 个锚点各自命中唯一手柄，中心与远处一律 None
    {
        const PreviewRectF rect{100.0f, 100.0f, 200.0f, 100.0f};
        EXPECT_EQ(hitTestResizeHandle(rect, 100.0f, 100.0f, 8.0f), ResizeHandle::TopLeft);
        EXPECT_EQ(hitTestResizeHandle(rect, 200.0f, 100.0f, 8.0f), ResizeHandle::Top);
        EXPECT_EQ(hitTestResizeHandle(rect, 300.0f, 100.0f, 8.0f), ResizeHandle::TopRight);
        EXPECT_EQ(hitTestResizeHandle(rect, 300.0f, 150.0f, 8.0f), ResizeHandle::Right);
        EXPECT_EQ(hitTestResizeHandle(rect, 300.0f, 200.0f, 8.0f), ResizeHandle::BottomRight);
        EXPECT_EQ(hitTestResizeHandle(rect, 200.0f, 200.0f, 8.0f), ResizeHandle::Bottom);
        EXPECT_EQ(hitTestResizeHandle(rect, 100.0f, 200.0f, 8.0f), ResizeHandle::BottomLeft);
        EXPECT_EQ(hitTestResizeHandle(rect, 100.0f, 150.0f, 8.0f), ResizeHandle::Left);
        EXPECT_EQ(hitTestResizeHandle(rect, 200.0f, 150.0f, 8.0f), ResizeHandle::None);
        EXPECT_EQ(hitTestResizeHandle(rect, 520.0f, 520.0f, 8.0f), ResizeHandle::None);
    }
}

// TAnn001：画笔/矩形/箭头矢量、橡皮擦命中（折线/矩形边/箭头）、撤销/清屏快照与箭头双翼几何
TEST(TAnn001StrokeUndoClearAndArrow, EraserHitUndoAndArrowGeometry) {
    using wpsrecorder::gui::AnnotationArrowHead;
    using wpsrecorder::gui::AnnotationPointF;
    using wpsrecorder::gui::AnnotationStroke;
    using wpsrecorder::gui::AnnotationTool;

    // 点到线段距离
    EXPECT_NEAR(wpsrecorder::gui::annotationDistancePointToSegment({100.0, 110.0}, {0.0, 100.0}, {200.0, 100.0}),
                10.0, 1e-6);

    AnnotationStroke pen;
    pen.tool = AnnotationTool::Pen;
    pen.widthPx = 5;
    pen.points = {{10.0, 100.0}, {200.0, 100.0}};
    EXPECT_TRUE(wpsrecorder::gui::hitTestAnnotationStroke(pen, {100.0, 101.0}, 12.0));
    EXPECT_FALSE(wpsrecorder::gui::hitTestAnnotationStroke(pen, {100.0, 160.0}, 12.0));

    AnnotationStroke rectangle;
    rectangle.tool = AnnotationTool::Rectangle;
    rectangle.widthPx = 5;
    rectangle.points = {{50.0, 50.0}, {150.0, 120.0}};
    EXPECT_TRUE(wpsrecorder::gui::hitTestAnnotationStroke(rectangle, {50.0, 85.0}, 6.0)) << "左边命中";
    EXPECT_FALSE(wpsrecorder::gui::hitTestAnnotationStroke(rectangle, {100.0, 85.0}, 6.0)) << "仅描边，中心不命中";

    AnnotationStroke arrow;
    arrow.tool = AnnotationTool::Arrow;
    arrow.widthPx = 5;
    arrow.points = {{20.0, 20.0}, {220.0, 20.0}};
    EXPECT_TRUE(wpsrecorder::gui::hitTestAnnotationStroke(arrow, {120.0, 22.0}, 12.0));
    EXPECT_FALSE(wpsrecorder::gui::hitTestAnnotationStroke(arrow, {120.0, 80.0}, 12.0));

    // 橡皮擦：一次手势删两条，只压一次快照，Ctrl+Z 一次全部恢复
    std::vector<AnnotationStroke> strokes{pen, rectangle, arrow};
    std::vector<std::vector<AnnotationStroke>> undoStack;
    bool snapshotPushed = false;
    const int removed = wpsrecorder::gui::annotationEraseAt(strokes, undoStack, {100.0, 100.0}, 26.0,
                                                            snapshotPushed);
    EXPECT_EQ(removed, 2) << "应擦掉画笔折线与矩形下边";
    EXPECT_TRUE(snapshotPushed);
    EXPECT_EQ(undoStack.size(), 1U) << "单手势只压一次快照";
    EXPECT_EQ(strokes.size(), 1U);
    EXPECT_TRUE(wpsrecorder::gui::annotationUndo(undoStack, strokes));
    EXPECT_EQ(strokes.size(), 3U) << "Ctrl+Z 必须完整恢复本次擦除";

    // 清屏同样可撤销
    wpsrecorder::gui::annotationPushUndo(undoStack, strokes);
    strokes.clear();
    EXPECT_TRUE(strokes.empty());
    EXPECT_TRUE(wpsrecorder::gui::annotationUndo(undoStack, strokes));
    EXPECT_EQ(strokes.size(), 3U);

    // 撤销栈上限 30 步
    std::vector<std::vector<AnnotationStroke>> boundedStack;
    for (int index = 0; index < 35; ++index) {
        wpsrecorder::gui::annotationPushUndo(boundedStack, strokes);
    }
    EXPECT_EQ(boundedStack.size(), 30U);

    // 箭头双翼：方向 (1,0)、翼长 clamped(26)、各偏转 28°
    const AnnotationArrowHead head = wpsrecorder::gui::computeAnnotationArrowHead({0.0, 0.0}, {100.0, 0.0});
    ASSERT_TRUE(head.valid);
    EXPECT_NEAR(head.left.x, 100.0 - 26.0 * std::cos(28.0 * 3.14159265358979323846 / 180.0), 1e-6);
    EXPECT_NEAR(head.left.y, -26.0 * std::sin(28.0 * 3.14159265358979323846 / 180.0), 1e-6);
    EXPECT_NEAR(head.right.y, -head.left.y, 1e-6);
    EXPECT_NEAR(std::hypot(100.0 - head.left.x, head.left.y), 26.0, 1e-6);
    // 零长度退化：不产生除零/NaN
    EXPECT_FALSE(wpsrecorder::gui::computeAnnotationArrowHead({5.0, 5.0}, {5.0, 5.0}).valid);
    // 短箭头翼长下限 12px
    const AnnotationArrowHead shortHead = wpsrecorder::gui::computeAnnotationArrowHead({0.0, 0.0}, {20.0, 0.0});
    ASSERT_TRUE(shortHead.valid);
    EXPECT_NEAR(std::hypot(20.0 - shortHead.left.x, shortHead.left.y), 12.0, 1e-6);

    // 线宽与橡皮擦半径联动
    EXPECT_EQ(wpsrecorder::gui::annotationWidthForLevel(0), 3);
    EXPECT_EQ(wpsrecorder::gui::annotationWidthForLevel(1), 5);
    EXPECT_EQ(wpsrecorder::gui::annotationWidthForLevel(2), 8);
    EXPECT_EQ(wpsrecorder::gui::annotationEraserRadiusForLevel(0), 12);
    EXPECT_EQ(wpsrecorder::gui::annotationEraserRadiusForLevel(1), 18);
    EXPECT_EQ(wpsrecorder::gui::annotationEraserRadiusForLevel(2), 26);
}

// TAnn004：任意角度旋转箭头包围盒严格包含 from / to / head.left / head.right，彻底回归防蓝点残留
TEST(TAnn004ArrowBoundingRectCoversWings, CoversAllFourPointsAcrossAngles) {
    using wpsrecorder::gui::AnnotationArrowHead;
    using wpsrecorder::gui::AnnotationPointF;
    using wpsrecorder::gui::AnnotationRectF;
    using wpsrecorder::gui::AnnotationStroke;
    using wpsrecorder::gui::AnnotationTool;

    constexpr double kPi = 3.14159265358979323846;
    const double anglesDeg[] = {0.0, 45.0, 90.0, 135.0, 180.0, 225.0, 270.0, 315.0};
    for (double deg : anglesDeg) {
        const double rad = deg * kPi / 180.0;
        const AnnotationPointF from{500.0, 400.0};
        const AnnotationPointF to{from.x + 140.0 * std::cos(rad), from.y + 140.0 * std::sin(rad)};
        AnnotationStroke stroke;
        stroke.tool = AnnotationTool::Arrow;
        stroke.widthPx = 8;
        stroke.points = {from, to};

        const AnnotationArrowHead head = wpsrecorder::gui::computeAnnotationArrowHead(from, to);
        ASSERT_TRUE(head.valid);
        const AnnotationRectF bounds = wpsrecorder::gui::computeAnnotationStrokeBounds(stroke);
        ASSERT_TRUE(bounds.valid);

        const auto assertInside = [&](const AnnotationPointF& pt) {
            EXPECT_LE(bounds.left, pt.x) << "angle=" << deg;
            EXPECT_GE(bounds.right, pt.x) << "angle=" << deg;
            EXPECT_LE(bounds.top, pt.y) << "angle=" << deg;
            EXPECT_GE(bounds.bottom, pt.y) << "angle=" << deg;
        };
        assertInside(from);
        assertInside(to);
        assertInside(head.left);
        assertInside(head.right);
    }
}

// TPre005：摄像头等比缩放——4 角手柄任意拖动及碰边钳位保持纵横比误差 < 1e-3，非角手柄不生效
TEST(TPre005AspectLockedResize, PreservesRatioOnCornersAndIgnoresEdges) {
    using wpsrecorder::gui::PreviewRectF;
    using wpsrecorder::gui::ResizeHandle;

    const PreviewRectF initial{0.30f, 0.30f, 0.24f, 0.16f};  // normAspect = 1.5
    const float expectedRatio = initial.width / initial.height;

    // 4 个角手柄拖动 + 极端越界碰边钳位
    const struct Case {
        ResizeHandle handle;
        float dx;
        float dy;
    } cases[] = {
        {ResizeHandle::TopLeft, -0.10f, -0.05f},     {ResizeHandle::TopLeft, -0.90f, -0.90f},
        {ResizeHandle::TopRight, 0.12f, -0.04f},     {ResizeHandle::TopRight, 0.90f, -0.90f},
        {ResizeHandle::BottomRight, 0.15f, 0.08f},   {ResizeHandle::BottomRight, 0.90f, 0.90f},
        {ResizeHandle::BottomLeft, -0.08f, 0.12f},   {ResizeHandle::BottomLeft, -0.90f, 0.90f},
        {ResizeHandle::BottomRight, -0.22f, -0.22f},  // 缩到最小尺寸
    };
    for (const auto& tc : cases) {
        PreviewRectF rect = initial;
        wpsrecorder::gui::applyAspectLockedResize(rect, tc.handle, tc.dx, tc.dy, expectedRatio);
        EXPECT_GE(rect.x, -1e-5f);
        EXPECT_GE(rect.y, -1e-5f);
        EXPECT_LE(rect.x + rect.width, 1.0f + 1e-5f);
        EXPECT_LE(rect.y + rect.height, 1.0f + 1e-5f);
        EXPECT_GT(rect.width, 0.0f);
        EXPECT_GT(rect.height, 0.0f);
        EXPECT_NEAR(rect.width / rect.height, expectedRatio, 1e-3f);
    }

    // 4 个边中点手柄不生效，且 cornersOnly 命中测试绝不命中边手柄
    for (ResizeHandle edge :
         {ResizeHandle::Top, ResizeHandle::Right, ResizeHandle::Bottom, ResizeHandle::Left}) {
        PreviewRectF rect = initial;
        wpsrecorder::gui::applyAspectLockedResize(rect, edge, 0.1f, 0.1f, expectedRatio);
        EXPECT_FLOAT_EQ(rect.x, initial.x);
        EXPECT_FLOAT_EQ(rect.y, initial.y);
        EXPECT_FLOAT_EQ(rect.width, initial.width);
        EXPECT_FLOAT_EQ(rect.height, initial.height);
    }
    const PreviewRectF pxRect{100.0f, 100.0f, 200.0f, 100.0f};
    EXPECT_EQ(wpsrecorder::gui::hitTestResizeHandle(pxRect, 200.0f, 100.0f, 8.0f, true), ResizeHandle::None);
    EXPECT_EQ(wpsrecorder::gui::hitTestResizeHandle(pxRect, 300.0f, 150.0f, 8.0f, true), ResizeHandle::None);
    EXPECT_EQ(wpsrecorder::gui::hitTestResizeHandle(pxRect, 100.0f, 100.0f, 8.0f, true), ResizeHandle::TopLeft);
    EXPECT_EQ(wpsrecorder::gui::hitTestResizeHandle(pxRect, 300.0f, 200.0f, 8.0f, true), ResizeHandle::BottomRight);
}

// TFb004：4 枚按钮悬浮球展开几何（总宽 224px）与贴左/右缘翻转不越界且球锚点纹丝不动
TEST(TFb004FourButtonCapsuleLayout, ExpandsFourButtonsWithoutMovingBallAnchor) {
    using wpsrecorder::gui::computeExpandedLayout;
    using wpsrecorder::gui::kFloatingBallButtonCount;
    using wpsrecorder::gui::kFloatingBallExpandedWidth;
    using wpsrecorder::gui::kFloatingBallZone;

    EXPECT_EQ(kFloatingBallButtonCount, 4);
    EXPECT_EQ(kFloatingBallExpandedWidth, 224);

    // 贴右缘：向右空间不足 158+8，必须自动向左展开且球屏幕坐标 windowX + ballLeft == 原 ballScreenX
    const auto nearRight = computeExpandedLayout(1840, 0, 1920, kFloatingBallZone, kFloatingBallExpandedWidth, 8);
    EXPECT_TRUE(nearRight.expandLeft);
    EXPECT_EQ(nearRight.windowX + nearRight.ballLeft, 1840);
    EXPECT_GE(nearRight.windowX, 0);
    EXPECT_LE(nearRight.windowX + kFloatingBallExpandedWidth, 1920);

    // 贴左缘：向右空间充足，向右展开且球锚点不变
    const auto nearLeft = computeExpandedLayout(20, 0, 1920, kFloatingBallZone, kFloatingBallExpandedWidth, 8);
    EXPECT_FALSE(nearLeft.expandLeft);
    EXPECT_EQ(nearLeft.windowX, 20);
    EXPECT_EQ(nearLeft.ballLeft, 0);
    EXPECT_LE(nearLeft.windowX + kFloatingBallExpandedWidth, 1920);
}

// TTim001：时间轴纯逻辑（拆分、左右把手裁剪钳制、剔除/恢复与重排）
TEST(TTim001TimelineSplitTrimAndReorder, SplitsClampsExcludesAndReordersClips) {
    using wpsrecorder::gui::TimelineClip;
    using wpsrecorder::gui::collectKeptClips;
    using wpsrecorder::gui::findClipAtTimelineMs;
    using wpsrecorder::gui::moveClip;
    using wpsrecorder::gui::splitClipAtTimelineMs;
    using wpsrecorder::gui::timelineKeptDurationMs;
    using wpsrecorder::gui::timelineTotalDurationMs;
    using wpsrecorder::gui::toggleClipExcluded;
    using wpsrecorder::gui::trimClipHandle;

    std::vector<TimelineClip> clips;
    TimelineClip c1;
    c1.id = 1;
    c1.filePath = L"clip_a.mp4";
    c1.sourceDurationMs = 10000;
    c1.inMs = 0;
    c1.outMs = 10000;
    clips.push_back(c1);

    // 1. 拆分：在 3000ms 与 7000ms 拆成 3 段 [0..3000], [3000..7000], [7000..10000]
    EXPECT_EQ(splitClipAtTimelineMs(clips, 100, 2), -1);  // 距起点不足 200ms 拒绝拆分
    ASSERT_EQ(splitClipAtTimelineMs(clips, 3000, 2), 1);
    ASSERT_EQ(splitClipAtTimelineMs(clips, 7000, 3), 2);
    ASSERT_EQ(clips.size(), 3u);
    EXPECT_EQ(clips[0].inMs, 0);
    EXPECT_EQ(clips[0].outMs, 3000);
    EXPECT_EQ(clips[1].inMs, 3000);
    EXPECT_EQ(clips[1].outMs, 7000);
    EXPECT_EQ(clips[2].inMs, 7000);
    EXPECT_EQ(clips[2].outMs, 10000);
    EXPECT_EQ(timelineTotalDurationMs(clips), 10000);

    // 2. 剔除中段并验证保留列表与保留时长
    EXPECT_TRUE(toggleClipExcluded(clips, 1));
    EXPECT_EQ(timelineKeptDurationMs(clips), 6000);
    const auto kept = collectKeptClips(clips);
    ASSERT_EQ(kept.size(), 2u);
    EXPECT_EQ(kept[0].id, 1);
    EXPECT_EQ(kept[1].id, 3);

    // 3. 左右把手裁剪边界钳制（最短保留 200ms 且不越过 [0, sourceDurationMs]）
    EXPECT_TRUE(trimClipHandle(clips[0], true, 500));
    EXPECT_EQ(clips[0].inMs, 500);
    EXPECT_TRUE(trimClipHandle(clips[0], true, 2950));  // 超过 outMs - 200 -> 钳制到 2800
    EXPECT_EQ(clips[0].inMs, 2800);
    EXPECT_TRUE(trimClipHandle(clips[0], true, 0));     // 还原入点到 0
    EXPECT_FALSE(trimClipHandle(clips[2], false, 12000));  // 已经在 10000 上限

    // 4. 重排顺序（将第 3 段左移到下标 1，并验证游标映射）
    EXPECT_EQ(moveClip(clips, 2, -1), 1);
    EXPECT_EQ(clips[1].id, 3);
    EXPECT_EQ(clips[2].id, 2);
    const auto loc = findClipAtTimelineMs(clips, 3500);  // 落入新下标 1（[7000..10000]）偏移 500ms -> 7500ms
    EXPECT_EQ(loc.clipIndex, 1);
    EXPECT_EQ(loc.localSourceMs, 7500);
}

#if defined(__has_include)
#if __has_include(<QSettings>)
#define WPSRECORDER_TEST_HAS_QT_SETTINGS 1
#endif
#endif

#ifdef WPSRECORDER_TEST_HAS_QT_SETTINGS
#include <QSettings>
#include <QString>

// TCfg006：设置 INI 全字段往返（6 档 fps / 44100 / showFloatingBall=false / minimizeMainOnRecord）
TEST(TCfg006SettingsIniPersistence, FullSettingsRoundTripWithUtf8Codec) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_cfg006");
    ASSERT_FALSE(directory.empty());
    const QString path = QString::fromStdWString(directory + L"\\settings.ini");
    const QString chineseDir = QStringLiteral("D:/课程录制/输出");
    {
        QSettings settings(path, QSettings::IniFormat);
        settings.setIniCodec("UTF-8");
        settings.setValue(QStringLiteral("General/MinimizeMainOnRecord"), false);
        settings.setValue(QStringLiteral("ui/showFloatingBall"), false);
        settings.setValue(QStringLiteral("recording/fps"), 60);
        settings.setValue(QStringLiteral("recording/audioSampleRate"), 44100);
        settings.setValue(QStringLiteral("recording/encoder"), 4);
        settings.setValue(QStringLiteral("output/directory"), chineseDir);
        settings.sync();
        ASSERT_EQ(settings.status(), QSettings::NoError);
    }

    QSettings reloaded(path, QSettings::IniFormat);
    reloaded.setIniCodec("UTF-8");
    EXPECT_FALSE(reloaded.value(QStringLiteral("General/MinimizeMainOnRecord"), true).toBool());
    EXPECT_FALSE(reloaded.value(QStringLiteral("ui/showFloatingBall"), true).toBool());
    EXPECT_EQ(reloaded.value(QStringLiteral("recording/fps"), 30).toInt(), 60);
    EXPECT_EQ(reloaded.value(QStringLiteral("recording/audioSampleRate"), 48000).toInt(), 44100);
    EXPECT_EQ(reloaded.value(QStringLiteral("recording/encoder"), 0).toInt(), 4);
    EXPECT_EQ(reloaded.value(QStringLiteral("output/directory")).toString(), chineseDir);

    wpsrecorder::test::removeFlatDirectory(directory);
}
#endif
