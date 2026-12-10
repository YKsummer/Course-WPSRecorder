#include "RecorderEngine.h"

#include <windows.h>

#include <timeapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include "audio/TestAudioSources.h"
#include "audio/WasapiAudioSource.h"
#include "common/DiagnosticLogger.h"
#include "layers/CursorClickHighlightLayer.h"
#include "source/VideoSourceFactory.h"

namespace wpsrecorder::core {
namespace {

constexpr int kAudioChunkFrames = 480;      // 10 ms @ 48 kHz
constexpr int kMaxConsecutiveFailures = 30;  // 连续失败上限，避免死循环
constexpr std::int64_t kAacFrameSamples = 1024;  // AAC-LC 帧长：音频时长只能落在该栅格上
// 显卡 TDR / 采集源设备丢失判定：连续取帧失败超过该次数即切段续录
constexpr int kAcquireFailureLimit = 15;
constexpr int kSegmentRebuildAttempts = 3;    // 复位后重建采集源最多重试次数
constexpr int kSegmentRebuildIntervalMs = 300;  // 驱动复位窗口等待间隔

// 计算采集源对应的桌面物理矩形：窗口取实时窗口框，区域取 region，全屏严格取主显示器物理矩形（双屏不偏移）
RectI resolveSourceDesktopRect(const SourceConfig& source) {
    if (source.targetWindow != nullptr) {
        RECT wr{};
        if (::GetWindowRect(static_cast<HWND>(source.targetWindow), &wr) != FALSE && wr.right > wr.left &&
            wr.bottom > wr.top) {
            return RectI{wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top};
        }
    }
    if (source.region.width > 0 && source.region.height > 0) {
        return source.region;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const HMONITOR primary = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (primary != nullptr && ::GetMonitorInfoW(primary, &mi) != FALSE) {
        return RectI{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top};
    }
    return RectI{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
}

// <stem>_partNNN<ext>：与最终文件同目录，便于原子改名与停录无损拼接
std::wstring makeSegmentPath(const std::wstring& finalPath, int index) {
    const std::wstring::size_type slash = finalPath.find_last_of(L"\\/");
    const std::wstring::size_type dot = finalPath.find_last_of(L'.');
    std::wstring stem = finalPath;
    std::wstring extension;
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        stem = finalPath.substr(0, dot);
        extension = finalPath.substr(dot);
    }
    wchar_t suffix[32] = {};
    swprintf_s(suffix, L"_part%03d", index);
    return stem + suffix + extension;
}

// 录制期 1ms 定时器精度守卫：仅录制循环存活期间生效，退出立即还原，待机期零影响
struct ScopedTimerResolution {
    bool active = false;
    explicit ScopedTimerResolution(UINT periodMs = 1) {
        active = (::timeBeginPeriod(periodMs) == TIMERR_NOERROR);
    }
    ~ScopedTimerResolution() {
        if (active) {
            ::timeEndPeriod(1);
        }
    }
    ScopedTimerResolution(const ScopedTimerResolution&) = delete;
    ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;
};

}  // namespace

RecorderEngine::RecorderEngine() = default;

RecorderEngine::~RecorderEngine() {
    stop();
}

void RecorderEngine::setError(const char* message) {
    m_lastError = message != nullptr ? message : "录制引擎错误";
    common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Error, m_lastError.c_str());
}

bool RecorderEngine::start(const RecordingConfig& config) {
    if (m_worker.joinable()) {
        stop();
    }
    m_config = config;
    m_lastError.clear();
    m_frameIndex = 0;
    m_lastVideoPtsMs = 0;
    m_audioSamplesWritten = 0;
    m_pendingAudio.clear();
    m_pendingAudioFrames = 0;
    m_pendingAudioOffset = 0;
    m_lastYuvBuffer.clear();
    m_lastYuvWidth = 0;
    m_lastYuvHeight = 0;
    m_lastYuvLinesize[0] = m_lastYuvLinesize[1] = m_lastYuvLinesize[2] = 0;
    m_hasValidVideoFrame = false;
    m_firstVideoFrameCaptured = false;
    m_framesWritten.store(0);
    m_durationMs.store(0);
    resetSegmentState();
    m_currentSegmentPath = m_config.outputPath;
    m_consecutiveAcquireFailures = 0;

    const bool audioOnly = m_config.audioOnly || m_config.container == ContainerFormat::Wav;
    m_audioOnly = audioOnly;
    if (audioOnly && !m_config.enableAudio) {
        setError("纯音频模式必须启用音频源");
        m_state.store(RecorderState::Failed);
        return false;
    }
    if (m_config.outputPath.empty()) {
        setError("输出路径为空");
        m_state.store(RecorderState::Failed);
        return false;
    }
    if (m_config.fps <= 0 || m_config.fps > 240) {
        setError("录制帧率非法");
        m_state.store(RecorderState::Failed);
        return false;
    }

    m_videoSource = VideoSourceFactory::create(m_config.source, audioOnly);
    if (!m_videoSource) {
        setError("视频源创建失败（DXGI 与 GDI 降级通道均不可用）");
        m_state.store(RecorderState::Failed);
        return false;
    }
    m_videoSourceKind = VideoSourceFactory::kindOf(m_videoSource.get());
    if (!m_videoSource->start()) {
        setError("视频源启动失败");
        releaseSession();
        m_state.store(RecorderState::Failed);
        return false;
    }

    Size2i outputSize = m_config.outputSize;
    if (!audioOnly) {
        if (outputSize.width <= 0 || outputSize.height <= 0) {
            outputSize = m_videoSource->nativeSize();
        }
        if (!m_compositor.initialize(outputSize)) {
            setError("合成器初始化失败（输出尺寸非法或帧池分配失败）");
            releaseSession();
            m_state.store(RecorderState::Failed);
            return false;
        }
        std::vector<std::shared_ptr<ICompositorLayer>> effectiveLayers = m_config.layers;
        if (m_config.captureCursor) {
            bool hasCursorLayer = false;
            for (const auto& layer : effectiveLayers) {
                if (layer && layer->layerType() == "cursor_click") {
                    hasCursorLayer = true;
                    break;
                }
            }
            if (!hasCursorLayer) {
                auto cursorLayer = std::make_shared<CursorClickHighlightLayer>();
                cursorLayer->setDrawCursor(true);
                cursorLayer->setClickHighlightEnabled(false);
                const RectI srcRect = resolveSourceDesktopRect(m_config.source);
                cursorLayer->setSourceDesktopRect(srcRect.x, srcRect.y, srcRect.width, srcRect.height);
                cursorLayer->setZOrder(900);
                cursorLayer->setVisible(true);
                effectiveLayers.push_back(std::move(cursorLayer));
            }
        }
        if (!effectiveLayers.empty()) {
            m_compositor.setLayers(effectiveLayers);
        }
    }

    EncoderConfig encoderConfig;
    encoderConfig.container = m_config.container;
    encoderConfig.outputPath = m_config.outputPath;
    encoderConfig.width = audioOnly ? 0 : m_compositor.outputSize().width;
    encoderConfig.height = audioOnly ? 0 : m_compositor.outputSize().height;
    encoderConfig.fps = m_config.fps;
    encoderConfig.videoBitrate = m_config.videoBitrate;
    encoderConfig.hasVideo = !audioOnly;
    encoderConfig.hasAudio = m_config.enableAudio;
    encoderConfig.audioSampleRate = m_config.audioSampleRate;
    encoderConfig.audioChannels = m_config.audioChannels;
    encoderConfig.encoderPreference = m_config.encoderPreference;
    // 「混合录制（双轨）」仅 MP4/MOV 支持；FLV/WAV/AVI 由 muxer 回退单轨并记 WARN
    m_dualAudio = !audioOnly && m_config.enableAudio && m_config.separateAudioTracks &&
                  m_config.audioCaptureMode == AudioCaptureMode::Mixed &&
                  (m_config.container == ContainerFormat::Mp4 || m_config.container == ContainerFormat::Mov);
    encoderConfig.audioTrackCount = m_dualAudio ? 2 : 1;
    m_encoderConfig = encoderConfig;  // TDR 分段续录沿用首段编码配置
    if (!m_muxer.open(encoderConfig)) {
        setError(m_muxer.lastError().c_str());
        releaseSession();
        m_state.store(RecorderState::Failed);
        return false;
    }
    m_activeVideoEncoderName = m_muxer.activeVideoEncoderName();
    m_activeVideoBitrate = m_muxer.activeVideoBitrate();
    m_encoderFallbackToSoftware = m_config.encoderPreference != VideoEncoderPreference::SoftwareX264 &&
                                  m_activeVideoEncoderName == "libx264";
    m_lastPreviewSubmitMs = -1000;

    // 编码器就绪后再启动音频采集：避免 muxer.open() 初始化耗时期间音频已灌入缓冲造成首轮预积压
    if (m_config.enableAudio) {
        if (!createAudioPipeline()) {
            setError("音频源初始化失败");
            releaseSession();
            m_state.store(RecorderState::Failed);
            return false;
        }
        m_silenceBuffer.assign(static_cast<std::size_t>(kAudioChunkFrames) *
                                   static_cast<std::size_t>(m_config.audioChannels),
                               0.0f);
        // WASAPI 首包/首帧预热：给采集线程 80ms 填满 30ms 垫层，兼顾开录响应与静音洞
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }

    {
        std::lock_guard<std::mutex> lock(m_clockMutex);
        m_clock.start();
    }
    m_state.store(RecorderState::Recording);
    m_running.store(true, std::memory_order_release);
    m_worker = std::thread(&RecorderEngine::recordingLoop, this);
    return true;
}

bool RecorderEngine::pause() {
    if (!m_running.load(std::memory_order_acquire)) {
        return false;
    }
    RecorderState expected = RecorderState::Recording;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Paused)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_clockMutex);
    m_clock.pause();
    clearAudioBuffers();
    return true;
}

