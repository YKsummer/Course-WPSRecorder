#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/AudioMixer.h"
#include "audio/IAudioSource.h"
#include "codec/MediaEncoderMuxer.h"
#include "common/QpcClock.h"
#include "compositor/SceneCompositor.h"
#include "layers/ICompositorLayer.h"
#include "source/IVideoSource.h"
#include "source/VideoSourceFactory.h"

struct SwsContext;

namespace wpsrecorder::core {

class WasapiAudioSource;

// 音频采集模式（M2-S1）：真实 WASAPI 双模；None 表示沿用 M1 的静音占位源
enum class AudioCaptureMode {
    None = 0,
    SystemOnly = 1,
    MicrophoneOnly = 2,
    Mixed = 3,
};

struct RecordingConfig {
    ContainerFormat container = ContainerFormat::Mp4;
    std::wstring outputPath;
    int fps = 30;
    Size2i outputSize{0, 0};  // 0 表示使用视频源原生尺寸
    SourceConfig source;
    bool audioOnly = false;
    bool enableAudio = true;
    bool useTestToneAudio = false;  // 单测/无设备环境的 440 Hz 正弦波替代源
    AudioCaptureMode audioCaptureMode = AudioCaptureMode::None;
    // 「混合录制（双轨）」：true 时系统声/麦克风各写一条 AAC 轨（a:0 / a:1）
    bool separateAudioTracks = false;
    int audioSampleRate = 48000;
    int audioChannels = 2;
    int videoBitrate = 0;  // 0 = 自动档（libx264 走 CRF 23）；>0 显式指定目标码率（bps）
    VideoEncoderPreference encoderPreference = VideoEncoderPreference::Auto;
    // 默认录制真实鼠标指针（GUI/CLI 共用；若 layers 已挂载自定义 cursor_click 图层则不重复叠加）
    bool captureCursor = true;
    // 场景图层（文字/图片水印等）：start() 时固化到合成器快照；为空表示纯采集直通
    std::vector<std::shared_ptr<ICompositorLayer>> layers;
};

enum class RecorderState {
    Idle = 0,
    Recording = 1,
    Paused = 2,
    Stopped = 3,
    Failed = 4,
};

struct RecordingStats {
    RecorderState state = RecorderState::Idle;
    double durationSec = 0.0;
    std::int64_t framesWritten = 0;
    double avgFps = 0.0;
};

// 无头录制会话门面：视频源 + 音频源 + 通道 B 合成器 + 编码封装器 + QPC 时钟
class RecorderEngine {
public:
    RecorderEngine();
    ~RecorderEngine();

    RecorderEngine(const RecorderEngine&) = delete;
    RecorderEngine& operator=(const RecorderEngine&) = delete;

    bool start(const RecordingConfig& config);
    bool pause();
    bool resume();
    bool stop();

    RecordingStats stats() const;
    const std::string& lastError() const { return m_lastError; }
    bool isRunning() const { return m_running.load(std::memory_order_acquire); }
    // 本次会话实际落地的采集通道（WGC / GDI / DXGI / DXGI 窗口跟随），供 UI 与运维诊断识别
    VideoSourceKind videoSourceKind() const { return m_videoSourceKind; }
    // 本次会话实际生效的视频编码器（录制启动后有效）；用户偏好非软编却落地 libx264 时视为硬编回退
    std::string activeVideoEncoderName() const { return m_activeVideoEncoderName; }
    std::int64_t activeVideoBitrate() const { return m_activeVideoBitrate; }
    bool didFallbackToSoftwareEncoder() const { return m_encoderFallbackToSoftware; }

    // 录制中实时音量/静音热更新（原子写，采集与混音线程无锁读取）
    void setSystemGain(float linearGain) { m_audioMixer.setSystemGain(linearGain); }
    void setMicGain(float linearGain) { m_audioMixer.setMicGain(linearGain); }
    void setSystemMuted(bool muted) { m_audioMixer.setSystemMuted(muted); }
    void setMicMuted(bool muted) { m_audioMixer.setMicMuted(muted); }

    // 录制中水印图层热更新：短锁写入待替换快照，录制线程每帧合成前原子交换
    void updateLayers(std::vector<std::shared_ptr<ICompositorLayer>> layers);

    // 单测/无硬件环境专用：双轨分别注入指定频率的测试音源（生产路径从不调用，
    // 未调用时保持真实 WASAPI 采集；>0 才生效，且仅真正双轨会话使用）
    void setDualTrackTestTones(double systemHz, double micHz);

    // 实时预览：回调在录制线程按 33ms 节流递交 BGRA；关闭时零拷贝零锁跳过
    using PreviewFrameCallback = std::function<void(const std::uint8_t* bgra, int width, int height, int stride)>;
    void setPreviewCallback(PreviewFrameCallback callback) { m_previewCallback = std::move(callback); }
    void setPreviewEnabled(bool enabled) {
        m_previewEnabled.store(enabled, std::memory_order_relaxed);
        if (enabled) {
            m_previewForceNext.store(true, std::memory_order_release);
        }
    }
    bool isPreviewEnabled() const { return m_previewEnabled.load(std::memory_order_relaxed); }

private:
    void recordingLoop();
    bool encodeOneFrame(std::int64_t ptsMs);
    void cacheLastEncodedYuvFrame(const VideoFrame& yuvFrame);
    bool writeCachedLastYuvFrame(std::int64_t ptsMs);
    bool createAudioPipeline();
    bool hasAudioCapture() const;
    bool readAudioChunk(AudioChunk& outChunk);
    bool writeAudioFrames(std::int64_t maxFrames);
    void keepLatestAudio(std::size_t keepFloats);
    void clearAudioBuffers();
    void stopAudioCapture();
    void feedAudio();
    void feedAudioByClock(std::int64_t elapsedMs);
    void padAudioToVideoDuration();
    // 双轨独立推流：每轨独立计数/暂存，读数与视频 PTS 锁齐
    bool readDualTrackChunk(int track, AudioChunk& outChunk);
    bool writeDualAudioFrames(int track, std::int64_t maxFrames);
    void clearDualAudioBuffers();
    void releaseSession();
    void setError(const char* message);
    // 显卡 TDR / 采集源设备丢失：切出当前分段、重建采集源并续录下一分段
    bool rotateSegmentAfterSourceLoss();
    void resetSegmentState();

