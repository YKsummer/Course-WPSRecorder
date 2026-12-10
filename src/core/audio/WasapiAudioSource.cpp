#include "audio/WasapiAudioSource.h"

#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <system_error>

#include "common/DiagnosticLogger.h"

namespace wpsrecorder::core {
namespace {

constexpr REFERENCE_TIME kRequestedBufferDuration = 1000000;  // 100ms（100ns 单位）
constexpr DWORD kCaptureWaitTimeoutMs = 5;                    // 单生产者事件超时驱动（5ms 降低唤醒抖动）
constexpr std::size_t kDefaultRingCapacityFloats = 262144;    // 约 2.7 秒 @48k 立体声
constexpr DWORD kReconnectBackoffMs[] = {50, 200, 500, 1000};
constexpr std::size_t kReconnectBackoffCount = sizeof(kReconnectBackoffMs) / sizeof(kReconnectBackoffMs[0]);
constexpr std::size_t kWakeFadeFrames = 240;  // 48kHz 下 5ms 淡入，消除静默唤醒/断续断崖

// 最小化端点通知监听：回调线程只做原子标记 + SetEvent，严禁加业务锁或操作 IAudioClient
class AudioEndpointNotificationClient final : public IMMNotificationClient {
public:
    AudioEndpointNotificationClient(std::atomic<bool>* requested, HANDLE reconnectEvent, EDataFlow flow)
        : m_requested(requested), m_reconnectEvent(reconnectEvent), m_flow(flow) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *object = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG ref = --m_ref;
        if (ref == 0) {
            delete this;
        }
        return ref;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR deviceId, DWORD newState) override {
        (void)deviceId;
        if (newState == DEVICE_STATE_ACTIVE || newState == DEVICE_STATE_UNPLUGGED ||
            newState == DEVICE_STATE_NOTPRESENT) {
            signalReconnect();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR deviceId) override {
        (void)deviceId;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR deviceId) override {
        (void)deviceId;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR deviceId) override {
        (void)deviceId;
        // 仅关注当前采集方向的控制台角色切换（耳机插入/蓝牙切换/默认设备变化）
        if (flow == m_flow && role == eConsole) {
            signalReconnect();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR deviceId, const PROPERTYKEY key) override {
        (void)deviceId;
        (void)key;
        return S_OK;
    }

private:
    void signalReconnect() {
        m_requested->store(true, std::memory_order_release);
        if (m_reconnectEvent != nullptr) {
            SetEvent(m_reconnectEvent);
        }
    }

    std::atomic<ULONG> m_ref{1};
    std::atomic<bool>* m_requested;
    HANDLE m_reconnectEvent;
    EDataFlow m_flow;
};

struct StreamSession {
    IMMDevice* device = nullptr;
    IAudioClient* audioClient = nullptr;
    IAudioCaptureClient* captureClient = nullptr;
    WAVEFORMATEX* mixFormat = nullptr;
    // Loopback 伴随静音渲染保活：让音频引擎全程热激活，避免系统静默/Seek 时停流
    IAudioClient* silentRenderClient = nullptr;
    IAudioRenderClient* silentRender = nullptr;
    UINT32 renderBufferFrames = 0;
    UINT32 mixRate = 48000;
    UINT16 mixChannels = 2;
    bool isDirectFloat48kStereo = false;
    bool started = false;
};

}  // namespace

WasapiAudioSource::WasapiAudioSource(Mode mode) : m_mode(mode), m_ring(kDefaultRingCapacityFloats) {}

WasapiAudioSource::~WasapiAudioSource() { stop(); }

bool WasapiAudioSource::initialize(int sampleRate, int channels) {
    if (sampleRate <= 0 || channels <= 0) {
        return false;
    }
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_chunkFrames = std::max(1, sampleRate / 100);  // 10ms 标准块
    m_chunkBuffer.assign(static_cast<std::size_t>(m_chunkFrames) * static_cast<std::size_t>(m_channels), 0.0f);
    m_jitter.reset(new JitterBufferReader(m_ring, sampleRate, channels));
    // 44.1kHz 等非 48k 目标必须走 SwrContext：抖动水位/淡变时长按真实采样率折算
    m_jitter->configure(sampleRate, channels);
    m_ptsMs = 0;
    m_degraded.store(false, std::memory_order_release);
    m_reconnectRequested.store(false, std::memory_order_release);
    m_sessionOpenCount.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_reasonMutex);
        m_degradedReason.clear();
    }
    return true;
}