bool RecorderEngine::resume() {
    if (!m_running.load(std::memory_order_acquire)) {
        return false;
    }
    RecorderState expected = RecorderState::Paused;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Recording)) {
        return false;
    }
    // 暂停期间采集线程仍在跑：恢复前丢弃暂停期旧音，避免恢复后吐出过期声音
    clearAudioBuffers();
    std::lock_guard<std::mutex> lock(m_clockMutex);
    m_clock.resume();
    return true;
}

void RecorderEngine::updateLayers(std::vector<std::shared_ptr<ICompositorLayer>> layers) {
    {
        std::lock_guard<std::mutex> lock(m_layersMutex);
        m_pendingLayers = std::move(layers);
    }
    // 仅置原子脏标记：合成器图层替换统一在录制线程内完成，绝不跨线程触碰合成器状态
    m_layersDirty.store(true, std::memory_order_release);
}

bool RecorderEngine::stop() {
    if (!m_worker.joinable()) {
        return false;
    }
    m_running.store(false, std::memory_order_release);
    m_worker.join();

    {
        std::lock_guard<std::mutex> lock(m_clockMutex);
        m_clock.pause();
        m_durationMs.store(m_clock.elapsedMs());
    }

    // 先停音频采集线程再刷编码器尾帧：避免采集线程继续写环形缓冲与 SwrContext
    stopAudioCapture();

    const bool hasVideo = !(m_config.audioOnly || m_config.container == ContainerFormat::Wav);
    if (hasVideo && m_config.enableAudio) {
        padAudioToVideoDuration();
    }
    const bool finalized = m_muxer.finalize();
    if (!finalized && m_lastError.empty()) {
        setError(m_muxer.lastError().c_str());
    }
    // TDR 分段续录：最后一段关闭后并入分段列表，无损流拷贝拼接为最终单文件
    bool segmentsMerged = true;
    if (!m_segmentFiles.empty()) {
        if (finalized && !m_currentSegmentPath.empty() && m_currentSegmentPath != m_config.outputPath) {
            m_segmentFiles.push_back(m_currentSegmentPath);
        }
        if (finalized && m_segmentFiles.size() > 1) {
            std::string concatError;
            segmentsMerged =
                MediaEncoderMuxer::concatSegmentsLossless(m_segmentFiles, m_config.outputPath, &concatError);
            if (segmentsMerged) {
                for (const std::wstring& segment : m_segmentFiles) {
                    if (segment != m_config.outputPath) {
                        DeleteFileW(segment.c_str());
                    }
                }
            } else {
                m_lastError = concatError.empty() ? "分段无损拼接失败" : concatError;
                common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Error,
                                                         m_lastError.c_str());
            }
        }
    }
    resetSegmentState();
    releaseSession();
    const bool success = finalized && segmentsMerged;
    m_state.store(success ? RecorderState::Stopped : RecorderState::Failed);
    return success;
}

