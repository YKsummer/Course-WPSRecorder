#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio/AudioResampler.h"
#include "audio/IAudioSource.h"
#include "audio/JitterBufferReader.h"
#include "audio/PcmRingBuffer.h"

namespace wpsrecorder::core {

// WASAPI 双模采集器（M2-S1）：Loopback 采系统声、Microphone 采麦克风。
// 采集线程独立 CoInitializeEx(MTA)，设备原生格式经 AudioResampler 统一转换为
// 48kHz/Stereo/Float32 后写入 SPSC 环形缓冲；设备缺失或中途失效只置 degraded 并持续
// 输出静音，绝不阻塞或中断视频录制。停止时先置 running=false 再 join，最后释放 COM。
class WasapiAudioSource final : public IAudioSource {
public:
    enum class Mode {
        Loopback = 0,
        Microphone = 1,
    };

    explicit WasapiAudioSource(Mode mode);
    ~WasapiAudioSource() override;

    WasapiAudioSource(const WasapiAudioSource&) = delete;
    WasapiAudioSource& operator=(const WasapiAudioSource&) = delete;

    // 空字符串表示使用默认端点；仅在 start() 前设置有效
    void setDeviceId(std::wstring deviceId) { m_deviceId = std::move(deviceId); }

    bool initialize(int sampleRate, int channels) override;
    bool start() override;
    void stop() override;
    bool readChunk(AudioChunk& outChunk, int timeoutMs) override;
    void clearBuffer() override;
    void keepLatest(std::size_t keepFloats) override;

    int sampleRate() const override { return m_sampleRate; }
    int channels() const override { return m_channels; }

    // 主动请求重建当前端点（供设备热插拔/未来手动刷新入口复用）；
    // 仅原子标记并唤醒采集线程，实际 COM 重建由采集线程自身完成
    void requestReconnect();

    // 高水位裁剪：由引擎在单轮视频帧突发消费结束后调用，避免边拉边砍造成静音洞
    void trimJitterIfNeeded();

    bool degraded() const { return m_degraded.load(std::memory_order_acquire); }
    std::string degradedReason() const;
    // 成功建立采集流的累计次数（含首次与每次热插拔/重连重建），供诊断与单测确认自愈生效
    std::uint64_t sessionOpenCount() const { return m_sessionOpenCount.load(std::memory_order_acquire); }

private:
    void captureThreadLoop();
    void markDegraded(const char* stage, long hresult);

    Mode m_mode;
    std::wstring m_deviceId;
    int m_sampleRate = 48000;
    int m_channels = 2;
    int m_chunkFrames = 480;
    PcmRingBuffer m_ring;
    std::unique_ptr<JitterBufferReader> m_jitter;
    AudioResampler m_resampler;
    std::vector<float> m_chunkBuffer;
    std::vector<float> m_resampleBuffer;
    std::thread m_thread;
    HANDLE m_stopEvent = nullptr;
    HANDLE m_reconnectEvent = nullptr;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_degraded{false};
    std::atomic<bool> m_reconnectRequested{false};
    std::atomic<std::uint64_t> m_sessionOpenCount{0};
    mutable std::mutex m_reasonMutex;
    std::string m_degradedReason;
    std::int64_t m_ptsMs = 0;
    // 采集线程私有：数据断续后的 5ms 淡入剩余帧数
    std::size_t m_wakeFadeRemainingFrames = 0;
};

}  // namespace wpsrecorder::core