bool WasapiAudioSource::start() {
    if (m_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (m_chunkBuffer.empty()) {
        return false;
    }
    m_stopEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_reconnectEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_stopEvent == nullptr || m_reconnectEvent == nullptr) {
        markDegraded("CreateEvent", static_cast<long>(GetLastError()));
        if (m_stopEvent != nullptr) {
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
        }
        if (m_reconnectEvent != nullptr) {
            CloseHandle(m_reconnectEvent);
            m_reconnectEvent = nullptr;
        }
        return false;
    }
    m_reconnectRequested.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);
    try {
        m_thread = std::thread(&WasapiAudioSource::captureThreadLoop, this);
    } catch (const std::system_error&) {
        m_running.store(false, std::memory_order_release);
        CloseHandle(m_stopEvent);
        CloseHandle(m_reconnectEvent);
        m_stopEvent = nullptr;
        m_reconnectEvent = nullptr;
        markDegraded("std::thread", static_cast<long>(E_FAIL));
        return false;
    }
    return true;
}

void WasapiAudioSource::stop() {
    const bool wasRunning = m_running.exchange(false, std::memory_order_acq_rel);
    if (m_stopEvent != nullptr) {
        SetEvent(m_stopEvent);
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    if (m_stopEvent != nullptr) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
    if (m_reconnectEvent != nullptr) {
        CloseHandle(m_reconnectEvent);
        m_reconnectEvent = nullptr;
    }
    if (wasRunning) {
        m_ring.discardPending();
    }
}

void WasapiAudioSource::requestReconnect() {
    m_reconnectRequested.store(true, std::memory_order_release);
    if (m_reconnectEvent != nullptr) {
        SetEvent(m_reconnectEvent);
    }
}

void WasapiAudioSource::trimJitterIfNeeded() {
    if (m_jitter) {
        m_jitter->trimExcessIfNeeded();
    }
}

bool WasapiAudioSource::readChunk(AudioChunk& outChunk, int timeoutMs) {
    (void)timeoutMs;
    if (!m_running.load(std::memory_order_acquire) || !m_jitter) {
        return false;
    }
    // 抖动缓冲策略：50ms 预缓冲、350ms 高水位裁剪、欠载 240 帧微淡出/淡入
    m_jitter->read(m_chunkBuffer.data(), m_chunkFrames);
    outChunk.interleavedPcm = m_chunkBuffer.data();
    outChunk.numFrames = m_chunkFrames;
    outChunk.sampleRate = m_sampleRate;
    outChunk.channels = m_channels;
    outChunk.ptsMs = m_ptsMs;
    m_ptsMs += static_cast<std::int64_t>(m_chunkFrames) * 1000 / m_sampleRate;
    return true;
}

void WasapiAudioSource::clearBuffer() {
    m_ring.discardPending();
    if (m_jitter) {
        m_jitter->markPriming();
    }
}

void WasapiAudioSource::keepLatest(std::size_t keepFloats) { m_ring.keepLatest(keepFloats); }

std::string WasapiAudioSource::degradedReason() const {
    std::lock_guard<std::mutex> lock(m_reasonMutex);
    return m_degradedReason;
}

void WasapiAudioSource::markDegraded(const char* stage, long hresult) {
    char message[200] = {};
    std::snprintf(message, sizeof(message), "WASAPI %s 失败 stage=%s hr=0x%08lX，等待设备恢复",
                  m_mode == Mode::Loopback ? "系统声" : "麦克风", stage, static_cast<unsigned long>(hresult));
    {
        std::lock_guard<std::mutex> lock(m_reasonMutex);
        m_degradedReason = message;
    }
    // 只在首次进入降级态时记一条日志，退避重试期间不刷屏
    if (!m_degraded.exchange(true, std::memory_order_acq_rel)) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, message);
    }
}