RecordingStats RecorderEngine::stats() const {
    RecordingStats summary;
    const RecorderState state = m_state.load(std::memory_order_acquire);
    summary.state = state;
    summary.framesWritten = m_framesWritten.load(std::memory_order_acquire);
    summary.durationSec = static_cast<double>(m_durationMs.load(std::memory_order_acquire)) / 1000.0;
    if (state == RecorderState::Recording) {
        // 录制中直接读 QPC 时钟，秒表连续递增不顿挫
        std::lock_guard<std::mutex> lock(m_clockMutex);
        summary.durationSec = static_cast<double>(m_clock.elapsedMs()) / 1000.0;
    }
    if (summary.durationSec > 0.0) {
        summary.avgFps = static_cast<double>(summary.framesWritten) / summary.durationSec;
    }
    return summary;
}

void RecorderEngine::recordingLoop() {
    ScopedTimerResolution timerResolution;
    int consecutiveFailures = 0;
    while (m_running.load(std::memory_order_acquire)) {
        if (m_state.load(std::memory_order_acquire) == RecorderState::Paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        std::int64_t nowMs = 0;
        {
            std::lock_guard<std::mutex> lock(m_clockMutex);
            nowMs = m_clock.elapsedMs();
        }
        m_durationMs.store(nowMs);

        if (m_audioOnly) {
            feedAudioByClock(nowMs);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        // 目标帧时刻按帧序号推算，避免累计漂移
        const auto targetMs =
            static_cast<std::int64_t>(std::llround(static_cast<double>(m_frameIndex) * 1000.0 / m_config.fps));
        if (nowMs < targetMs) {
            const std::int64_t waitMs = std::min<std::int64_t>(targetMs - nowMs, 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
            continue;
        }

        // 录制中水印热更新：UI 线程置脏后，本帧合成前整体替换合成器图层快照
        if (m_layersDirty.exchange(false, std::memory_order_acq_rel)) {
            std::vector<std::shared_ptr<ICompositorLayer>> layers;
            {
                std::lock_guard<std::mutex> lock(m_layersMutex);
                layers.swap(m_pendingLayers);
            }
            m_compositor.setLayers(std::move(layers));
        }

        // PTS 使用真实墙钟毫秒：采集/编码慢于目标帧率时丢帧，但时间轴与真实时长一致
        if (encodeOneFrame(nowMs)) {
            consecutiveFailures = 0;
        } else {
            ++consecutiveFailures;
            if (consecutiveFailures >= kMaxConsecutiveFailures) {
                setError("连续编码失败达到上限，录制会话中止");
                m_state.store(RecorderState::Failed);
                break;
            }
        }

        // 连续取帧失败达到上限：视为显卡 TDR / 采集源设备丢失，切段续录而不中断会话
        if (m_consecutiveAcquireFailures >= kAcquireFailureLimit &&
            m_running.load(std::memory_order_acquire)) {
            if (!rotateSegmentAfterSourceLoss()) {
                setError("显卡/采集源复位后分段续录失败，录制会话中止");
                m_state.store(RecorderState::Failed);
                break;
            }
        }
    }
    // GDI 的 DC/DIB 具有线程归属：必须在采集线程内释放，避免跨线程 ReleaseDC 失败与黑帧
    if (m_videoSource) {
        m_videoSource->stop();
    }
}

void RecorderEngine::cacheLastEncodedYuvFrame(const VideoFrame& yuvFrame) {
    if (yuvFrame.format != PixelFormat::Yuv420p || yuvFrame.width <= 0 || yuvFrame.height <= 0 ||
        yuvFrame.data[0] == nullptr || yuvFrame.data[1] == nullptr || yuvFrame.data[2] == nullptr) {
        return;
    }
    const int w = yuvFrame.width;
    const int h = yuvFrame.height;
    const int chromaW = (w + 1) / 2;
    const int chromaH = (h + 1) / 2;
    const std::size_t yBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t uvBytes = static_cast<std::size_t>(chromaW) * static_cast<std::size_t>(chromaH);
    const std::size_t totalBytes = yBytes + uvBytes * 2u;
    if (m_lastYuvBuffer.size() != totalBytes) {
        m_lastYuvBuffer.resize(totalBytes);
    }
    std::uint8_t* dstY = m_lastYuvBuffer.data();
    std::uint8_t* dstU = dstY + yBytes;
    std::uint8_t* dstV = dstU + uvBytes;
    for (int row = 0; row < h; ++row) {
        std::memcpy(dstY + static_cast<std::size_t>(row) * static_cast<std::size_t>(w),
                    yuvFrame.data[0] + static_cast<std::size_t>(row) * static_cast<std::size_t>(yuvFrame.linesize[0]),
                    static_cast<std::size_t>(w));
    }
    for (int row = 0; row < chromaH; ++row) {
        std::memcpy(dstU + static_cast<std::size_t>(row) * static_cast<std::size_t>(chromaW),
                    yuvFrame.data[1] + static_cast<std::size_t>(row) * static_cast<std::size_t>(yuvFrame.linesize[1]),
                    static_cast<std::size_t>(chromaW));
        std::memcpy(dstV + static_cast<std::size_t>(row) * static_cast<std::size_t>(chromaW),
                    yuvFrame.data[2] + static_cast<std::size_t>(row) * static_cast<std::size_t>(yuvFrame.linesize[2]),
                    static_cast<std::size_t>(chromaW));
    }
    m_lastYuvWidth = w;
    m_lastYuvHeight = h;
    m_lastYuvLinesize[0] = w;
    m_lastYuvLinesize[1] = chromaW;
    m_lastYuvLinesize[2] = chromaW;
    m_hasValidVideoFrame = true;
}

bool RecorderEngine::writeCachedLastYuvFrame(std::int64_t ptsMs) {
    if (!m_hasValidVideoFrame || m_lastYuvBuffer.empty() || m_lastYuvWidth <= 0 || m_lastYuvHeight <= 0) {
        return false;
    }
    const std::size_t yBytes =
        static_cast<std::size_t>(m_lastYuvWidth) * static_cast<std::size_t>(m_lastYuvHeight);
    const std::size_t uvBytes =
        static_cast<std::size_t>(m_lastYuvLinesize[1]) * static_cast<std::size_t>((m_lastYuvHeight + 1) / 2);
    VideoFrame frame;
    frame.width = m_lastYuvWidth;
    frame.height = m_lastYuvHeight;
    frame.format = PixelFormat::Yuv420p;
    frame.ptsMs = ptsMs;
    frame.data[0] = m_lastYuvBuffer.data();
    frame.data[1] = m_lastYuvBuffer.data() + yBytes;
    frame.data[2] = m_lastYuvBuffer.data() + yBytes + uvBytes;
    frame.linesize[0] = m_lastYuvLinesize[0];
    frame.linesize[1] = m_lastYuvLinesize[1];
    frame.linesize[2] = m_lastYuvLinesize[2];

    if (!m_muxer.writeVideoFrame(frame)) {
        return false;
    }
    m_lastVideoPtsMs = ptsMs;
    ++m_frameIndex;
    m_framesWritten.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool RecorderEngine::encodeOneFrame(std::int64_t ptsMs) {
    VideoFrame sourceFrame;
    // 首帧尚无缓存画面时适当延长等待，避免静止桌面第 0 帧写出纯黑画面
    const int acquireTimeoutMs = m_hasValidVideoFrame ? 5 : 60;
    const bool haveFrame = m_videoSource->acquireFrame(sourceFrame, acquireTimeoutMs);
    if (haveFrame) {
        m_consecutiveAcquireFailures = 0;
    } else {
        ++m_consecutiveAcquireFailures;
    }

    if (haveFrame && !m_firstVideoFrameCaptured) {
        // 首帧对齐时间轴 0ms：重置 QPC 时钟并把本帧 PTS 归零，消除开录前等待造成的首段顿挫
        {
            std::lock_guard<std::mutex> lock(m_clockMutex);
            m_clock.start();
        }
        ptsMs = 0;
        // 首帧落地前仅截留最新 25ms 音频作为防抖垫层
        keepLatestAudio(static_cast<std::size_t>(m_config.audioSampleRate) *
                        static_cast<std::size_t>(m_config.audioChannels) * 25 / 1000);
        m_firstVideoFrameCaptured = true;
    }

    // 切段后首帧确立本段 PTS 基准：必须真正采集到有效帧才锁定零点，
    // 避免复位后仅复用旧缓存帧时把基准钉在错误时刻
    if (m_segmentBasePending && haveFrame) {
        m_segmentPtsBaseMs = ptsMs;
        m_segmentBasePending = false;
    }
    const std::int64_t segmentPtsMs = std::max<std::int64_t>(0, ptsMs - m_segmentPtsBaseMs);

    if (!haveFrame) {
        // 已有上一帧真实画面：直接复用上一帧定格画面，严禁传入 nullptr 合成黑帧（消除瞬时闪黑）
        if (m_hasValidVideoFrame) {
            if (!writeCachedLastYuvFrame(segmentPtsMs)) {
                return false;
            }
            // 静止桌面：复用上一帧 640 宽 BGRA 预览，重开预览不再卡“正在等待首帧画面…”
            submitCachedPreview(ptsMs);
            feedAudio();
            return true;
        }
        // 尚未获得首帧真实画面且仍在首 500ms 预热期：等待下一轮，不写黑帧
        if (ptsMs < 500 && m_frameIndex == 0) {
            return true;
        }
    }

    VideoFrame yuvFrame;
    CpuSurface composedBgra;
    const bool wantPreview = m_previewEnabled.load(std::memory_order_relaxed) &&
                             static_cast<bool>(m_previewCallback);
    if (!m_compositor.composeFrame(haveFrame ? &sourceFrame : nullptr, ptsMs, yuvFrame,
                                   wantPreview ? &composedBgra : nullptr)) {
        return false;
    }
    // 以真实墙钟毫秒作为视频 PTS：采集/编码慢于目标帧率时丢帧而不缩短时间轴
    yuvFrame.ptsMs = segmentPtsMs;
    if (haveFrame) {
        cacheLastEncodedYuvFrame(yuvFrame);
    }
    const bool written = m_muxer.writeVideoFrame(yuvFrame);
    if (written && wantPreview) {
        // 预览在编码之后递交：直接消费已烘焙水印的 BGRA 画布，不做 YUV→BGRA 逆转换
        submitPreviewFrame(composedBgra, ptsMs);
    }
    m_compositor.releaseOutputFrame(yuvFrame);
    if (!written) {
        return false;
    }
    m_lastVideoPtsMs = segmentPtsMs;
    ++m_frameIndex;
    m_framesWritten.fetch_add(1, std::memory_order_acq_rel);
    feedAudio();
    return true;
}

bool RecorderEngine::submitPreviewFrame(const CpuSurface& composedBgra, std::int64_t ptsMs) {
    if (!m_previewEnabled.load(std::memory_order_relaxed) || !m_previewCallback) {
        return false;
    }
    // 33ms 节流：预览最多 ~30fps，剩余算力全部留给编码；刚开启预览时强制推送首帧
    const bool forceNow = m_previewForceNext.exchange(false, std::memory_order_acq_rel);
    if (!forceNow && ptsMs - m_lastPreviewSubmitMs < 33) {
        return false;
    }
    const int srcWidth = composedBgra.width;
    const int srcHeight = composedBgra.height;
    if (srcWidth <= 0 || srcHeight <= 0 || composedBgra.bgraData == nullptr || composedBgra.stride <= 0) {
        return false;
    }
    int dstWidth = std::min(srcWidth, 640) & ~1;
    int dstHeight = static_cast<int>(static_cast<std::int64_t>(dstWidth) * srcHeight / srcWidth) & ~1;
    if (dstWidth <= 0 || dstHeight <= 0) {
        return false;
    }
    if (m_previewScaler == nullptr || m_previewWidth != dstWidth || m_previewHeight != dstHeight) {
        if (m_previewScaler != nullptr) {
            sws_freeContext(m_previewScaler);
            m_previewScaler = nullptr;
        }
        // BGRA→BGRA 同格式缩放：颜色矩阵不参与，杜绝 YUV 往返造成的洋红/泛白漂移
        m_previewScaler = sws_getContext(srcWidth, srcHeight, AV_PIX_FMT_BGRA, dstWidth, dstHeight,
                                         AV_PIX_FMT_BGRA, SWS_POINT, nullptr, nullptr, nullptr);
        if (m_previewScaler == nullptr) {
            return false;
        }
        m_previewWidth = dstWidth;
        m_previewHeight = dstHeight;
        m_previewBgra.resize(static_cast<std::size_t>(dstWidth) * static_cast<std::size_t>(dstHeight) * 4u);
    }
    const std::uint8_t* sourceSlice[4] = {composedBgra.bgraData, nullptr, nullptr, nullptr};
    int sourceStride[4] = {composedBgra.stride, 0, 0, 0};
    std::uint8_t* destinationSlice[4] = {m_previewBgra.data(), nullptr, nullptr, nullptr};
    int destinationStride[4] = {dstWidth * 4, 0, 0, 0};
    if (sws_scale(m_previewScaler, sourceSlice, sourceStride, 0, srcHeight, destinationSlice, destinationStride) <= 0) {
        return false;
    }
    m_lastPreviewSubmitMs = ptsMs;
    m_hasPreviewFrame = true;
    m_previewCallback(m_previewBgra.data(), dstWidth, dstHeight, dstWidth * 4);
    return true;
}

bool RecorderEngine::submitCachedPreview(std::int64_t ptsMs) {
    if (!m_previewEnabled.load(std::memory_order_relaxed) || !m_previewCallback || !m_hasPreviewFrame ||
        m_previewWidth <= 0 || m_previewHeight <= 0) {
        return false;
    }
    const bool forceNow = m_previewForceNext.exchange(false, std::memory_order_acq_rel);
    if (!forceNow && ptsMs - m_lastPreviewSubmitMs < 33) {
        return false;
    }
    m_lastPreviewSubmitMs = ptsMs;
    m_previewCallback(m_previewBgra.data(), m_previewWidth, m_previewHeight, m_previewWidth * 4);
    return true;
}

void RecorderEngine::feedAudio() {
    if (!hasAudioCapture() || !m_muxer.isOpen()) {
        return;
    }
    // 音画锁定：音频样本数严格跟随最近一帧视频的真实 PTS（与视频共用 QpcClock 时间轴）
    const std::int64_t dueSamples = m_lastVideoPtsMs * m_config.audioSampleRate / 1000;
    if (m_dualAudio) {
        // 双轨模式：系统声/麦克风各自独立计数，互不混流
        for (int track = 0; track < 2; ++track) {
            const std::int64_t written = m_dualTracks[static_cast<std::size_t>(track)].samplesWritten;
            if (dueSamples > written) {
                writeDualAudioFrames(track, dueSamples - written);
            }
        }
    } else if (dueSamples > m_audioSamplesWritten) {
        writeAudioFrames(dueSamples - m_audioSamplesWritten);
    }
    // 单轮突发消费结束后再统一裁剪高水位，避免“边拉边砍”把后半段抽干形成静音洞
    if (m_systemAudio != nullptr) {
        m_systemAudio->trimJitterIfNeeded();
    }
    if (m_micAudio != nullptr) {
        m_micAudio->trimJitterIfNeeded();
    }
}

void RecorderEngine::feedAudioByClock(std::int64_t elapsedMs) {
    if (!hasAudioCapture() || !m_muxer.isOpen()) {
        return;
    }
    const std::int64_t dueSamples = elapsedMs * m_config.audioSampleRate / 1000;
    if (dueSamples > m_audioSamplesWritten) {
        writeAudioFrames(dueSamples - m_audioSamplesWritten);
    }
    if (m_systemAudio != nullptr) {
        m_systemAudio->trimJitterIfNeeded();
    }
    if (m_micAudio != nullptr) {
        m_micAudio->trimJitterIfNeeded();
    }
}

bool RecorderEngine::hasAudioCapture() const {
    return m_audioSource != nullptr || m_systemAudio != nullptr || m_micAudio != nullptr ||
           m_testSystemAudio != nullptr || m_testMicAudio != nullptr;
}

void RecorderEngine::setDualTrackTestTones(double systemHz, double micHz) {
    m_testSystemHz = systemHz;
    m_testMicHz = micHz;
}

// 拉取一个 10ms 音频块：单源直通；双路真实采集在混音器内按原子增益/静音合成并软限幅
bool RecorderEngine::readAudioChunk(AudioChunk& outChunk) {
    if (m_audioSource != nullptr) {
        return m_audioSource->readChunk(outChunk, 0);
    }
    AudioChunk systemChunk;
    AudioChunk micChunk;
    const bool hasSystem = m_systemAudio != nullptr && m_systemAudio->readChunk(systemChunk, 0);
    const bool hasMic = m_micAudio != nullptr && m_micAudio->readChunk(micChunk, 0);
    if (!hasSystem && !hasMic) {
        return false;
    }
    int frames = hasSystem ? systemChunk.numFrames : micChunk.numFrames;
    if (hasSystem && hasMic) {
        frames = std::min(systemChunk.numFrames, micChunk.numFrames);
    }
    if (frames <= 0) {
        return false;
    }
    const int channels = m_config.audioChannels;
    const std::size_t floatCount = static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels);
    if (m_mixScratch.size() < floatCount) {
        m_mixScratch.resize(floatCount);
    }
    m_audioMixer.mix(hasSystem ? systemChunk.interleavedPcm : nullptr,
                     hasMic ? micChunk.interleavedPcm : nullptr, m_mixScratch.data(), floatCount);
    outChunk.interleavedPcm = m_mixScratch.data();
    outChunk.numFrames = frames;
    outChunk.sampleRate = m_config.audioSampleRate;
    outChunk.channels = channels;
    outChunk.ptsMs = 0;
    return true;
}

// 按“应输出样本数”写入音频；单块被裁剪的尾部样本暂存到 m_pendingAudio，下一轮续写，
// 避免逐帧裁剪导致每秒约 5~10ms 的音频内容丢失（表现为细碎跳音）
bool RecorderEngine::writeAudioFrames(std::int64_t maxFrames) {
    const int channels = m_config.audioChannels;
    std::int64_t remaining = maxFrames;
    while (remaining > 0) {
        if (m_pendingAudioOffset >= m_pendingAudioFrames) {
            AudioChunk fresh;
            if (!readAudioChunk(fresh)) {
                return false;
            }
            const std::int64_t available = fresh.numFrames;
            const std::int64_t take = std::min(available, remaining);
            if (take < available) {
                const std::size_t remainderFloats =
                    static_cast<std::size_t>(available - take) * static_cast<std::size_t>(channels);
                if (m_pendingAudio.size() < remainderFloats) {
                    m_pendingAudio.resize(remainderFloats);
                }
                std::memcpy(m_pendingAudio.data(),
                            fresh.interleavedPcm + take * static_cast<std::int64_t>(channels),
                            remainderFloats * sizeof(float));
                m_pendingAudioFrames = available - take;
                m_pendingAudioOffset = 0;
            }
            fresh.numFrames = static_cast<int>(take);
            if (!m_muxer.writeAudioChunk(fresh)) {
                return false;
            }
            m_audioSamplesWritten += take;
            remaining -= take;
            continue;
        }
        const std::int64_t pendingRemaining = m_pendingAudioFrames - m_pendingAudioOffset;
        const std::int64_t take = std::min(pendingRemaining, remaining);
        AudioChunk chunk;
        chunk.interleavedPcm =
            m_pendingAudio.data() + static_cast<std::size_t>(m_pendingAudioOffset) *
                                        static_cast<std::size_t>(channels);
        chunk.numFrames = static_cast<int>(take);
        chunk.sampleRate = m_config.audioSampleRate;
        chunk.channels = channels;
        chunk.ptsMs = 0;
        if (!m_muxer.writeAudioChunk(chunk)) {
            return false;
        }
        m_pendingAudioOffset += take;
        m_audioSamplesWritten += take;
        remaining -= take;
        if (m_pendingAudioOffset >= m_pendingAudioFrames) {
            m_pendingAudioFrames = 0;
            m_pendingAudioOffset = 0;
        }
    }
    return true;
}

// 双轨读取：track 0 只取系统声，track 1 只取麦克风；单路增益/静音仍由 AudioMixer 平滑处理
bool RecorderEngine::readDualTrackChunk(int track, AudioChunk& outChunk) {
    IAudioSource* source = nullptr;
    if (track == 0 && m_testSystemAudio != nullptr) {
        source = m_testSystemAudio.get();
    } else if (track == 1 && m_testMicAudio != nullptr) {
        source = m_testMicAudio.get();
    } else if (track == 0) {
        source = m_systemAudio.get();
    } else {
        source = m_micAudio.get();
    }
    if (source == nullptr) {
        return false;
    }
    AudioChunk fresh;
    if (!source->readChunk(fresh, 0) || fresh.numFrames <= 0) {
        return false;
    }
    const int channels = m_config.audioChannels;
    const std::size_t floatCount = static_cast<std::size_t>(fresh.numFrames) * static_cast<std::size_t>(channels);
    auto& buffers = m_dualTracks[static_cast<std::size_t>(track)];
    if (buffers.scratch.size() < floatCount) {
        buffers.scratch.resize(floatCount);
    }
    m_audioMixer.mix(track == 0 ? fresh.interleavedPcm : nullptr, track == 1 ? fresh.interleavedPcm : nullptr,
                     buffers.scratch.data(), floatCount);
    outChunk.interleavedPcm = buffers.scratch.data();
    outChunk.numFrames = fresh.numFrames;
    outChunk.sampleRate = m_config.audioSampleRate;
    outChunk.channels = channels;
    outChunk.ptsMs = 0;
    return true;
}

// 双轨独立推流：与单轨 writeAudioFrames 相同的尾块暂存策略，但按轨隔离与计数
bool RecorderEngine::writeDualAudioFrames(int track, std::int64_t maxFrames) {
    const int channels = m_config.audioChannels;
    auto& buffers = m_dualTracks[static_cast<std::size_t>(track)];
    std::int64_t remaining = maxFrames;
    while (remaining > 0) {
        if (buffers.pendingOffset >= buffers.pendingFrames) {
            AudioChunk fresh;
            if (!readDualTrackChunk(track, fresh)) {
                // 该路源缺失/暂未出数据：补静音保持轨道与视频等长（另一路不受影响）
                if (m_silenceBuffer.empty()) {
                    return false;
                }
                const int silenceFrames = static_cast<int>(std::min<std::int64_t>(remaining, kAudioChunkFrames));
                AudioChunk silence;
                silence.interleavedPcm = m_silenceBuffer.data();
                silence.numFrames = silenceFrames;
                silence.sampleRate = m_config.audioSampleRate;
                silence.channels = channels;
                silence.ptsMs = 0;
                if (!m_muxer.writeAudioChunk(silence, track)) {
                    return false;
                }
                buffers.samplesWritten += silenceFrames;
                remaining -= silenceFrames;
                continue;
            }
            const std::int64_t available = fresh.numFrames;
            const std::int64_t take = std::min(available, remaining);
            if (take < available) {
                const std::size_t remainderFloats =
                    static_cast<std::size_t>(available - take) * static_cast<std::size_t>(channels);
                if (buffers.pending.size() < remainderFloats) {
                    buffers.pending.resize(remainderFloats);
                }
                std::memcpy(buffers.pending.data(),
                            fresh.interleavedPcm + take * static_cast<std::int64_t>(channels),
                            remainderFloats * sizeof(float));
                buffers.pendingFrames = available - take;
                buffers.pendingOffset = 0;
            }
            fresh.numFrames = static_cast<int>(take);
            if (!m_muxer.writeAudioChunk(fresh, track)) {
                return false;
            }
            buffers.samplesWritten += take;
            remaining -= take;
            continue;
        }
        const std::int64_t pendingRemaining = buffers.pendingFrames - buffers.pendingOffset;
        const std::int64_t take = std::min(pendingRemaining, remaining);
        AudioChunk chunk;
        chunk.interleavedPcm =
            buffers.pending.data() +
            static_cast<std::size_t>(buffers.pendingOffset) * static_cast<std::size_t>(channels);
        chunk.numFrames = static_cast<int>(take);
        chunk.sampleRate = m_config.audioSampleRate;
        chunk.channels = channels;
        chunk.ptsMs = 0;
        if (!m_muxer.writeAudioChunk(chunk, track)) {
            return false;
        }
        buffers.pendingOffset += take;
        buffers.samplesWritten += take;
        remaining -= take;
        if (buffers.pendingOffset >= buffers.pendingFrames) {
            buffers.pendingFrames = 0;
            buffers.pendingOffset = 0;
        }
    }
    return true;
}

void RecorderEngine::clearDualAudioBuffers() {
    for (DualTrackBuffers& buffers : m_dualTracks) {
        buffers.pendingFrames = 0;
        buffers.pendingOffset = 0;
        buffers.samplesWritten = 0;
    }
}

void RecorderEngine::keepLatestAudio(std::size_t keepFloats) {
    if (m_audioSource != nullptr) {
        m_audioSource->keepLatest(keepFloats);
    }
    if (m_systemAudio != nullptr) {
        m_systemAudio->keepLatest(keepFloats);
    }
    if (m_micAudio != nullptr) {
        m_micAudio->keepLatest(keepFloats);
    }
}

void RecorderEngine::clearAudioBuffers() {
    if (m_audioSource != nullptr) {
        m_audioSource->clearBuffer();
    }
    if (m_systemAudio != nullptr) {
        m_systemAudio->clearBuffer();
    }
    if (m_micAudio != nullptr) {
        m_micAudio->clearBuffer();
    }
    if (m_testSystemAudio != nullptr) {
        m_testSystemAudio->clearBuffer();
    }
    if (m_testMicAudio != nullptr) {
        m_testMicAudio->clearBuffer();
    }
    // 双轨：暂停/恢复必须连暂存尾块一起丢弃，否则恢复后先吐出暂停前的残余音频
    // 注意不能动 samplesWritten（音画同步计数与时钟共用时间轴，清零会导致恢复瞬间疯狂补写）
    for (DualTrackBuffers& track : m_dualTracks) {
        track.pending.clear();
        track.pendingFrames = 0;
        track.pendingOffset = 0;
    }
    m_pendingAudioFrames = 0;
    m_pendingAudioOffset = 0;
}

void RecorderEngine::stopAudioCapture() {
    if (m_audioSource != nullptr) {
        m_audioSource->stop();
    }
    if (m_systemAudio != nullptr) {
        m_systemAudio->stop();
    }
    if (m_micAudio != nullptr) {
        m_micAudio->stop();
    }
    if (m_testSystemAudio != nullptr) {
        m_testSystemAudio->stop();
    }
    if (m_testMicAudio != nullptr) {
        m_testMicAudio->stop();
    }
}

// 音频管线构建：单测/无设备走测试音或静音源；真实采集按模式创建 Loopback/Mic。
// 任一路初始化失败只降级为静音音轨并记日志，绝不让音频异常阻断视频录制。
bool RecorderEngine::createAudioPipeline() {
    m_audioSource.reset();
    m_systemAudio.reset();
    m_micAudio.reset();
    m_testSystemAudio.reset();
    m_testMicAudio.reset();
    clearAudioBuffers();
    m_mixScratch.assign(static_cast<std::size_t>(kAudioChunkFrames) *
                            static_cast<std::size_t>(m_config.audioChannels),
                        0.0f);
    // 新会话从当前目标增益直接起步，避免继承上一会话未完成的斜坡
    m_audioMixer.resetSmoothing();

    // 单测注入优先：双轨各用独立频率测试音，零硬件依赖、完全确定性
    if (m_testSystemHz > 0.0 && m_testMicHz > 0.0 && m_config.separateAudioTracks) {
        auto systemTone = std::make_unique<TestToneAudioSource>();
        systemTone->setFrequency(m_testSystemHz);
        auto micTone = std::make_unique<TestToneAudioSource>();
        micTone->setFrequency(m_testMicHz);
        if (systemTone->initialize(m_config.audioSampleRate, m_config.audioChannels) &&
            micTone->initialize(m_config.audioSampleRate, m_config.audioChannels) && systemTone->start() &&
            micTone->start()) {
            m_testSystemAudio = std::move(systemTone);
            m_testMicAudio = std::move(micTone);
            return true;
        }
        // 注入失败继续走真实采集/静音降级，绝不阻断录制
    }

    const bool realCapture =
        !m_config.useTestToneAudio && m_config.audioCaptureMode != AudioCaptureMode::None;
    if (!realCapture) {
        m_audioSource = m_config.useTestToneAudio
                            ? std::unique_ptr<IAudioSource>(new TestToneAudioSource())
                            : std::unique_ptr<IAudioSource>(new SilentAudioSource());
        return m_audioSource->initialize(m_config.audioSampleRate, m_config.audioChannels) &&
               m_audioSource->start();
    }

    const bool wantSystem = m_config.audioCaptureMode == AudioCaptureMode::SystemOnly ||
                            m_config.audioCaptureMode == AudioCaptureMode::Mixed;
    const bool wantMic = m_config.audioCaptureMode == AudioCaptureMode::MicrophoneOnly ||
                         m_config.audioCaptureMode == AudioCaptureMode::Mixed;
    if (wantSystem) {
        m_systemAudio.reset(new WasapiAudioSource(WasapiAudioSource::Mode::Loopback));
    }
    if (wantMic) {
        m_micAudio.reset(new WasapiAudioSource(WasapiAudioSource::Mode::Microphone));
    }
    bool ready = true;
    if (m_systemAudio != nullptr &&
        !m_systemAudio->initialize(m_config.audioSampleRate, m_config.audioChannels)) {
        ready = false;
    }
    if (m_micAudio != nullptr && !m_micAudio->initialize(m_config.audioSampleRate, m_config.audioChannels)) {
        ready = false;
    }
    if (ready) {
        const bool systemStarted = m_systemAudio == nullptr || m_systemAudio->start();
        const bool micStarted = m_micAudio == nullptr || m_micAudio->start();
        ready = systemStarted && micStarted;
        if (!ready) {
            stopAudioCapture();
        }
    }
    if (!ready) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning,
                                                 "真实音频采集初始化失败，本次录制降级为静音音轨");
        m_systemAudio.reset();
        m_micAudio.reset();
        m_audioSource.reset(new SilentAudioSource());
        return m_audioSource->initialize(m_config.audioSampleRate, m_config.audioChannels) &&
               m_audioSource->start();
    }
    return true;
}

void RecorderEngine::padAudioToVideoDuration() {
    if (!hasAudioCapture() || !m_muxer.isOpen()) {
        return;
    }
    if (m_lastVideoPtsMs <= 0) {
        return;
    }
    // 容器按 1/fps 给末帧补显示时长；AAC 帧长固定 1024 样本，补零尾部必须落在该栅格上，
    // 否则 finalize() 补齐最后一个 AAC 帧时会把音频尾巴撑出最多 21.33ms（A/V 跨距漂移）
    const std::int64_t frameDurationMs = 1000 / std::max(1, m_config.fps);
    const std::int64_t videoEndMs = m_lastVideoPtsMs + frameDurationMs;
    const std::int64_t videoEndSamples = videoEndMs * m_config.audioSampleRate / 1000;
    const std::int64_t targetSamples =
        (videoEndSamples + kAacFrameSamples - 1) / kAacFrameSamples * kAacFrameSamples;
    const std::int64_t audioEndMs = targetSamples * 1000 / m_config.audioSampleRate;
    // 音频栅格点晚于视频结束：使用已缓存的“最后一张真实画面”补尾定格，
    // 严禁调用已 stop() 的 m_videoSource->acquireFrame() 导致末帧写入纯黑/异常帧！
    if (audioEndMs > videoEndMs) {
        const std::int64_t tailPtsMs = audioEndMs - frameDurationMs;
        if (tailPtsMs > m_lastVideoPtsMs && m_hasValidVideoFrame) {
            writeCachedLastYuvFrame(tailPtsMs);
        }
    }
    if (m_dualAudio) {
        // 双轨：两条 AAC 轨各自补齐到同一目标样本数，保证 a:0 / a:1 与视频时长差 <= 5ms
        for (int track = 0; track < 2; ++track) {
            auto& buffers = m_dualTracks[static_cast<std::size_t>(track)];
            while (buffers.samplesWritten < targetSamples) {
                const std::int64_t remaining = targetSamples - buffers.samplesWritten;
                const int framesToWrite = static_cast<int>(std::min<std::int64_t>(remaining, kAudioChunkFrames));
                AudioChunk chunk;
                chunk.interleavedPcm = m_silenceBuffer.data();
                chunk.numFrames = framesToWrite;
                chunk.sampleRate = m_config.audioSampleRate;
                chunk.channels = m_config.audioChannels;
                chunk.ptsMs = buffers.samplesWritten * 1000 / m_config.audioSampleRate;
                if (!m_muxer.writeAudioChunk(chunk, track)) {
                    break;
                }
                buffers.samplesWritten += framesToWrite;
            }
        }
        return;
    }
    while (m_audioSamplesWritten < targetSamples) {
        const std::int64_t remaining = targetSamples - m_audioSamplesWritten;
        const int framesToWrite = static_cast<int>(std::min<std::int64_t>(remaining, kAudioChunkFrames));
        AudioChunk chunk;
        chunk.interleavedPcm = m_silenceBuffer.data();
        chunk.numFrames = framesToWrite;
        chunk.sampleRate = m_config.audioSampleRate;
        chunk.channels = m_config.audioChannels;
        chunk.ptsMs = m_audioSamplesWritten * 1000 / m_config.audioSampleRate;
        if (!m_muxer.writeAudioChunk(chunk)) {
            break;
        }
        m_audioSamplesWritten += framesToWrite;
    }
}

bool RecorderEngine::rotateSegmentAfterSourceLoss() {
    if (m_audioOnly || !m_muxer.isOpen()) {
        return false;
    }

    // 1) 切段前补齐尾音：本段音画严格等长，拼接时下一段起点才不会整体前移
    if (hasAudioCapture() && m_config.enableAudio) {
        padAudioToVideoDuration();
    }
    // 关闭当前分段（写 trailer + 段内 faststart）；首段由最终路径原子改名为 _part001
    if (!m_muxer.finalize()) {
        return false;
    }
    std::wstring finishedPath = m_currentSegmentPath.empty() ? m_config.outputPath : m_currentSegmentPath;
    if (m_segmentIndex == 0) {
        const std::wstring partPath = makeSegmentPath(m_config.outputPath, 1);
        if (!MoveFileExW(finishedPath.c_str(), partPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return false;
        }
        m_segmentIndex = 1;
        finishedPath = partPath;
    }
    m_segmentFiles.push_back(finishedPath);

    // 2) 重建采集源：最多 3 次、每次间隔 300ms，覆盖驱动复位窗口
    bool sourceReady = false;
    for (int attempt = 0; attempt < kSegmentRebuildAttempts; ++attempt) {
        if (attempt > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kSegmentRebuildIntervalMs));
        }
        if (m_videoSource) {
            m_videoSource->stop();
            m_videoSource.reset();
        }
        m_videoSource = VideoSourceFactory::create(m_config.source, false);
        if (m_videoSource && m_videoSource->start()) {
            sourceReady = true;
            break;
        }
        if (m_videoSource) {
            m_videoSource->stop();
            m_videoSource.reset();
        }
        if (!m_running.load(std::memory_order_acquire)) {
            break;
        }
    }
    if (!sourceReady) {
        return false;
    }
    m_videoSourceKind = VideoSourceFactory::kindOf(m_videoSource.get());

    // 3) 打开下一分段继续录制
    const int nextIndex = m_segmentIndex + 1;
    const std::wstring nextPath = makeSegmentPath(m_config.outputPath, nextIndex);
    EncoderConfig segmentConfig = m_encoderConfig;
    segmentConfig.outputPath = nextPath;
    if (!m_muxer.open(segmentConfig)) {
        return false;
    }
    m_currentSegmentPath = nextPath;
    m_segmentIndex = nextIndex;
    m_consecutiveAcquireFailures = 0;

    // 4) 新分段音画时间轴同时归零：重建期间（300~900ms）积压的陈旧音频全部丢弃，
    //    仅保留最新 25ms 防抖垫层；首帧重新确立本段 PTS 基准，避免旧帧/旧时间轴跳变
    m_segmentPtsBaseMs = 0;
    m_segmentBasePending = true;
    m_audioSamplesWritten = 0;
    m_lastVideoPtsMs = 0;
    m_hasValidVideoFrame = false;
    m_pendingAudioFrames = 0;
    m_pendingAudioOffset = 0;
    clearDualAudioBuffers();
    if (hasAudioCapture()) {
        keepLatestAudio(static_cast<std::size_t>(m_config.audioSampleRate) *
                        static_cast<std::size_t>(m_config.audioChannels) * 25 / 1000);
    }
    common::DiagnosticLogger::instance().log(
        common::DiagnosticLogger::Level::Warning,
        "[WARN] 检测到显卡/采集源复位，已自动切出分段继续录制");
    return true;
}

