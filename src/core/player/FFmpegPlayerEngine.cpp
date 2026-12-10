#include "player/FFmpegPlayerEngine.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

constexpr int kOutSampleRate = 48000;
constexpr int kOutChannels = 2;
constexpr int kWaveBlockCount = 8;
constexpr int kWaveBlockFrames = 1920;  // 40 ms @ 48 kHz
constexpr std::int64_t kMaxVideoPixels = 8192LL * 4320LL;
constexpr const char* kFormatWhitelist = "mov,mp4,m4a,3gp,3g2,mj2,avi,flv,matroska,webm,wav";

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int needed =
        ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return std::string();
    }
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr,
                          nullptr);
    return utf8;
}

std::string avErrorToString(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buf, sizeof(buf));
    return std::string(buf);
}

bool containsUrlScheme(const std::wstring& path) {
    return path.find(L"://") != std::wstring::npos;
}

std::int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::int64_t streamPtsToMs(std::int64_t pts, AVRational timeBase) {
    if (pts == AV_NOPTS_VALUE || timeBase.den <= 0) {
        return 0;
    }
    return av_rescale_q(pts, timeBase, AVRational{1, 1000});
}

void computeScaledDimensions(int srcW, int srcH, int maxW, int maxH, int& dstW, int& dstH) {
    if (srcW <= 0 || srcH <= 0) {
        dstW = 0;
        dstH = 0;
        return;
    }
    if (maxW <= 0 || maxH <= 0 || (srcW <= maxW && srcH <= maxH)) {
        dstW = srcW;
        dstH = srcH;
        return;
    }
    const double scale =
        std::min(static_cast<double>(maxW) / static_cast<double>(srcW),
                 static_cast<double>(maxH) / static_cast<double>(srcH));
    dstW = std::max(2, static_cast<int>(std::lround(static_cast<double>(srcW) * scale)) & ~1);
    dstH = std::max(2, static_cast<int>(std::lround(static_cast<double>(srcH) * scale)) & ~1);
}

// 统一安全打开只读媒体容器（供 open 与缩略图抽帧共用）
AVFormatContext* openSafeMediaContainer(const std::wstring& filePath, std::string& errorOut) {
    if (filePath.empty()) {
        errorOut = "文件路径为空";
        return nullptr;
    }
    if (containsUrlScheme(filePath) || common::SecureFileGuard::isUnsafeOrDevicePath(filePath)) {
        errorOut = "安全门禁拦截：禁止打开网络协议、UNC 或设备路径";
        return nullptr;
    }
    common::UniqueHandle probeHandle = common::SecureFileGuard::openValidatedLocalFile(
        filePath, 0, common::FileShareMode::AllowConcurrentWriter);
    if (!probeHandle.isValid()) {
        errorOut = "安全门禁拦截：文件不存在、非本地磁盘文件或存在重解析点/多硬链接";
        return nullptr;
    }
    probeHandle.reset();

    AVFormatContext* ctx = avformat_alloc_context();
    if (ctx == nullptr) {
        errorOut = "无法分配解复用上下文";
        return nullptr;
    }
    ctx->probesize = 10 * 1024 * 1024;
    ctx->max_analyze_duration = 5 * AV_TIME_BASE;

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "protocol_whitelist", "file", 0);
    av_dict_set(&opts, "format_whitelist", kFormatWhitelist, 0);

    const std::string utf8Path = wideToUtf8(filePath);
    const int openErr = avformat_open_input(&ctx, utf8Path.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (openErr < 0) {
        errorOut = "媒体打开失败（格式/协议未通过白名单或文件损坏）：" + avErrorToString(openErr);
        avformat_free_context(ctx);
        return nullptr;
    }

    const int streamErr = avformat_find_stream_info(ctx, nullptr);
    if (streamErr < 0) {
        errorOut = "解析媒体流信息失败：" + avErrorToString(streamErr);
        avformat_close_input(&ctx);
        return nullptr;
    }

    for (unsigned int i = 0; i < ctx->nb_streams; ++i) {
        const AVCodecParameters* par = ctx->streams[i]->codecpar;
        if (par == nullptr) {
            continue;
        }
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (par->width <= 0 || par->height <= 0 ||
                static_cast<std::int64_t>(par->width) * static_cast<std::int64_t>(par->height) > kMaxVideoPixels) {
                errorOut = "安全门禁拦截：视频分辨率非法或超过 8K 安全上限";
                avformat_close_input(&ctx);
                return nullptr;
            }
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
            const int ch = par->ch_layout.nb_channels;
            if (ch < 1 || ch > 8 || par->sample_rate < 8000 || par->sample_rate > 192000) {
                errorOut = "安全门禁拦截：音频声道数或采样率超出安全范围";
                avformat_close_input(&ctx);
                return nullptr;
            }
        }
    }
    return ctx;
}

}  // namespace

// -------------------- BoundedPacketQueue --------------------

FFmpegPlayerEngine::BoundedPacketQueue::BoundedPacketQueue(std::size_t capacity) : m_capacity(capacity) {}

FFmpegPlayerEngine::BoundedPacketQueue::~BoundedPacketQueue() {
    clear();
}

void FFmpegPlayerEngine::BoundedPacketQueue::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& item : m_queue) {
        if (item.pkt != nullptr) {
            av_packet_free(&item.pkt);
        }
    }
    m_queue.clear();
    m_aborted = false;
}

void FFmpegPlayerEngine::BoundedPacketQueue::abort() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_aborted = true;
    }
    m_notEmpty.notify_all();
    m_notFull.notify_all();
}

void FFmpegPlayerEngine::BoundedPacketQueue::clear() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& item : m_queue) {
            if (item.pkt != nullptr) {
                av_packet_free(&item.pkt);
            }
        }
        m_queue.clear();
    }
    m_notFull.notify_all();
}

bool FFmpegPlayerEngine::BoundedPacketQueue::pushPacket(AVPacket* pkt, std::uint64_t serial) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_notFull.wait(lock, [this]() { return m_aborted || m_queue.size() < m_capacity; });
    if (m_aborted) {
        if (pkt != nullptr) {
            av_packet_free(&pkt);
        }
        return false;
    }
    m_queue.push_back(QueuedPacket{pkt, serial, false, false});
    lock.unlock();
    m_notEmpty.notify_one();
    return true;
}

void FFmpegPlayerEngine::BoundedPacketQueue::pushFlush(std::uint64_t serial) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& item : m_queue) {
            if (item.pkt != nullptr) {
                av_packet_free(&item.pkt);
            }
        }
        m_queue.clear();
        m_queue.push_back(QueuedPacket{nullptr, serial, true, false});
    }
    m_notEmpty.notify_all();
    m_notFull.notify_all();
}

void FFmpegPlayerEngine::BoundedPacketQueue::pushEof(std::uint64_t serial) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_aborted) {
            return;
        }
        m_queue.push_back(QueuedPacket{nullptr, serial, false, true});
    }
    m_notEmpty.notify_all();
}

bool FFmpegPlayerEngine::BoundedPacketQueue::pop(QueuedPacket& out) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_notEmpty.wait(lock, [this]() { return m_aborted || !m_queue.empty(); });
    if (m_aborted) {
        return false;
    }
    out = m_queue.front();
    m_queue.pop_front();
    lock.unlock();
    m_notFull.notify_one();
    return true;
}

// -------------------- WaveOutContext --------------------

struct FFmpegPlayerEngine::WaveOutContext {
    HWAVEOUT handle = nullptr;
    HANDLE doneEvent = nullptr;
    struct Block {
        WAVEHDR header{};
        std::vector<std::int16_t> samples;
        bool prepared = false;
        bool inFlight = false;
    };
    std::vector<Block> blocks;
    int nextIndex = 0;
    std::vector<std::int16_t> staging;
    std::int64_t submittedSamples = 0;
};

FFmpegPlayerEngine::FFmpegPlayerEngine() = default;

FFmpegPlayerEngine::~FFmpegPlayerEngine() {
    close();
}

