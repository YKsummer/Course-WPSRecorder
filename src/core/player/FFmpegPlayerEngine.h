#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AVCodecContext;
struct AVFilterContext;
struct AVFilterGraph;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;
struct SwsContext;

namespace wpsrecorder::core {

struct MediaInfo {
    std::int64_t durationMs = 0;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    bool hasVideo = false;
    bool hasAudio = false;
    std::string videoCodec;
    std::string audioCodec;
    int sampleRate = 0;
    int channels = 0;
};

struct FilmstripThumbnail {
    std::int64_t ptsMs = 0;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bgra;
};

enum class PlayerState {
    Stopped = 0,
    Playing = 1,
    Paused = 2,
};

// 自研全格式多线程播放器引擎（纯 C++17 / Win32 waveOut，零 Qt、零 QtMultimedia）：
// - 解复用 / 音频 / 视频三线程解耦 + 有界包队列 + serial 世代号，彻底消除音频阻塞视频；
// - 动态目标输出分辨率上限（默认 1280×720，全屏可切 1920×1080）+ SWS_FAST_BILINEAR；
// - 全异步非阻塞 seekMs()（< 1 ms 返回，拖动丝滑零卡顿）；
// - 支持后台关键帧缩略图胶片轨抽取（extractFilmstripThumbnails）；
// - 强制 protocol_whitelist="file"、format_whitelist、probesize<=10MB 及分辨率/声道安全门禁。
class FFmpegPlayerEngine {
public:
    using VideoFrameCallback =
        std::function<void(const std::uint8_t* bgra, int width, int height, int stride, std::int64_t ptsMs)>;
    using StateCallback = std::function<void(PlayerState state, std::int64_t positionMs, bool reachedEnd)>;
    using AudioFramePtsCallback = std::function<void(std::int64_t ptsMs)>;

    FFmpegPlayerEngine();
    ~FFmpegPlayerEngine();

    FFmpegPlayerEngine(const FFmpegPlayerEngine&) = delete;
    FFmpegPlayerEngine& operator=(const FFmpegPlayerEngine&) = delete;

    bool open(const std::wstring& filePath, std::string* errorOut = nullptr);
    void close();

    bool play();
    void pause();
    void stop();
    // 全异步非阻塞跳转：绝不在调用线程等待解码完成，拖动进度条丝滑零阻塞
    bool seekMs(std::int64_t targetMs);

    // 动态限制视频帧回调最大输出宽高（避免 2K/4K 源每帧软拷贝 14.7MB；不放大源画面）
    void setMaxVideoOutputSize(int maxWidth, int maxHeight);

    void setVolume(float volume01);
    float volume() const { return m_volume.load(std::memory_order_relaxed); }

    void setPlaybackRate(double rate);
    double playbackRate() const { return m_playbackRate.load(std::memory_order_relaxed); }

    std::int64_t currentPositionMs() const { return m_positionMs.load(std::memory_order_relaxed); }
    std::uint64_t playbackSerial() const { return m_serial.load(std::memory_order_acquire); }
    std::uint64_t lastVideoFrameSerial() const { return m_lastVideoSerial.load(std::memory_order_acquire); }
    std::uint64_t lastAudioFrameSerial() const { return m_lastAudioSerial.load(std::memory_order_acquire); }
    MediaInfo mediaInfo() const;
    PlayerState state() const { return m_state.load(std::memory_order_acquire); }
    bool isOpen() const { return m_isOpen.load(std::memory_order_acquire); }
    std::string lastError() const;

    void setVideoFrameCallback(VideoFrameCallback callback);
    void setStateCallback(StateCallback callback);
    void setAudioFramePtsCallback(AudioFramePtsCallback callback);

    // 独立只读后台抽帧：等距抽取 count 张关键帧缩略图（含安全白名单与 8K 门禁），支持 cancelFlag 随时中止
    static bool extractFilmstripThumbnails(const std::wstring& filePath, int count, int thumbMaxW, int thumbMaxH,
                                           std::vector<FilmstripThumbnail>& outThumbs,
                                           const std::atomic<bool>& cancelFlag);

private:
    struct WaveOutContext;

    struct QueuedPacket {
        AVPacket* pkt = nullptr;
        std::uint64_t serial = 0;
        bool isFlush = false;
        bool isEof = false;
    };

    class BoundedPacketQueue {
    public:
        explicit BoundedPacketQueue(std::size_t capacity);
        ~BoundedPacketQueue();

        void reset();
        void abort();
        void clear();
        bool pushPacket(AVPacket* pkt, std::uint64_t serial);
        void pushFlush(std::uint64_t serial);
        void pushEof(std::uint64_t serial);
        bool pop(QueuedPacket& out);

    private:
        std::size_t m_capacity = 60;
        std::mutex m_mutex;
        std::condition_variable m_notEmpty;
        std::condition_variable m_notFull;
        std::deque<QueuedPacket> m_queue;
        bool m_aborted = false;
    };