    RecordingConfig m_config;
    std::unique_ptr<IVideoSource> m_videoSource;
    VideoSourceKind m_videoSourceKind = VideoSourceKind::Null;
    std::string m_activeVideoEncoderName;
    std::int64_t m_activeVideoBitrate = 0;
    bool m_encoderFallbackToSoftware = false;
    // 实时预览：回调启动前一次性设置；启用开关为原子；缩放上下文懒创建、停止时释放
    PreviewFrameCallback m_previewCallback;
    std::atomic<bool> m_previewEnabled{false};
    // 预览刚开启时强制跳过 33ms 节流，下一帧立即上屏（重开预览不卡首帧）
    std::atomic<bool> m_previewForceNext{false};
    std::int64_t m_lastPreviewSubmitMs = -1000;
    SwsContext* m_previewScaler = nullptr;
    std::vector<std::uint8_t> m_previewBgra;
    int m_previewWidth = 0;
    int m_previewHeight = 0;
    bool submitPreviewFrame(const CpuSurface& composedBgra, std::int64_t ptsMs);
    // 静止桌面复用上一帧预览 BGRA（仅做节流后重发，不再跑 YUV→BGRA 转换）
    bool submitCachedPreview(std::int64_t ptsMs);
    bool m_hasPreviewFrame = false;
    std::unique_ptr<IAudioSource> m_audioSource;  // 测试音/静音占位源（M1 路径）
    std::unique_ptr<WasapiAudioSource> m_systemAudio;
    std::unique_ptr<WasapiAudioSource> m_micAudio;
    // 双轨测试音源注入（仅单测使用；为空时双轨走真实 WASAPI）
    std::unique_ptr<IAudioSource> m_testSystemAudio;
    std::unique_ptr<IAudioSource> m_testMicAudio;
    double m_testSystemHz = 0.0;
    double m_testMicHz = 0.0;
    AudioMixer m_audioMixer;
    SceneCompositor m_compositor;
    MediaEncoderMuxer m_muxer;
    common::QpcClock m_clock;

    std::thread m_worker;
    mutable std::mutex m_clockMutex;
    std::atomic<bool> m_running{false};
    std::atomic<RecorderState> m_state{RecorderState::Idle};
    std::atomic<std::int64_t> m_framesWritten{0};
    std::atomic<std::int64_t> m_durationMs{0};
    std::int64_t m_frameIndex = 0;
    // 录制中图层热更新：m_pendingLayers 由 UI 线程短锁写入，录制线程在合成前整体替换
    std::mutex m_layersMutex;
    std::vector<std::shared_ptr<ICompositorLayer>> m_pendingLayers;
    std::atomic<bool> m_layersDirty{false};
    // TDR 分段续录：m_encoderConfig 固化首段配置，_partNNN 分段先落盘、停录时无损拼接
    EncoderConfig m_encoderConfig;
    std::vector<std::wstring> m_segmentFiles;
    std::wstring m_currentSegmentPath;
    int m_segmentIndex = 0;
    int m_consecutiveAcquireFailures = 0;
    // 分段内音画 PTS 均从 0 起算（切段后首帧确立基准），拼接时再按段实际时长平移
    std::int64_t m_segmentPtsBaseMs = 0;
    bool m_segmentBasePending = false;
    std::int64_t m_lastVideoPtsMs = 0;
    std::int64_t m_audioSamplesWritten = 0;
    std::vector<float> m_silenceBuffer;
    std::vector<float> m_mixScratch;
    // 「混合录制（双轨）」：0=系统声、1=麦克风，各轨独立暂存/计数，互不混流
    bool m_dualAudio = false;
    struct DualTrackBuffers {
        std::vector<float> scratch;
        std::vector<float> pending;
        std::int64_t pendingFrames = 0;
        std::int64_t pendingOffset = 0;
        std::int64_t samplesWritten = 0;
    };
    std::array<DualTrackBuffers, 2> m_dualTracks;
    // 音频块裁剪后的余量：避免逐帧裁剪丢弃不足一个 10ms 块的尾部样本
    std::vector<float> m_pendingAudio;
    std::int64_t m_pendingAudioFrames = 0;
    std::int64_t m_pendingAudioOffset = 0;
    // 末帧有效 YUV 缓存：停止/补尾时定格最后一张真实画面，严禁写纯黑空帧
    std::vector<std::uint8_t> m_lastYuvBuffer;
    int m_lastYuvWidth = 0;
    int m_lastYuvHeight = 0;
    int m_lastYuvLinesize[3] = {0, 0, 0};
    bool m_hasValidVideoFrame = false;
    bool m_firstVideoFrameCaptured = false;  // 首帧落地前清空预积压音频
    std::string m_lastError;
    bool m_audioOnly = false;
};

}  // namespace wpsrecorder::core