void RecorderEngine::resetSegmentState() {
    m_segmentFiles.clear();
    m_segmentIndex = 0;
    m_currentSegmentPath.clear();
    m_segmentPtsBaseMs = 0;
    m_segmentBasePending = false;
}

void RecorderEngine::releaseSession() {
    if (m_videoSource) {
        m_videoSource->stop();
        m_videoSource.reset();
    }
    if (m_audioSource) {
        m_audioSource->stop();
        m_audioSource.reset();
    }
    if (m_systemAudio) {
        m_systemAudio->stop();
        m_systemAudio.reset();
    }
    if (m_micAudio) {
        m_micAudio->stop();
        m_micAudio.reset();
    }
    if (m_testSystemAudio) {
        m_testSystemAudio->stop();
        m_testSystemAudio.reset();
    }
    if (m_testMicAudio) {
        m_testMicAudio->stop();
        m_testMicAudio.reset();
    }
    m_compositor.stop();
    m_dualAudio = false;
    clearDualAudioBuffers();
    m_silenceBuffer.clear();
    m_mixScratch.clear();
    m_pendingAudio.clear();
    m_pendingAudioFrames = 0;
    m_pendingAudioOffset = 0;
    m_lastYuvBuffer.clear();
    m_hasValidVideoFrame = false;
    if (m_previewScaler != nullptr) {
        sws_freeContext(m_previewScaler);
        m_previewScaler = nullptr;
    }
    m_previewBgra.clear();
    m_previewBgra.shrink_to_fit();
    m_previewWidth = 0;
    m_previewHeight = 0;
    m_lastPreviewSubmitMs = -1000;
    m_hasPreviewFrame = false;  // 会话结束清缓存标志，下次录制静止桌面不得复用上一会话预览帧
    m_consecutiveAcquireFailures = 0;
    {
        std::lock_guard<std::mutex> lock(m_layersMutex);
        m_pendingLayers.clear();
    }
    m_layersDirty.store(false, std::memory_order_release);
}

}  // namespace wpsrecorder::core