    bool initAudioFilterGraph(double rate);
    void releaseAudioFilterGraph();
    bool openWaveOut();
    void closeWaveOut();
    void resetWaveOut();
    void writeWaveOutSamples(const std::int16_t* interleavedStereo, int numFrames, std::int64_t framePtsMs,
                             std::uint64_t itemSerial);
    std::int64_t currentMasterClockMs() const;

    bool decodeAndDeliverFrameAt(std::int64_t targetMs, bool exactSearch);
    bool convertAndEmitVideoFrame(AVFrame* frame, std::int64_t ptsMs, std::uint64_t expectedSerial = 0);
    bool processDecodedAudioFrame(AVFrame* frame, std::uint64_t itemSerial);

    void demuxThreadLoop();
    void audioThreadLoop();
    void videoThreadLoop();
    void previewSeekLoop();
    void stopPlaybackThreadsLocked();
    void stopPreviewSeekThread();
    void emitState(PlayerState st, std::int64_t posMs, bool reachedEnd);
    void setLastError(const std::string& err);

    mutable std::mutex m_apiMutex;
    mutable std::mutex m_callbackMutex;
    VideoFrameCallback m_videoCallback;
    StateCallback m_stateCallback;
    AudioFramePtsCallback m_audioPtsCallback;

    std::wstring m_filePath;
    MediaInfo m_info;
    std::string m_lastError;
    std::atomic<bool> m_isOpen{false};
    std::atomic<PlayerState> m_state{PlayerState::Stopped};
    std::atomic<std::int64_t> m_positionMs{0};
    std::atomic<float> m_volume{1.0f};
    std::atomic<double> m_playbackRate{1.0};
    std::atomic<bool> m_rateDirty{false};
    std::atomic<int> m_maxOutWidth{1280};
    std::atomic<int> m_maxOutHeight{720};

    AVFormatContext* m_formatCtx = nullptr;
    AVCodecContext* m_videoCodecCtx = nullptr;
    AVCodecContext* m_audioCodecCtx = nullptr;
    SwsContext* m_swsCtx = nullptr;
    SwrContext* m_swrCtx = nullptr;
    AVFilterGraph* m_filterGraph = nullptr;
    AVFilterContext* m_filterSrcCtx = nullptr;
    AVFilterContext* m_filterSinkCtx = nullptr;

    int m_videoStreamIndex = -1;
    int m_audioStreamIndex = -1;
    int m_swsSrcW = 0;
    int m_swsSrcH = 0;
    int m_swsDstW = 0;
    int m_swsDstH = 0;
    int m_swsPixFmt = -1;
    std::vector<std::uint8_t> m_bgraBuffer;
    std::vector<std::int16_t> m_resampledPcm;

    WaveOutContext* m_waveOut = nullptr;
    mutable std::mutex m_clockMutex;
    bool m_audioClockAnchored = false;
    std::int64_t m_audioAnchorPtsMs = 0;
    std::int64_t m_audioPlayedBaseSamples = 0;
    std::int64_t m_wallAnchorPtsMs = 0;
    std::int64_t m_wallAnchorTickUs = 0;

    // 三线程解耦播放通道与世代号同步
    BoundedPacketQueue m_videoQueue{60};
    BoundedPacketQueue m_audioQueue{90};
    std::thread m_demuxThread;
    std::thread m_audioThread;
    std::thread m_videoThread;
    std::atomic<bool> m_abortPlayback{false};
    std::atomic<std::uint64_t> m_serial{1};
    std::atomic<std::uint64_t> m_lastVideoSerial{0};
    std::atomic<std::uint64_t> m_lastAudioSerial{0};
    std::atomic<bool> m_seekRequested{false};
    std::atomic<std::int64_t> m_seekTargetMs{0};
    std::atomic<bool> m_videoSkipUntilTarget{false};
    std::atomic<std::int64_t> m_videoSkipTargetMs{0};
    std::atomic<bool> m_audioSkipUntilTarget{false};
    std::atomic<std::int64_t> m_audioSkipTargetMs{0};
    std::atomic<bool> m_audioEofReached{false};
    std::atomic<bool> m_videoEofReached{false};
    std::mutex m_ctrlMutex;
    std::condition_variable m_ctrlCv;

    // 暂停/停止态非阻塞预览 Seek 专用轻量线程（合并高频拖动，绝不卡主线程）
    std::thread m_previewSeekThread;
    std::mutex m_previewSeekMutex;
    std::condition_variable m_previewSeekCv;
    bool m_previewSeekStop = false;
    bool m_previewSeekPending = false;
    std::int64_t m_previewSeekTargetMs = 0;
    std::mutex m_decoderAccessMutex;  // 保护非播放态预览 seek 与 play/close 的上下文访问
};

}  // namespace wpsrecorder::core