void WasapiAudioSource::captureThreadLoop() {
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInitialized = SUCCEEDED(comResult);
    if (!comInitialized) {
        markDegraded("CoInitializeEx", static_cast<long>(comResult));
        return;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || enumerator == nullptr) {
        markDegraded("CoCreateInstance(MMDeviceEnumerator)", static_cast<long>(hr));
        CoUninitialize();
        return;
    }

    const EDataFlow dataFlow = (m_mode == Mode::Loopback) ? eRender : eCapture;
    auto* notification = new AudioEndpointNotificationClient(&m_reconnectRequested, m_reconnectEvent, dataFlow);
    enumerator->RegisterEndpointNotificationCallback(notification);

    const HANDLE waitHandles[2] = {m_stopEvent, m_reconnectEvent};
    std::size_t backoffIndex = 0;

    const auto closeSession = [](StreamSession& session) {
        // 先停伴随静音渲染，再停采集，最后按获取逆序释放 COM 对象
        if (session.silentRenderClient != nullptr) {
            session.silentRenderClient->Stop();
        }
        if (session.silentRender != nullptr) {
            session.silentRender->Release();
            session.silentRender = nullptr;
        }
        if (session.silentRenderClient != nullptr) {
            session.silentRenderClient->Release();
            session.silentRenderClient = nullptr;
        }
        if (session.started && session.audioClient != nullptr) {
            session.audioClient->Stop();
        }
        if (session.mixFormat != nullptr) {
            CoTaskMemFree(session.mixFormat);
            session.mixFormat = nullptr;
        }
        if (session.captureClient != nullptr) {
            session.captureClient->Release();
            session.captureClient = nullptr;
        }
        if (session.audioClient != nullptr) {
            session.audioClient->Release();
            session.audioClient = nullptr;
        }
        if (session.device != nullptr) {
            session.device->Release();
            session.device = nullptr;
        }
        session.started = false;
    };

    // 打开一次端点流：成功返回 S_OK 且 session.captureClient/started 就绪
    const auto openSession = [&](StreamSession& session, const char*& failStage) -> HRESULT {
        failStage = "GetDefaultAudioEndpoint/GetDevice";
        HRESULT openResult = S_OK;
        if (m_deviceId.empty()) {
            openResult = enumerator->GetDefaultAudioEndpoint(dataFlow, eConsole, &session.device);
        } else {
            openResult = enumerator->GetDevice(m_deviceId.c_str(), &session.device);
        }
        if (FAILED(openResult) || session.device == nullptr) {
            return FAILED(openResult) ? openResult : E_NOTFOUND;
        }

        failStage = "Activate(IAudioClient)";
        openResult = session.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                              reinterpret_cast<void**>(&session.audioClient));
        if (FAILED(openResult) || session.audioClient == nullptr) {
            return FAILED(openResult) ? openResult : E_FAIL;
        }

        failStage = "GetMixFormat";
        openResult = session.audioClient->GetMixFormat(&session.mixFormat);
        if (FAILED(openResult) || session.mixFormat == nullptr) {
            return FAILED(openResult) ? openResult : E_FAIL;
        }

        bool isFloat = false;
        std::uint32_t channelMask = 0;
        if (session.mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            isFloat = true;
        } else if (session.mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const auto* extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(session.mixFormat);
            channelMask = extensible->dwChannelMask;
            if (IsEqualGUID(extensible->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                isFloat = true;
            } else if (IsEqualGUID(extensible->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
                isFloat = false;
            } else {
                failStage = "GetMixFormat(SubFormat)";
                return E_FAIL;
            }
        } else if (session.mixFormat->wFormatTag != WAVE_FORMAT_PCM) {
            failStage = "GetMixFormat(FormatTag)";
            return E_FAIL;
        }

        session.mixRate = session.mixFormat->nSamplesPerSec;
        session.mixChannels = session.mixFormat->nChannels;
        // 直通防呆：仅当目标输出也是 48kHz/2ch 时才允许绕过 SwrContext，杜绝 44.1kHz 误直通导致降调
        session.isDirectFloat48kStereo =
            m_sampleRate == 48000 && m_channels == 2 && session.mixRate == 48000 && session.mixChannels == 2 &&
            isFloat && session.mixFormat->wBitsPerSample == 32;
        failStage = "AudioResampler::init";
        if (session.isDirectFloat48kStereo) {
            m_resampler.release();
        } else if (!m_resampler.init(static_cast<int>(session.mixRate), session.mixChannels,
                                     session.mixFormat->wBitsPerSample, channelMask, isFloat, m_sampleRate,
                                     m_channels)) {
            return E_FAIL;
        }
        // 预分配 1 秒重采样/断续淡入输出，稳态采集循环内不再扩容
        m_resampleBuffer.assign(static_cast<std::size_t>(m_sampleRate) * static_cast<std::size_t>(m_channels),
                                0.0f);

        failStage = "IAudioClient::Initialize";
        const DWORD streamFlags = (m_mode == Mode::Loopback) ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        openResult = session.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags,
                                                     kRequestedBufferDuration, 0, session.mixFormat, nullptr);
        if (FAILED(openResult)) {
            return openResult;
        }

        failStage = "GetService(IAudioCaptureClient)";
        openResult = session.audioClient->GetService(__uuidof(IAudioCaptureClient),
                                                     reinterpret_cast<void**>(&session.captureClient));
        if (FAILED(openResult) || session.captureClient == nullptr) {
            return FAILED(openResult) ? openResult : E_FAIL;
        }

        // Loopback 伴随静音渲染：在采集启动前挂载，保证系统静默/Seek 时音频引擎仍按 10ms 准点吐包
        if (m_mode == Mode::Loopback) {
            IAudioClient* renderClient = nullptr;
            if (SUCCEEDED(session.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                   reinterpret_cast<void**>(&renderClient))) &&
                renderClient != nullptr) {
                WAVEFORMATEX* renderFormat = nullptr;
                IAudioRenderClient* render = nullptr;
                bool renderReady = false;
                if (SUCCEEDED(renderClient->GetMixFormat(&renderFormat)) && renderFormat != nullptr) {
                    if (SUCCEEDED(renderClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, kRequestedBufferDuration,
                                                           0, renderFormat, nullptr))) {
                        UINT32 bufferFrames = 0;
                        if (SUCCEEDED(renderClient->GetBufferSize(&bufferFrames)) &&
                            SUCCEEDED(renderClient->GetService(__uuidof(IAudioRenderClient),
                                                               reinterpret_cast<void**>(&render)))) {
                            BYTE* silence = nullptr;
                            if (SUCCEEDED(render->GetBuffer(bufferFrames, &silence))) {
                                // 写入静音标志：不产生任何真实声音，仅保持音频引擎热激活
                                render->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                                if (SUCCEEDED(renderClient->Start())) {
                                    session.silentRenderClient = renderClient;
                                    session.silentRender = render;
                                    session.renderBufferFrames = bufferFrames;
                                    renderClient = nullptr;
                                    render = nullptr;
                                    renderReady = true;
                                }
                            }
                        }
                    }
                    CoTaskMemFree(renderFormat);
                }
                if (render != nullptr) {
                    render->Release();
                }
                if (!renderReady && renderClient != nullptr) {
                    renderClient->Release();
                }
            }
        }

        failStage = "IAudioClient::Start";
        openResult = session.audioClient->Start();
        if (FAILED(openResult)) {
            return openResult;
        }
        session.started = true;
        return S_OK;
    };

    // 听说连续性：仅在 DATA_DISCONTINUITY 时对输出前 5ms 做线性淡入
    const std::size_t outputChannels = static_cast<std::size_t>(m_channels);
    const auto applyFade = [this, outputChannels](float* buffer, std::size_t frames) {
        if (m_wakeFadeRemainingFrames == 0 || buffer == nullptr) {
            return;
        }
        const std::size_t fadeFrames = std::min(frames, m_wakeFadeRemainingFrames);
        const std::size_t startFrame = kWakeFadeFrames - m_wakeFadeRemainingFrames;
        for (std::size_t frame = 0; frame < fadeFrames; ++frame) {
            const float gain =
                static_cast<float>(startFrame + frame + 1) / static_cast<float>(kWakeFadeFrames);
            for (std::size_t channel = 0; channel < outputChannels; ++channel) {
                buffer[frame * outputChannels + channel] *= gain;
            }
        }
        m_wakeFadeRemainingFrames -= fadeFrames;
    };

    while (m_running.load(std::memory_order_acquire)) {
        m_reconnectRequested.store(false, std::memory_order_release);
        ResetEvent(m_reconnectEvent);

        StreamSession session;
        const char* failStage = "OpenStream";
        const HRESULT openResult = openSession(session, failStage);
        if (FAILED(openResult)) {
            closeSession(session);
            markDegraded(failStage, static_cast<long>(openResult));
            const DWORD waitMs = kReconnectBackoffMs[backoffIndex];
            if (backoffIndex + 1 < kReconnectBackoffCount) {
                ++backoffIndex;
            }
            const DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, waitMs);
            if (waitResult == WAIT_OBJECT_0) {
                break;  // stopEvent：快速退出，不等待剩余退避
            }
            if (waitResult == WAIT_OBJECT_0 + 1) {
                backoffIndex = 0;  // 设备插回/默认端点切换：立即重置退避重试
            }
            continue;
        }

        backoffIndex = 0;
        m_sessionOpenCount.fetch_add(1, std::memory_order_acq_rel);
        if (m_jitter) {
            // 新建/重建流后重新攒 50ms 预缓冲，吸收首包前的水位抖动
            m_jitter->markPriming();
        }
        m_wakeFadeRemainingFrames = 0;
        if (m_degraded.exchange(false, std::memory_order_acq_rel)) {
            common::DiagnosticLogger::instance().logf(
                common::DiagnosticLogger::Level::Info, "WASAPI %s 已自动恢复采集",
                m_mode == Mode::Loopback ? "系统声" : "麦克风");
        }

        // 内层抓包：DEVICE_INVALIDATED、端点变化通知或主动重连请求都会跳出并安全重建
        bool needReconnect = false;
        while (m_running.load(std::memory_order_acquire)) {
            const DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, kCaptureWaitTimeoutMs);
            if (waitResult == WAIT_OBJECT_0) {
                break;
            }
            if (waitResult == WAIT_OBJECT_0 + 1 || m_reconnectRequested.load(std::memory_order_acquire)) {
                needReconnect = true;
                break;
            }

            // 保活流续写静音：有空位就补，确保伴随渲染永不欠载
            if (session.silentRender != nullptr && session.silentRenderClient != nullptr) {
                UINT32 padding = 0;
                if (SUCCEEDED(session.silentRenderClient->GetCurrentPadding(&padding))) {
                    const UINT32 freeFrames =
                        padding < session.renderBufferFrames ? session.renderBufferFrames - padding : 0;
                    if (freeFrames > 0) {
                        BYTE* silence = nullptr;
                        if (SUCCEEDED(session.silentRender->GetBuffer(freeFrames, &silence))) {
                            session.silentRender->ReleaseBuffer(freeFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                    }
                }
            }

            UINT32 packetFrames = 0;
            hr = session.captureClient->GetNextPacketSize(&packetFrames);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                markDegraded("GetNextPacketSize(DeviceInvalidated)", static_cast<long>(hr));
                needReconnect = true;
                break;
            }
            if (FAILED(hr)) {
                markDegraded("GetNextPacketSize", static_cast<long>(hr));
                needReconnect = true;
                break;
            }

            while (packetFrames > 0 && m_running.load(std::memory_order_acquire)) {
                BYTE* data = nullptr;
                UINT32 framesAvailable = 0;
                DWORD flags = 0;
                hr = session.captureClient->GetBuffer(&data, &framesAvailable, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    markDegraded(hr == AUDCLNT_E_DEVICE_INVALIDATED ? "GetBuffer(DeviceInvalidated)" : "GetBuffer",
                                 static_cast<long>(hr));
                    needReconnect = true;
                    break;
                }
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                const bool discontinuous = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
                if (framesAvailable > 0) {
                    if (silent) {
                        // SILENT 包避开脏 pData，按目标采样率写等长 0.0f，维持恒定输入速率、水位不跌零
                        std::size_t targetFrames = framesAvailable;
                        if (!session.isDirectFloat48kStereo && session.mixRate > 0) {
                            // 静音帧数按目标采样率四舍五入折算，保持恒定输入速率
                            targetFrames = (static_cast<std::size_t>(framesAvailable) *
                                                static_cast<std::size_t>(m_sampleRate) +
                                            static_cast<std::size_t>(session.mixRate) / 2) /
                                           session.mixRate;
                        }
                        m_ring.writeSilence(targetFrames * outputChannels);
                    } else if (session.isDirectFloat48kStereo) {
                        // 48kHz/2ch/Float32 直通：常规零拷贝写入；断续或上一包淡入未走完时经临时缓冲续做 5ms 淡入
                        const std::size_t floatCount = static_cast<std::size_t>(framesAvailable) * outputChannels;
                        if (discontinuous || m_wakeFadeRemainingFrames > 0) {
                            if (m_resampleBuffer.size() < floatCount) {
                                m_resampleBuffer.resize(floatCount);
                            }
                            std::memcpy(m_resampleBuffer.data(), data, floatCount * sizeof(float));
                            if (discontinuous) {
                                m_wakeFadeRemainingFrames = kWakeFadeFrames;
                            }
                            applyFade(m_resampleBuffer.data(), framesAvailable);
                            m_ring.write(m_resampleBuffer.data(), floatCount);
                        } else {
                            m_ring.write(reinterpret_cast<const float*>(data), floatCount);
                        }
                    } else {
                        if (discontinuous) {
                            // 非直通格式断续：清 SwrContext 滤波器尾音后做 5ms 淡入
                            m_resampler.reset();
                            m_wakeFadeRemainingFrames = kWakeFadeFrames;
                        }
                        const std::size_t converted =
                            m_resampler.convert(data, framesAvailable, m_resampleBuffer);
                        if (converted > 0) {
                            applyFade(m_resampleBuffer.data(), converted);
                            m_ring.write(m_resampleBuffer.data(), converted * outputChannels);
                        }
                    }
                }
                session.captureClient->ReleaseBuffer(framesAvailable);
                UINT32 nextFrames = 0;
                hr = session.captureClient->GetNextPacketSize(&nextFrames);
                if (FAILED(hr)) {
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                        markDegraded("GetNextPacketSize(DeviceInvalidated)", static_cast<long>(hr));
                    }
                    needReconnect = true;
                    break;
                }
                packetFrames = nextFrames;
            }
            if (needReconnect) {
                break;
            }
        }

        closeSession(session);
        if (!m_running.load(std::memory_order_acquire)) {
            break;
        }
        // 设备失效后短暂让出 50ms；若期间收到新设备事件则立即唤醒并重建
        WaitForMultipleObjects(2, waitHandles, FALSE, kReconnectBackoffMs[0]);
    }

    enumerator->UnregisterEndpointNotificationCallback(notification);
    notification->Release();
    enumerator->Release();
    CoUninitialize();
}

}  // namespace wpsrecorder::core