void FFmpegPlayerEngine::setLastError(const std::string& err) {
    m_lastError = err;
    if (!err.empty()) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, err.c_str());
    }
}

std::string FFmpegPlayerEngine::lastError() const {
    std::lock_guard<std::mutex> lock(m_apiMutex);
    return m_lastError;
}

MediaInfo FFmpegPlayerEngine::mediaInfo() const {
    std::lock_guard<std::mutex> lock(m_apiMutex);
    return m_info;
}

void FFmpegPlayerEngine::setVideoFrameCallback(VideoFrameCallback callback) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_videoCallback = std::move(callback);
}

void FFmpegPlayerEngine::setStateCallback(StateCallback callback) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_stateCallback = std::move(callback);
}

void FFmpegPlayerEngine::setAudioFramePtsCallback(AudioFramePtsCallback callback) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_audioPtsCallback = std::move(callback);
}

void FFmpegPlayerEngine::setMaxVideoOutputSize(int maxWidth, int maxHeight) {
    m_maxOutWidth.store(std::clamp(maxWidth, 160, 7680), std::memory_order_relaxed);
    m_maxOutHeight.store(std::clamp(maxHeight, 90, 4320), std::memory_order_relaxed);
}

void FFmpegPlayerEngine::emitState(PlayerState st, std::int64_t posMs, bool reachedEnd) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        cb = m_stateCallback;
    }
    if (cb) {
        cb(st, posMs, reachedEnd);
    }
}

bool FFmpegPlayerEngine::openWaveOut() {
    closeWaveOut();
    auto* ctx = new WaveOutContext();
    ctx->doneEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ctx->doneEvent == nullptr) {
        delete ctx;
        return false;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = static_cast<WORD>(kOutChannels);
    wfx.nSamplesPerSec = static_cast<DWORD>(kOutSampleRate);
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    const MMRESULT mm = ::waveOutOpen(&ctx->handle, WAVE_MAPPER, &wfx,
                                      reinterpret_cast<DWORD_PTR>(ctx->doneEvent), 0, CALLBACK_EVENT);
    if (mm != MMSYSERR_NOERROR || ctx->handle == nullptr) {
        ::CloseHandle(ctx->doneEvent);
        delete ctx;
        return false;
    }

    ctx->blocks.resize(static_cast<std::size_t>(kWaveBlockCount));
    for (auto& blk : ctx->blocks) {
        blk.samples.assign(static_cast<std::size_t>(kWaveBlockFrames) * static_cast<std::size_t>(kOutChannels), 0);
        blk.header.lpData = reinterpret_cast<LPSTR>(blk.samples.data());
        blk.header.dwBufferLength = static_cast<DWORD>(blk.samples.size() * sizeof(std::int16_t));
        if (::waveOutPrepareHeader(ctx->handle, &blk.header, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            blk.prepared = true;
        }
    }
    m_waveOut = ctx;
    return true;
}

void FFmpegPlayerEngine::resetWaveOut() {
    if (m_waveOut == nullptr || m_waveOut->handle == nullptr) {
        std::lock_guard<std::mutex> lk(m_clockMutex);
        m_audioClockAnchored = false;
        return;
    }
    ::waveOutReset(m_waveOut->handle);
    for (auto& blk : m_waveOut->blocks) {
        blk.inFlight = false;
    }
    m_waveOut->staging.clear();
    m_waveOut->nextIndex = 0;
    m_waveOut->submittedSamples = 0;
    std::lock_guard<std::mutex> lk(m_clockMutex);
    m_audioClockAnchored = false;
}

void FFmpegPlayerEngine::closeWaveOut() {
    if (m_waveOut == nullptr) {
        return;
    }
    if (m_waveOut->handle != nullptr) {
        ::waveOutReset(m_waveOut->handle);
        for (auto& blk : m_waveOut->blocks) {
            if (blk.prepared) {
                ::waveOutUnprepareHeader(m_waveOut->handle, &blk.header, sizeof(WAVEHDR));
                blk.prepared = false;
            }
        }
        ::waveOutClose(m_waveOut->handle);
        m_waveOut->handle = nullptr;
    }
    if (m_waveOut->doneEvent != nullptr) {
        ::CloseHandle(m_waveOut->doneEvent);
        m_waveOut->doneEvent = nullptr;
    }
    delete m_waveOut;
    m_waveOut = nullptr;
    std::lock_guard<std::mutex> lk(m_clockMutex);
    m_audioClockAnchored = false;
}

void FFmpegPlayerEngine::writeWaveOutSamples(const std::int16_t* interleavedStereo, int numFrames,
                                             std::int64_t framePtsMs, std::uint64_t itemSerial) {
    if (interleavedStereo == nullptr || numFrames <= 0) {
        return;
    }
    if (itemSerial != m_serial.load(std::memory_order_acquire) ||
        m_abortPlayback.load(std::memory_order_acquire) ||
        m_seekRequested.load(std::memory_order_acquire)) {
        return;
    }
    const float vol = std::clamp(m_volume.load(std::memory_order_relaxed), 0.0f, 1.0f);
    const std::size_t sampleCount = static_cast<std::size_t>(numFrames) * static_cast<std::size_t>(kOutChannels);

    if (m_waveOut == nullptr || m_waveOut->handle == nullptr) {
        std::lock_guard<std::mutex> lk(m_clockMutex);
        if (!m_audioClockAnchored && itemSerial == m_serial.load(std::memory_order_acquire)) {
            m_audioClockAnchored = true;
            m_wallAnchorPtsMs = framePtsMs;
            m_wallAnchorTickUs = steadyNowUs();
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lk(m_clockMutex);
        if (!m_audioClockAnchored && itemSerial == m_serial.load(std::memory_order_acquire)) {
            MMTIME mmTime{};
            mmTime.wType = TIME_SAMPLES;
            std::int64_t baseSamples = 0;
            if (::waveOutGetPosition(m_waveOut->handle, &mmTime, sizeof(mmTime)) == MMSYSERR_NOERROR &&
                mmTime.wType == TIME_SAMPLES) {
                baseSamples = static_cast<std::int64_t>(mmTime.u.sample);
            }
            m_audioAnchorPtsMs = framePtsMs;
            m_audioPlayedBaseSamples = baseSamples;
            m_audioClockAnchored = true;
        }
    }

    const std::size_t prevSize = m_waveOut->staging.size();
    m_waveOut->staging.resize(prevSize + sampleCount);
    if (std::fabs(vol - 1.0f) < 1e-4f) {
        std::memcpy(m_waveOut->staging.data() + prevSize, interleavedStereo, sampleCount * sizeof(std::int16_t));
    } else if (vol <= 1e-4f) {
        std::memset(m_waveOut->staging.data() + prevSize, 0, sampleCount * sizeof(std::int16_t));
    } else {
        for (std::size_t i = 0; i < sampleCount; ++i) {
            const int scaled = static_cast<int>(std::lround(static_cast<float>(interleavedStereo[i]) * vol));
            m_waveOut->staging[prevSize + i] = static_cast<std::int16_t>(std::clamp(scaled, -32768, 32767));
        }
    }

    const std::size_t blockSamples = static_cast<std::size_t>(kWaveBlockFrames) * static_cast<std::size_t>(kOutChannels);
    std::size_t consumed = 0;
    while (m_waveOut->staging.size() - consumed >= blockSamples) {
        if (m_abortPlayback.load(std::memory_order_acquire) || m_seekRequested.load(std::memory_order_acquire) ||
            itemSerial != m_serial.load(std::memory_order_acquire)) {
            break;
        }
        auto& blk = m_waveOut->blocks[static_cast<std::size_t>(m_waveOut->nextIndex)];
        while (blk.inFlight && (blk.header.dwFlags & WHDR_DONE) == 0) {
            if (m_abortPlayback.load(std::memory_order_acquire) || m_seekRequested.load(std::memory_order_acquire) ||
                itemSerial != m_serial.load(std::memory_order_acquire)) {
                return;
            }
            ::WaitForSingleObject(m_waveOut->doneEvent, 15);
        }
        blk.inFlight = false;
        std::memcpy(blk.samples.data(), m_waveOut->staging.data() + consumed, blockSamples * sizeof(std::int16_t));
        blk.header.dwBufferLength = static_cast<DWORD>(blockSamples * sizeof(std::int16_t));
        if (::waveOutWrite(m_waveOut->handle, &blk.header, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            blk.inFlight = true;
            m_waveOut->submittedSamples += kWaveBlockFrames;
        }
        m_waveOut->nextIndex = (m_waveOut->nextIndex + 1) % kWaveBlockCount;
        consumed += blockSamples;
    }
    if (consumed > 0) {
        m_waveOut->staging.erase(m_waveOut->staging.begin(),
                                 m_waveOut->staging.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
}

std::int64_t FFmpegPlayerEngine::currentMasterClockMs() const {
    const double rate = std::clamp(m_playbackRate.load(std::memory_order_relaxed), 0.5, 2.0);
    std::lock_guard<std::mutex> lk(m_clockMutex);
    if (m_info.hasAudio && m_waveOut != nullptr && m_waveOut->handle != nullptr && m_audioClockAnchored) {
        MMTIME mmTime{};
        mmTime.wType = TIME_SAMPLES;
        if (::waveOutGetPosition(m_waveOut->handle, &mmTime, sizeof(mmTime)) == MMSYSERR_NOERROR &&
            mmTime.wType == TIME_SAMPLES) {
            const std::int64_t playedSamples =
                std::max<std::int64_t>(0, static_cast<std::int64_t>(mmTime.u.sample) - m_audioPlayedBaseSamples);
            const double playedOutMs = static_cast<double>(playedSamples) * 1000.0 / static_cast<double>(kOutSampleRate);
            return m_audioAnchorPtsMs + static_cast<std::int64_t>(std::llround(playedOutMs * rate));
        }
    }
    const std::int64_t elapsedUs = std::max<std::int64_t>(0, steadyNowUs() - m_wallAnchorTickUs);
    return m_wallAnchorPtsMs + static_cast<std::int64_t>(std::llround(static_cast<double>(elapsedUs) * rate / 1000.0));
}

bool FFmpegPlayerEngine::initAudioFilterGraph(double rate) {
    releaseAudioFilterGraph();
    const double clampedRate = std::clamp(rate, 0.5, 2.0);
    if (std::fabs(clampedRate - 1.0) < 1e-3) {
        return true;
    }

    m_filterGraph = avfilter_graph_alloc();
    if (m_filterGraph == nullptr) {
        return false;
    }
    const AVFilter* abuffer = avfilter_get_by_name("abuffer");
    const AVFilter* atempo = avfilter_get_by_name("atempo");
    const AVFilter* aformat = avfilter_get_by_name("aformat");
    const AVFilter* abuffersink = avfilter_get_by_name("abuffersink");
    if (abuffer == nullptr || atempo == nullptr || aformat == nullptr || abuffersink == nullptr) {
        releaseAudioFilterGraph();
        return false;
    }

    char srcArgs[256] = {};
    std::snprintf(srcArgs, sizeof(srcArgs), "time_base=1/%d:sample_rate=%d:sample_fmt=s16:channel_layout=stereo",
                  kOutSampleRate, kOutSampleRate);
    if (avfilter_graph_create_filter(&m_filterSrcCtx, abuffer, "in", srcArgs, nullptr, m_filterGraph) < 0) {
        releaseAudioFilterGraph();
        return false;
    }

    char tempoArgs[64] = {};
    std::snprintf(tempoArgs, sizeof(tempoArgs), "tempo=%.4f", clampedRate);
    AVFilterContext* tempoCtx = nullptr;
    if (avfilter_graph_create_filter(&tempoCtx, atempo, "tempo", tempoArgs, nullptr, m_filterGraph) < 0) {
        releaseAudioFilterGraph();
        return false;
    }

    AVFilterContext* formatCtx = nullptr;
    char fmtArgs[128] = {};
    std::snprintf(fmtArgs, sizeof(fmtArgs), "sample_fmts=s16:sample_rates=%d:channel_layouts=stereo", kOutSampleRate);
    if (avfilter_graph_create_filter(&formatCtx, aformat, "fmt", fmtArgs, nullptr, m_filterGraph) < 0) {
        releaseAudioFilterGraph();
        return false;
    }

    if (avfilter_graph_create_filter(&m_filterSinkCtx, abuffersink, "out", nullptr, nullptr, m_filterGraph) < 0) {
        releaseAudioFilterGraph();
        return false;
    }

    if (avfilter_link(m_filterSrcCtx, 0, tempoCtx, 0) < 0 || avfilter_link(tempoCtx, 0, formatCtx, 0) < 0 ||
        avfilter_link(formatCtx, 0, m_filterSinkCtx, 0) < 0 || avfilter_graph_config(m_filterGraph, nullptr) < 0) {
        releaseAudioFilterGraph();
        return false;
    }
    return true;
}

void FFmpegPlayerEngine::releaseAudioFilterGraph() {
    if (m_filterGraph != nullptr) {
        avfilter_graph_free(&m_filterGraph);
        m_filterGraph = nullptr;
    }
    m_filterSrcCtx = nullptr;
    m_filterSinkCtx = nullptr;
}

void FFmpegPlayerEngine::stopPreviewSeekThread() {
    {
        std::lock_guard<std::mutex> lk(m_previewSeekMutex);
        m_previewSeekStop = true;
        m_previewSeekPending = false;
    }
    m_previewSeekCv.notify_all();
    if (m_previewSeekThread.joinable()) {
        m_previewSeekThread.join();
    }
}

void FFmpegPlayerEngine::stopPlaybackThreadsLocked() {
    m_abortPlayback.store(true, std::memory_order_release);
    m_videoQueue.abort();
    m_audioQueue.abort();
    m_ctrlCv.notify_all();
    if (m_waveOut != nullptr && m_waveOut->doneEvent != nullptr) {
        ::SetEvent(m_waveOut->doneEvent);
    }
    if (m_demuxThread.joinable()) {
        m_demuxThread.join();
    }
    if (m_audioThread.joinable()) {
        m_audioThread.join();
    }
    if (m_videoThread.joinable()) {
        m_videoThread.join();
    }
    m_videoQueue.clear();
    m_audioQueue.clear();
}

bool FFmpegPlayerEngine::open(const std::wstring& filePath, std::string* errorOut) {
    close();
    std::lock_guard<std::mutex> lock(m_apiMutex);

    std::string openErr;
    m_formatCtx = openSafeMediaContainer(filePath, openErr);
    if (m_formatCtx == nullptr) {
        setLastError(openErr);
        if (errorOut != nullptr) {
            *errorOut = m_lastError;
        }
        return false;
    }

    m_videoStreamIndex = av_find_best_stream(m_formatCtx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    m_audioStreamIndex = av_find_best_stream(m_formatCtx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (m_videoStreamIndex < 0 && m_audioStreamIndex < 0) {
        setLastError("媒体文件中未检测到可用音视频流");
        avformat_close_input(&m_formatCtx);
        if (errorOut != nullptr) {
            *errorOut = m_lastError;
        }
        return false;
    }

    MediaInfo info;
    if (m_formatCtx->duration != AV_NOPTS_VALUE && m_formatCtx->duration > 0) {
        info.durationMs = m_formatCtx->duration / 1000;
    }

    if (m_videoStreamIndex >= 0) {
        AVStream* vs = m_formatCtx->streams[m_videoStreamIndex];
        const AVCodec* vCodec = avcodec_find_decoder(vs->codecpar->codec_id);
        if (vCodec == nullptr) {
            setLastError("未找到对应视频解码器");
            avformat_close_input(&m_formatCtx);
            if (errorOut != nullptr) {
                *errorOut = m_lastError;
            }
            return false;
        }
        m_videoCodecCtx = avcodec_alloc_context3(vCodec);
        if (m_videoCodecCtx != nullptr) {
            m_videoCodecCtx->thread_count = 0;  // 自动多核解码
        }
        if (m_videoCodecCtx == nullptr || avcodec_parameters_to_context(m_videoCodecCtx, vs->codecpar) < 0 ||
            avcodec_open2(m_videoCodecCtx, vCodec, nullptr) < 0) {
            setLastError("打开视频解码器失败");
            if (m_videoCodecCtx != nullptr) {
                avcodec_free_context(&m_videoCodecCtx);
            }
            avformat_close_input(&m_formatCtx);
            if (errorOut != nullptr) {
                *errorOut = m_lastError;
            }
            return false;
        }
        info.hasVideo = true;
        info.width = m_videoCodecCtx->width;
        info.height = m_videoCodecCtx->height;
        info.videoCodec = vCodec->name != nullptr ? vCodec->name : "";
        const AVRational fr = av_guess_frame_rate(m_formatCtx, vs, nullptr);
        if (fr.num > 0 && fr.den > 0) {
            info.fps = av_q2d(fr);
        }
        if (info.durationMs <= 0 && vs->duration != AV_NOPTS_VALUE && vs->duration > 0) {
            info.durationMs = streamPtsToMs(vs->duration, vs->time_base);
        }
    }

    if (m_audioStreamIndex >= 0) {
        AVStream* as = m_formatCtx->streams[m_audioStreamIndex];
        const AVCodec* aCodec = avcodec_find_decoder(as->codecpar->codec_id);
        if (aCodec == nullptr) {
            setLastError("未找到对应音频解码器");
            if (m_videoCodecCtx != nullptr) {
                avcodec_free_context(&m_videoCodecCtx);
            }
            avformat_close_input(&m_formatCtx);
            if (errorOut != nullptr) {
                *errorOut = m_lastError;
            }
            return false;
        }
        m_audioCodecCtx = avcodec_alloc_context3(aCodec);
        if (m_audioCodecCtx == nullptr || avcodec_parameters_to_context(m_audioCodecCtx, as->codecpar) < 0 ||
            avcodec_open2(m_audioCodecCtx, aCodec, nullptr) < 0) {
            setLastError("打开音频解码器失败");
            if (m_audioCodecCtx != nullptr) {
                avcodec_free_context(&m_audioCodecCtx);
            }
            if (m_videoCodecCtx != nullptr) {
                avcodec_free_context(&m_videoCodecCtx);
            }
            avformat_close_input(&m_formatCtx);
            if (errorOut != nullptr) {
                *errorOut = m_lastError;
            }
            return false;
        }
        AVChannelLayout outLayout{};
        av_channel_layout_default(&outLayout, kOutChannels);
        AVChannelLayout inLayout{};
        if (m_audioCodecCtx->ch_layout.nb_channels > 0) {
            av_channel_layout_copy(&inLayout, &m_audioCodecCtx->ch_layout);
        } else {
            av_channel_layout_default(&inLayout, std::max(1, as->codecpar->ch_layout.nb_channels));
        }
        const int swrErr = swr_alloc_set_opts2(&m_swrCtx, &outLayout, AV_SAMPLE_FMT_S16, kOutSampleRate, &inLayout,
                                               m_audioCodecCtx->sample_fmt, m_audioCodecCtx->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&outLayout);
        av_channel_layout_uninit(&inLayout);
        if (swrErr < 0 || m_swrCtx == nullptr || swr_init(m_swrCtx) < 0) {
            setLastError("初始化音频重采样器失败");
            if (m_swrCtx != nullptr) {
                swr_free(&m_swrCtx);
            }
            avcodec_free_context(&m_audioCodecCtx);
            if (m_videoCodecCtx != nullptr) {
                avcodec_free_context(&m_videoCodecCtx);
            }
            avformat_close_input(&m_formatCtx);
            if (errorOut != nullptr) {
                *errorOut = m_lastError;
            }
            return false;
        }
        info.hasAudio = true;
        info.audioCodec = aCodec->name != nullptr ? aCodec->name : "";
        info.sampleRate = m_audioCodecCtx->sample_rate;
        info.channels = m_audioCodecCtx->ch_layout.nb_channels;
        if (info.durationMs <= 0 && as->duration != AV_NOPTS_VALUE && as->duration > 0) {
            info.durationMs = streamPtsToMs(as->duration, as->time_base);
        }
    }

    m_filePath = filePath;
    m_info = info;
    m_positionMs.store(0, std::memory_order_relaxed);
    m_state.store(PlayerState::Stopped, std::memory_order_release);
    m_isOpen.store(true, std::memory_order_release);
    m_lastError.clear();

    if (m_info.hasVideo) {
        std::lock_guard<std::mutex> dlk(m_decoderAccessMutex);
        decodeAndDeliverFrameAt(0, false);
        av_seek_frame(m_formatCtx, -1, 0, AVSEEK_FLAG_BACKWARD);
        if (m_videoCodecCtx != nullptr) {
            avcodec_flush_buffers(m_videoCodecCtx);
        }
        if (m_audioCodecCtx != nullptr) {
            avcodec_flush_buffers(m_audioCodecCtx);
        }
    }

    // 启动轻量预览 Seek 线程，使暂停/停止态拖动进度条同样 100% 异步零卡主线程
    {
        std::lock_guard<std::mutex> lk(m_previewSeekMutex);
        m_previewSeekStop = false;
        m_previewSeekPending = false;
    }
    m_previewSeekThread = std::thread(&FFmpegPlayerEngine::previewSeekLoop, this);
    return true;
}

void FFmpegPlayerEngine::close() {
    stop();
    stopPreviewSeekThread();
    std::lock_guard<std::mutex> lock(m_apiMutex);
    std::lock_guard<std::mutex> dlk(m_decoderAccessMutex);
    closeWaveOut();
    releaseAudioFilterGraph();
    if (m_swsCtx != nullptr) {
        sws_freeContext(m_swsCtx);
        m_swsCtx = nullptr;
    }
    m_swsSrcW = m_swsSrcH = m_swsDstW = m_swsDstH = 0;
    m_swsPixFmt = -1;
    if (m_swrCtx != nullptr) {
        swr_free(&m_swrCtx);
    }
    if (m_videoCodecCtx != nullptr) {
        avcodec_free_context(&m_videoCodecCtx);
    }
    if (m_audioCodecCtx != nullptr) {
        avcodec_free_context(&m_audioCodecCtx);
    }
    if (m_formatCtx != nullptr) {
        avformat_close_input(&m_formatCtx);
    }
    m_videoStreamIndex = -1;
    m_audioStreamIndex = -1;
    m_bgraBuffer.clear();
    m_bgraBuffer.shrink_to_fit();
    m_resampledPcm.clear();
    m_resampledPcm.shrink_to_fit();
    m_filePath.clear();
    m_info = MediaInfo{};
    m_positionMs.store(0, std::memory_order_relaxed);
    m_state.store(PlayerState::Stopped, std::memory_order_release);
    m_isOpen.store(false, std::memory_order_release);
}

bool FFmpegPlayerEngine::play() {
    std::lock_guard<std::mutex> lock(m_apiMutex);
    if (!m_isOpen.load(std::memory_order_acquire) || m_formatCtx == nullptr) {
        return false;
    }
    if (m_state.load(std::memory_order_acquire) == PlayerState::Playing) {
        return true;
    }

    stopPlaybackThreadsLocked();
    // 确保暂停态预览 seek 已归还解码器控制权
    {
        std::lock_guard<std::mutex> pk(m_previewSeekMutex);
        m_previewSeekPending = false;
    }
    std::lock_guard<std::mutex> dlk(m_decoderAccessMutex);

    std::int64_t startPosMs = m_positionMs.load(std::memory_order_relaxed);
    if (m_info.durationMs > 0 && startPosMs >= m_info.durationMs - 40) {
        startPosMs = 0;
        m_positionMs.store(0, std::memory_order_relaxed);
    }
    av_seek_frame(m_formatCtx, -1, startPosMs * 1000LL, AVSEEK_FLAG_BACKWARD);
    if (m_videoCodecCtx != nullptr) {
        avcodec_flush_buffers(m_videoCodecCtx);
    }
    if (m_audioCodecCtx != nullptr) {
        avcodec_flush_buffers(m_audioCodecCtx);
    }

    if (m_info.hasAudio && m_waveOut == nullptr) {
        openWaveOut();
    } else {
        resetWaveOut();
    }
    initAudioFilterGraph(m_playbackRate.load(std::memory_order_relaxed));
    m_rateDirty.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> clk(m_clockMutex);
        m_audioClockAnchored = false;
        m_wallAnchorPtsMs = startPosMs;
        m_wallAnchorTickUs = steadyNowUs();
    }

    m_abortPlayback.store(false, std::memory_order_release);
    m_seekRequested.store(false, std::memory_order_release);
    m_videoSkipTargetMs.store(startPosMs, std::memory_order_relaxed);
    m_videoSkipUntilTarget.store(startPosMs > 30, std::memory_order_release);
    m_audioSkipTargetMs.store(startPosMs, std::memory_order_relaxed);
    m_audioSkipUntilTarget.store(startPosMs > 30, std::memory_order_release);
    m_audioEofReached.store(!m_info.hasAudio, std::memory_order_release);
    m_videoEofReached.store(!m_info.hasVideo, std::memory_order_release);
    m_videoQueue.reset();
    m_audioQueue.reset();
    m_serial.fetch_add(1, std::memory_order_acq_rel);

    m_state.store(PlayerState::Playing, std::memory_order_release);
    if (m_info.hasAudio) {
        m_audioThread = std::thread(&FFmpegPlayerEngine::audioThreadLoop, this);
    }
    if (m_info.hasVideo) {
        m_videoThread = std::thread(&FFmpegPlayerEngine::videoThreadLoop, this);
    }
    m_demuxThread = std::thread(&FFmpegPlayerEngine::demuxThreadLoop, this);

    emitState(PlayerState::Playing, startPosMs, false);
    return true;
}

void FFmpegPlayerEngine::pause() {
    std::lock_guard<std::mutex> lock(m_apiMutex);
    if (m_state.load(std::memory_order_acquire) != PlayerState::Playing) {
        return;
    }
    stopPlaybackThreadsLocked();
    resetWaveOut();
    m_state.store(PlayerState::Paused, std::memory_order_release);
    emitState(PlayerState::Paused, m_positionMs.load(std::memory_order_relaxed), false);
}

void FFmpegPlayerEngine::stop() {
    std::lock_guard<std::mutex> lock(m_apiMutex);
    stopPlaybackThreadsLocked();
    closeWaveOut();
    m_positionMs.store(0, std::memory_order_relaxed);
    m_state.store(PlayerState::Stopped, std::memory_order_release);
}

// 全异步非阻塞 Seek：无论播放还是暂停，立刻更新目标并通知后台线程，< 1 ms 返回绝不卡 GUI
bool FFmpegPlayerEngine::seekMs(std::int64_t targetMs) {
    if (!m_isOpen.load(std::memory_order_acquire)) {
        return false;
    }
    const std::int64_t dur = m_info.durationMs;
    const std::int64_t clamped =
        dur > 0 ? std::clamp<std::int64_t>(targetMs, 0, dur) : std::max<std::int64_t>(0, targetMs);
    m_positionMs.store(clamped, std::memory_order_relaxed);

    if (m_state.load(std::memory_order_acquire) == PlayerState::Playing) {
        m_seekTargetMs.store(clamped, std::memory_order_relaxed);
        m_seekRequested.store(true, std::memory_order_release);
        m_videoQueue.clear();
        m_audioQueue.clear();
        m_ctrlCv.notify_all();
        if (m_waveOut != nullptr && m_waveOut->doneEvent != nullptr) {
            ::SetEvent(m_waveOut->doneEvent);
        }
        return true;
    }

    // 暂停/停止态：投递合并到轻量预览 Seek 线程，主线程瞬间返回
    {
        std::lock_guard<std::mutex> lk(m_previewSeekMutex);
        m_previewSeekTargetMs = clamped;
        m_previewSeekPending = true;
    }
    m_previewSeekCv.notify_one();
    return true;
}

void FFmpegPlayerEngine::setVolume(float volume01) {
    m_volume.store(std::clamp(volume01, 0.0f, 1.0f), std::memory_order_relaxed);
}

void FFmpegPlayerEngine::setPlaybackRate(double rate) {
    const double clamped = std::clamp(rate, 0.5, 2.0);
    m_playbackRate.store(clamped, std::memory_order_relaxed);
    m_rateDirty.store(true, std::memory_order_release);
    if (!m_info.hasAudio) {
        std::lock_guard<std::mutex> clk(m_clockMutex);
        m_wallAnchorPtsMs = m_positionMs.load(std::memory_order_relaxed);
        m_wallAnchorTickUs = steadyNowUs();
    }
}

void FFmpegPlayerEngine::previewSeekLoop() {
    while (true) {
        std::int64_t targetMs = 0;
        {
            std::unique_lock<std::mutex> lk(m_previewSeekMutex);
            m_previewSeekCv.wait(lk, [this]() { return m_previewSeekStop || m_previewSeekPending; });
            if (m_previewSeekStop) {
                break;
            }
            targetMs = m_previewSeekTargetMs;
            m_previewSeekPending = false;
        }
        if (m_state.load(std::memory_order_acquire) == PlayerState::Playing) {
            continue;
        }
        std::lock_guard<std::mutex> dlk(m_decoderAccessMutex);
        if (m_formatCtx == nullptr || m_state.load(std::memory_order_acquire) == PlayerState::Playing) {
            continue;
        }
        av_seek_frame(m_formatCtx, -1, targetMs * 1000LL, AVSEEK_FLAG_BACKWARD);
        if (m_videoCodecCtx != nullptr) {
            avcodec_flush_buffers(m_videoCodecCtx);
        }
        if (m_audioCodecCtx != nullptr) {
            avcodec_flush_buffers(m_audioCodecCtx);
        }
        if (m_info.hasVideo) {
            decodeAndDeliverFrameAt(targetMs, true);
        }
        emitState(m_state.load(std::memory_order_acquire), targetMs, false);
    }
}

bool FFmpegPlayerEngine::convertAndEmitVideoFrame(AVFrame* frame, std::int64_t ptsMs, std::uint64_t expectedSerial) {
    if (frame == nullptr || frame->width <= 0 || frame->height <= 0) {
        return false;
    }
    const int srcW = frame->width;
    const int srcH = frame->height;
    int dstW = srcW;
    int dstH = srcH;
    computeScaledDimensions(srcW, srcH, m_maxOutWidth.load(std::memory_order_relaxed),
                            m_maxOutHeight.load(std::memory_order_relaxed), dstW, dstH);
    const int pixFmt = frame->format;

    if (m_swsCtx == nullptr || m_swsSrcW != srcW || m_swsSrcH != srcH || m_swsDstW != dstW || m_swsDstH != dstH ||
        m_swsPixFmt != pixFmt) {
        if (m_swsCtx != nullptr) {
            sws_freeContext(m_swsCtx);
        }
        m_swsCtx = sws_getContext(srcW, srcH, static_cast<AVPixelFormat>(pixFmt), dstW, dstH, AV_PIX_FMT_BGRA,
                                  SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (m_swsCtx == nullptr) {
            return false;
        }
        m_swsSrcW = srcW;
        m_swsSrcH = srcH;
        m_swsDstW = dstW;
        m_swsDstH = dstH;
        m_swsPixFmt = pixFmt;
    }

    const int stride = dstW * 4;
    const std::size_t requiredBytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(dstH);
    if (m_bgraBuffer.size() != requiredBytes) {
        m_bgraBuffer.resize(requiredBytes);
    }
    std::uint8_t* dstData[4] = {m_bgraBuffer.data(), nullptr, nullptr, nullptr};
    int dstLinesize[4] = {stride, 0, 0, 0};
    sws_scale(m_swsCtx, frame->data, frame->linesize, 0, srcH, dstData, dstLinesize);

    if (expectedSerial != 0 && expectedSerial != m_serial.load(std::memory_order_acquire)) {
        return false;
    }

    VideoFrameCallback cb;
    {
        std::lock_guard<std::mutex> lk(m_callbackMutex);
        cb = m_videoCallback;
    }
    if (cb) {
        m_lastVideoSerial.store(expectedSerial, std::memory_order_release);
        cb(m_bgraBuffer.data(), dstW, dstH, stride, ptsMs);
    }
    return true;
}

bool FFmpegPlayerEngine::decodeAndDeliverFrameAt(std::int64_t targetMs, bool exactSearch) {
    if (m_formatCtx == nullptr || m_videoCodecCtx == nullptr || m_videoStreamIndex < 0) {
        return false;
    }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (pkt == nullptr || frame == nullptr) {
        av_packet_free(&pkt);
        av_frame_free(&frame);
        return false;
    }

    bool delivered = false;
    int decodedCount = 0;
    constexpr int kMaxSeekDecodeFrames = 180;
    const AVRational tb = m_formatCtx->streams[m_videoStreamIndex]->time_base;

    while (decodedCount < kMaxSeekDecodeFrames && av_read_frame(m_formatCtx, pkt) >= 0) {
        if (pkt->stream_index != m_videoStreamIndex) {
            av_packet_unref(pkt);
            continue;
        }
        if (avcodec_send_packet(m_videoCodecCtx, pkt) >= 0) {
            while (avcodec_receive_frame(m_videoCodecCtx, frame) >= 0) {
                ++decodedCount;
                const std::int64_t rawPts =
                    (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : frame->pts;
                const std::int64_t ptsMs = streamPtsToMs(rawPts, tb);
                if (!exactSearch || ptsMs >= targetMs - 20) {
                    delivered = convertAndEmitVideoFrame(frame, ptsMs);
                    av_frame_unref(frame);
                    break;
                }
                av_frame_unref(frame);
            }
        }
        av_packet_unref(pkt);
        if (delivered) {
            break;
        }
    }

    if (!delivered && exactSearch) {
        avcodec_send_packet(m_videoCodecCtx, nullptr);
        while (avcodec_receive_frame(m_videoCodecCtx, frame) >= 0) {
            const std::int64_t rawPts =
                (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : frame->pts;
            delivered = convertAndEmitVideoFrame(frame, streamPtsToMs(rawPts, tb));
            av_frame_unref(frame);
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&frame);
    return delivered;
}

bool FFmpegPlayerEngine::processDecodedAudioFrame(AVFrame* frame, std::uint64_t itemSerial) {
    if (frame == nullptr || m_swrCtx == nullptr || m_audioStreamIndex < 0) {
        return false;
    }
    if (itemSerial != m_serial.load(std::memory_order_acquire) ||
        m_abortPlayback.load(std::memory_order_acquire) ||
        m_seekRequested.load(std::memory_order_acquire)) {
        return true;
    }
    const AVRational tb = m_formatCtx->streams[m_audioStreamIndex]->time_base;
    const std::int64_t rawPts =
        (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : frame->pts;
    const std::int64_t framePtsMs = streamPtsToMs(rawPts, tb);

    // 根治 Seek 后音频从前置关键帧旧位置抢播与误锚定主时钟：丢弃目标点之前的旧音频帧
    if (m_audioSkipUntilTarget.load(std::memory_order_acquire)) {
        const std::int64_t targetMs = m_audioSkipTargetMs.load(std::memory_order_relaxed);
        if (framePtsMs < targetMs - 20) {
            return true;
        }
        m_audioSkipUntilTarget.store(false, std::memory_order_release);
    }

    const int maxOutFrames =
        static_cast<int>(av_rescale_rnd(swr_get_delay(m_swrCtx, m_audioCodecCtx->sample_rate) + frame->nb_samples,
                                        kOutSampleRate, m_audioCodecCtx->sample_rate, AV_ROUND_UP));
    if (maxOutFrames <= 0) {
        return true;
    }
    m_resampledPcm.resize(static_cast<std::size_t>(maxOutFrames) * static_cast<std::size_t>(kOutChannels));
    std::uint8_t* outPtrs[1] = {reinterpret_cast<std::uint8_t*>(m_resampledPcm.data())};
    const int convertedFrames =
        swr_convert(m_swrCtx, outPtrs, maxOutFrames, const_cast<const std::uint8_t**>(frame->extended_data),
                    frame->nb_samples);
    if (convertedFrames <= 0) {
        return true;
    }

    if (m_rateDirty.exchange(false, std::memory_order_acq_rel)) {
        const std::int64_t currentMs = currentMasterClockMs();
        resetWaveOut();
        initAudioFilterGraph(m_playbackRate.load(std::memory_order_relaxed));
        std::lock_guard<std::mutex> clk(m_clockMutex);
        m_wallAnchorPtsMs = currentMs;
        m_wallAnchorTickUs = steadyNowUs();
    }

    const auto notifyAudioPts = [this, itemSerial](std::int64_t pts) {
        AudioFramePtsCallback cb;
        {
            std::lock_guard<std::mutex> lk(m_callbackMutex);
            cb = m_audioPtsCallback;
        }
        if (cb) {
            m_lastAudioSerial.store(itemSerial, std::memory_order_release);
            cb(pts);
        }
    };

    if (m_filterGraph == nullptr || m_filterSrcCtx == nullptr || m_filterSinkCtx == nullptr) {
        writeWaveOutSamples(m_resampledPcm.data(), convertedFrames, framePtsMs, itemSerial);
        if (itemSerial == m_serial.load(std::memory_order_acquire)) {
            notifyAudioPts(framePtsMs);
        }
        if (!m_info.hasVideo) {
            m_positionMs.store(framePtsMs, std::memory_order_relaxed);
        }
        return true;
    }

    AVFrame* inFilt = av_frame_alloc();
    AVFrame* outFilt = av_frame_alloc();
    if (inFilt == nullptr || outFilt == nullptr) {
        av_frame_free(&inFilt);
        av_frame_free(&outFilt);
        return false;
    }
    inFilt->format = AV_SAMPLE_FMT_S16;
    inFilt->sample_rate = kOutSampleRate;
    inFilt->nb_samples = convertedFrames;
    av_channel_layout_default(&inFilt->ch_layout, kOutChannels);
    inFilt->pts = av_rescale_q(framePtsMs, AVRational{1, 1000}, AVRational{1, kOutSampleRate});
    if (av_frame_get_buffer(inFilt, 0) >= 0) {
        std::memcpy(inFilt->data[0], m_resampledPcm.data(),
                    static_cast<std::size_t>(convertedFrames) * static_cast<std::size_t>(kOutChannels) *
                        sizeof(std::int16_t));
        if (av_buffersrc_add_frame_flags(m_filterSrcCtx, inFilt, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0) {
            bool notified = false;
            while (av_buffersink_get_frame(m_filterSinkCtx, outFilt) >= 0) {
                const auto* pcm = reinterpret_cast<const std::int16_t*>(outFilt->data[0]);
                writeWaveOutSamples(pcm, outFilt->nb_samples, framePtsMs, itemSerial);
                if (!notified && itemSerial == m_serial.load(std::memory_order_acquire)) {
                    notifyAudioPts(framePtsMs);
                    notified = true;
                }
                av_frame_unref(outFilt);
            }
        }
    }
    av_frame_free(&inFilt);
    av_frame_free(&outFilt);
    if (!m_info.hasVideo) {
        m_positionMs.store(framePtsMs, std::memory_order_relaxed);
    }
    return true;
}

void FFmpegPlayerEngine::demuxThreadLoop() {
    bool eofPushed = false;
    while (!m_abortPlayback.load(std::memory_order_acquire)) {
        if (m_seekRequested.exchange(false, std::memory_order_acq_rel)) {
            const std::int64_t target = m_seekTargetMs.load(std::memory_order_relaxed);
            const std::uint64_t nextSerial = m_serial.fetch_add(1, std::memory_order_acq_rel) + 1;
            av_seek_frame(m_formatCtx, -1, target * 1000LL, AVSEEK_FLAG_BACKWARD);
            m_videoSkipTargetMs.store(target, std::memory_order_release);
            m_audioSkipTargetMs.store(target, std::memory_order_release);
            {
                std::lock_guard<std::mutex> clk(m_clockMutex);
                m_audioClockAnchored = false;
                m_wallAnchorPtsMs = target;
                m_wallAnchorTickUs = steadyNowUs();
            }
            if (m_info.hasVideo) {
                m_videoQueue.pushFlush(nextSerial);
            }
            if (m_info.hasAudio) {
                m_audioQueue.pushFlush(nextSerial);
            }
            if (m_waveOut != nullptr && m_waveOut->doneEvent != nullptr) {
                ::SetEvent(m_waveOut->doneEvent);
            }
            eofPushed = false;
            m_ctrlCv.notify_all();
            continue;
        }

        if (eofPushed) {
            std::unique_lock<std::mutex> lk(m_ctrlMutex);
            m_ctrlCv.wait_for(lk, std::chrono::milliseconds(25), [this]() {
                return m_abortPlayback.load(std::memory_order_acquire) ||
                       m_seekRequested.load(std::memory_order_acquire) ||
                       (m_audioEofReached.load(std::memory_order_acquire) &&
                        m_videoEofReached.load(std::memory_order_acquire));
            });
            if (m_audioEofReached.load(std::memory_order_acquire) &&
                m_videoEofReached.load(std::memory_order_acquire) &&
                !m_seekRequested.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        AVPacket* pkt = av_packet_alloc();
        if (pkt == nullptr) {
            break;
        }
        const int readRes = av_read_frame(m_formatCtx, pkt);
        if (readRes < 0) {
            av_packet_free(&pkt);
            const std::uint64_t curSerial = m_serial.load(std::memory_order_acquire);
            if (m_info.hasVideo) {
                m_videoQueue.pushEof(curSerial);
            }
            if (m_info.hasAudio) {
                m_audioQueue.pushEof(curSerial);
            }
            eofPushed = true;
            continue;
        }

        const std::uint64_t curSerial = m_serial.load(std::memory_order_acquire);
        if (pkt->stream_index == m_videoStreamIndex && m_info.hasVideo) {
            m_videoQueue.pushPacket(pkt, curSerial);
        } else if (pkt->stream_index == m_audioStreamIndex && m_info.hasAudio) {
            m_audioQueue.pushPacket(pkt, curSerial);
        } else {
            av_packet_free(&pkt);
        }
    }

    if (!m_abortPlayback.load(std::memory_order_acquire) && m_audioEofReached.load(std::memory_order_acquire) &&
        m_videoEofReached.load(std::memory_order_acquire)) {
        const std::int64_t finalPos = m_info.durationMs > 0 ? m_info.durationMs : m_positionMs.load();
        m_positionMs.store(finalPos, std::memory_order_relaxed);
        m_state.store(PlayerState::Stopped, std::memory_order_release);
        emitState(PlayerState::Stopped, finalPos, true);
    }
}

void FFmpegPlayerEngine::audioThreadLoop() {
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) {
        m_audioEofReached.store(true, std::memory_order_release);
        return;
    }
    std::int64_t lastUiEmitUs = steadyNowUs();

    while (!m_abortPlayback.load(std::memory_order_acquire)) {
        QueuedPacket item;
        if (!m_audioQueue.pop(item)) {
            break;
        }
        if (item.isFlush) {
            avcodec_flush_buffers(m_audioCodecCtx);
            resetWaveOut();
            initAudioFilterGraph(m_playbackRate.load(std::memory_order_relaxed));
            m_rateDirty.store(false, std::memory_order_release);
            m_audioEofReached.store(false, std::memory_order_release);
            m_audioSkipUntilTarget.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> clk(m_clockMutex);
                m_audioClockAnchored = false;
                m_wallAnchorPtsMs = m_audioSkipTargetMs.load(std::memory_order_acquire);
                m_wallAnchorTickUs = steadyNowUs();
            }
            continue;
        }
        if (item.serial != m_serial.load(std::memory_order_acquire)) {
            if (item.pkt != nullptr) {
                av_packet_free(&item.pkt);
            }
            continue;
        }
        if (item.isEof) {
            avcodec_send_packet(m_audioCodecCtx, nullptr);
            while (avcodec_receive_frame(m_audioCodecCtx, frame) >= 0) {
                processDecodedAudioFrame(frame, item.serial);
                av_frame_unref(frame);
            }
            // 等待残余 waveOut 缓冲播完（最多 250ms，可随时被 seek/stop 打断）
            if (m_waveOut != nullptr && m_waveOut->handle != nullptr) {
                for (int i = 0; i < 12; ++i) {
                    if (m_abortPlayback.load(std::memory_order_acquire) ||
                        m_seekRequested.load(std::memory_order_acquire)) {
                        break;
                    }
                    bool anyInFlight = false;
                    for (const auto& blk : m_waveOut->blocks) {
                        if (blk.inFlight && (blk.header.dwFlags & WHDR_DONE) == 0) {
                            anyInFlight = true;
                            break;
                        }
                    }
                    if (!anyInFlight) {
                        break;
                    }
                    ::WaitForSingleObject(m_waveOut->doneEvent, 20);
                }
            }
            m_audioEofReached.store(true, std::memory_order_release);
            m_ctrlCv.notify_all();
            continue;
        }

        if (avcodec_send_packet(m_audioCodecCtx, item.pkt) >= 0) {
            while (avcodec_receive_frame(m_audioCodecCtx, frame) >= 0) {
                if (m_abortPlayback.load(std::memory_order_acquire) ||
                    item.serial != m_serial.load(std::memory_order_acquire)) {
                    av_frame_unref(frame);
                    break;
                }
                processDecodedAudioFrame(frame, item.serial);
                av_frame_unref(frame);
            }
        }
        av_packet_free(&item.pkt);

        if (!m_info.hasVideo) {
            if (m_waveOut == nullptr) {
                const std::int64_t pos = m_positionMs.load(std::memory_order_relaxed);
                const std::int64_t diff = pos - currentMasterClockMs();
                if (diff > 5) {
                    std::unique_lock<std::mutex> lk(m_ctrlMutex);
                    m_ctrlCv.wait_for(lk, std::chrono::milliseconds(std::min<std::int64_t>(diff, 40)), [this]() {
                        return m_abortPlayback.load(std::memory_order_acquire) ||
                               m_seekRequested.load(std::memory_order_acquire);
                    });
                }
            }
            const std::int64_t nowUs = steadyNowUs();
            if (nowUs - lastUiEmitUs >= 80000) {
                lastUiEmitUs = nowUs;
                emitState(PlayerState::Playing, m_positionMs.load(std::memory_order_relaxed), false);
            }
        }
    }
    av_frame_free(&frame);
}

void FFmpegPlayerEngine::videoThreadLoop() {
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) {
        m_videoEofReached.store(true, std::memory_order_release);
        return;
    }
    const AVRational tb = m_formatCtx->streams[m_videoStreamIndex]->time_base;
    std::int64_t lastUiEmitUs = steadyNowUs();

    const auto presentVideoFrame = [&](AVFrame* vf, std::uint64_t itemSerial) {
        if (itemSerial != m_serial.load(std::memory_order_acquire)) {
            return;
        }
        const std::int64_t rawPts =
            (vf->best_effort_timestamp != AV_NOPTS_VALUE) ? vf->best_effort_timestamp : vf->pts;
        const std::int64_t ptsMs = streamPtsToMs(rawPts, tb);

        bool firstPostSeekFrame = false;
        if (m_videoSkipUntilTarget.load(std::memory_order_acquire)) {
            if (ptsMs < m_videoSkipTargetMs.load(std::memory_order_relaxed) - 25) {
                return;  // Seek 后的前置关键帧到目标点之间快速跳过
            }
            m_videoSkipUntilTarget.store(false, std::memory_order_release);
            firstPostSeekFrame = true;
            std::lock_guard<std::mutex> clk(m_clockMutex);
            if (!m_audioClockAnchored) {
                m_wallAnchorPtsMs = ptsMs;
                m_wallAnchorTickUs = steadyNowUs();
            }
        }

        const std::int64_t clockMs = currentMasterClockMs();
        const std::int64_t delayMs = firstPostSeekFrame ? 0 : (ptsMs - clockMs);
        const double rate = std::clamp(m_playbackRate.load(std::memory_order_relaxed), 0.5, 2.0);

        if (delayMs > 3) {
            const std::int64_t sleepMs =
                std::clamp<std::int64_t>(static_cast<std::int64_t>(static_cast<double>(delayMs) / rate), 1, 100);
            std::unique_lock<std::mutex> lk(m_ctrlMutex);
            m_ctrlCv.wait_for(lk, std::chrono::milliseconds(sleepMs), [this, itemSerial]() {
                return m_abortPlayback.load(std::memory_order_acquire) ||
                       m_seekRequested.load(std::memory_order_acquire) ||
                       m_serial.load(std::memory_order_acquire) != itemSerial;
            });
            if (m_abortPlayback.load(std::memory_order_acquire) ||
                m_serial.load(std::memory_order_acquire) != itemSerial) {
                return;
            }
        }

        // 落后超过 80ms 时跳过 sws_scale 追帧，杜绝卡顿雪崩
        if (delayMs >= -80) {
            convertAndEmitVideoFrame(vf, ptsMs, itemSerial);
        }
        if (itemSerial == m_serial.load(std::memory_order_acquire)) {
            m_positionMs.store(ptsMs, std::memory_order_relaxed);
            const std::int64_t nowUs = steadyNowUs();
            if (nowUs - lastUiEmitUs >= 80000) {
                lastUiEmitUs = nowUs;
                emitState(PlayerState::Playing, ptsMs, false);
            }
        }
    };

    while (!m_abortPlayback.load(std::memory_order_acquire)) {
        QueuedPacket item;
        if (!m_videoQueue.pop(item)) {
            break;
        }
        if (item.isFlush) {
            avcodec_flush_buffers(m_videoCodecCtx);
            m_videoSkipUntilTarget.store(true, std::memory_order_release);
            m_videoEofReached.store(false, std::memory_order_release);
            continue;
        }
        if (item.serial != m_serial.load(std::memory_order_acquire)) {
            if (item.pkt != nullptr) {
                av_packet_free(&item.pkt);
            }
            continue;
        }
        if (item.isEof) {
            avcodec_send_packet(m_videoCodecCtx, nullptr);
            while (avcodec_receive_frame(m_videoCodecCtx, frame) >= 0) {
                presentVideoFrame(frame, item.serial);
                av_frame_unref(frame);
            }
            m_videoEofReached.store(true, std::memory_order_release);
            m_ctrlCv.notify_all();
            continue;
        }

        if (avcodec_send_packet(m_videoCodecCtx, item.pkt) >= 0) {
            while (avcodec_receive_frame(m_videoCodecCtx, frame) >= 0) {
                if (m_abortPlayback.load(std::memory_order_acquire) ||
                    item.serial != m_serial.load(std::memory_order_acquire)) {
                    av_frame_unref(frame);
                    break;
                }
                presentVideoFrame(frame, item.serial);
                av_frame_unref(frame);
            }
        }
        av_packet_free(&item.pkt);
    }
    av_frame_free(&frame);
}

bool FFmpegPlayerEngine::extractFilmstripThumbnails(const std::wstring& filePath, int count, int thumbMaxW,
                                                    int thumbMaxH, std::vector<FilmstripThumbnail>& outThumbs,
                                                    const std::atomic<bool>& cancelFlag) {
    outThumbs.clear();
    if (count <= 0 || thumbMaxW <= 0 || thumbMaxH <= 0 || cancelFlag.load(std::memory_order_acquire)) {
        return false;
    }

    std::string err;
    AVFormatContext* fmt = openSafeMediaContainer(filePath, err);
    if (fmt == nullptr) {
        return false;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    AVStream* vs = fmt->streams[vIdx];
    const AVCodec* dec = avcodec_find_decoder(vs->codecpar->codec_id);
    AVCodecContext* decCtx = dec != nullptr ? avcodec_alloc_context3(dec) : nullptr;
    if (dec == nullptr || decCtx == nullptr || avcodec_parameters_to_context(decCtx, vs->codecpar) < 0 ||
        avcodec_open2(decCtx, dec, nullptr) < 0) {
        if (decCtx != nullptr) {
            avcodec_free_context(&decCtx);
        }
        avformat_close_input(&fmt);
        return false;
    }

    std::int64_t durationMs = 0;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        durationMs = fmt->duration / 1000;
    } else if (vs->duration != AV_NOPTS_VALUE && vs->duration > 0) {
        durationMs = streamPtsToMs(vs->duration, vs->time_base);
    }

    int dstW = 0;
    int dstH = 0;
    computeScaledDimensions(decCtx->width, decCtx->height, thumbMaxW, thumbMaxH, dstW, dstH);
    SwsContext* sws = nullptr;
    int swsFmt = -1;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    const int safeCount = std::clamp(count, 1, 32);
    for (int i = 0; i < safeCount; ++i) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            break;
        }
        const std::int64_t targetMs =
            (safeCount == 1 || durationMs <= 0)
                ? 0
                : (durationMs * static_cast<std::int64_t>(i)) / static_cast<std::int64_t>(safeCount);
        const std::int64_t seekTs = av_rescale_q(targetMs * 1000LL, AVRational{1, AV_TIME_BASE}, vs->time_base);
        av_seek_frame(fmt, vIdx, seekTs, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(decCtx);

        bool gotFrame = false;
        int packetsTried = 0;
        while (!gotFrame && packetsTried < 40 && !cancelFlag.load(std::memory_order_acquire) &&
               av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vIdx) {
                ++packetsTried;
                if (avcodec_send_packet(decCtx, pkt) >= 0) {
                    if (avcodec_receive_frame(decCtx, frame) >= 0) {
                        if (sws == nullptr || swsFmt != frame->format) {
                            if (sws != nullptr) {
                                sws_freeContext(sws);
                            }
                            sws = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                                 dstW, dstH, AV_PIX_FMT_BGRA, SWS_FAST_BILINEAR, nullptr, nullptr,
                                                 nullptr);
                            swsFmt = frame->format;
                        }
                        if (sws != nullptr && dstW > 0 && dstH > 0) {
                            FilmstripThumbnail thumb;
                            const std::int64_t rawPts = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                                            ? frame->best_effort_timestamp
                                                            : frame->pts;
                            thumb.ptsMs = streamPtsToMs(rawPts, vs->time_base);
                            thumb.width = dstW;
                            thumb.height = dstH;
                            const int stride = dstW * 4;
                            thumb.bgra.resize(static_cast<std::size_t>(stride) * static_cast<std::size_t>(dstH));
                            std::uint8_t* dstData[4] = {thumb.bgra.data(), nullptr, nullptr, nullptr};
                            int dstLines[4] = {stride, 0, 0, 0};
                            sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dstData, dstLines);
                            outThumbs.push_back(std::move(thumb));
                            gotFrame = true;
                        }
                        av_frame_unref(frame);
                    }
                }
            }
            av_packet_unref(pkt);
        }
    }

    if (sws != nullptr) {
        sws_freeContext(sws);
    }
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&decCtx);
    avformat_close_input(&fmt);
    return !outThumbs.empty() && !cancelFlag.load(std::memory_order_acquire);
}

}  // namespace wpsrecorder::core
