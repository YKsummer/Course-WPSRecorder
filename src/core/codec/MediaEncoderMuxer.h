#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "common/CoreTypes.h"

struct AVCodec;
struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct AVStream;
struct AVAudioFifo;
struct SwrContext;
struct SwsContext;

namespace wpsrecorder::core {

enum class VideoEncoderPreference {
    Auto = 0,          // 自动优选：NVENC -> QSV -> AMF -> libx264
    HardwareNvenc = 1, // NVIDIA NVENC（h264_nvenc）
    HardwareQsv = 2,   // Intel QuickSync（h264_qsv）
    HardwareAmf = 3,   // AMD AMF（h264_amf）
    SoftwareX264 = 4,  // CPU 软件编码（libx264）
};

struct EncoderConfig {
    ContainerFormat container = ContainerFormat::Mp4;
    std::wstring outputPath;
    int width = 1920;
    int height = 1080;
    int fps = 30;
    int videoBitrate = 0;  // 0 = 编码器自动档（libx264 走 CRF 23，mpeg4 自动 6Mbps）；>0 显式指定目标码率（bps）
    bool hasVideo = true;
    bool hasAudio = true;
    int audioSampleRate = 48000;
    int audioChannels = 2;
    int audioBitrate = 128000;
    // 1~2 路独立 AAC 音轨：a:0 系统声 / a:1 麦克风；FLV/WAV/AVI 自动回退单轨并记 WARN
    int audioTrackCount = 1;
    std::array<std::string, 2> audioTrackTitles = {"System Audio", "Microphone"};
    VideoEncoderPreference encoderPreference = VideoEncoderPreference::Auto;
};

// 多格式编码封装器：硬编探测降级、fragmented MP4 防断电、正常停止 +faststart 零拷贝重封装
class MediaEncoderMuxer {
public:
    MediaEncoderMuxer();
    ~MediaEncoderMuxer();

    MediaEncoderMuxer(const MediaEncoderMuxer&) = delete;
    MediaEncoderMuxer& operator=(const MediaEncoderMuxer&) = delete;

    bool open(const EncoderConfig& config);
    bool writeVideoFrame(const VideoFrame& frame);  // 必须是 YUV420P 且尺寸与配置一致
    // 单轨兼容入口（等价 trackIndex=0）；双轨模式下 0=系统声，1=麦克风
    bool writeAudioChunk(const AudioChunk& chunk);
    bool writeAudioChunk(const AudioChunk& chunk, int trackIndex);
    bool finalize();
    void abort();

    // TDR/采集源复位分段续录的无损拼接：按每路流累计 PTS/DTS 偏移做流拷贝（零重编码），
    // 产出带 faststart 的最终文件；成功后由调用方删除临时分段。
    static bool concatSegmentsLossless(const std::vector<std::wstring>& segmentPaths,
                                       const std::wstring& outputPath, std::string* error);

    bool isOpen() const { return m_open; }
    const std::string& lastError() const { return m_lastError; }
    const std::string& activeVideoEncoderName() const { return m_videoEncoderName; }
    std::int64_t activeVideoBitrate() const { return m_activeVideoBitrate; }
    const std::wstring& outputPath() const { return m_config.outputPath; }
    ContainerFormat container() const { return m_config.container; }

private:
    // 单路音频轨的全部封装状态：a:0 / a:1 各自独立 FIFO、重采样器与 PTS
    struct AudioTrackState {
        AVStream* stream = nullptr;
        AVCodecContext* codecContext = nullptr;
        AVFrame* frame = nullptr;
        AVAudioFifo* fifo = nullptr;
        SwrContext* swrContext = nullptr;
        std::uint8_t** swrBuffer = nullptr;
        int swrBufferSamples = 0;
        std::int64_t samplePts = 0;
    };

    bool addVideoStream();
    bool addAudioTrack(int index);
    // 真实试探打开指定编码器（avcodec_open2 成功才返回 true），并按编码器能力选定输入像素格式
    bool openVideoEncoder(const char* encoderName, AVCodecContext*& codecContext, int& pixelFormat);
    bool writeVideoPacketLoop();
    bool writeAudioPacketLoop(AudioTrackState& track);
    bool drainAudioFifo(AudioTrackState& track, bool flushing);
    bool writeAudioChunkForTrack(const AudioChunk& chunk, int trackIndex);
    bool writePacket(AVPacket* packet, AVStream* stream, AVCodecContext* codecContext);
    bool remuxWithFaststart();
    void teardown();
    void setError(const char* message, int errorCode = 0);

    EncoderConfig m_config;
    std::string m_formatName;
    std::string m_videoEncoderName;
    std::int64_t m_activeVideoBitrate = 0;
    std::string m_lastError;

    AVFormatContext* m_formatContext = nullptr;
    AVCodecContext* m_videoCodecContext = nullptr;
    std::array<AudioTrackState, 2> m_audioTracks;
    int m_activeAudioTracks = 0;
    AVStream* m_videoStream = nullptr;
    AVFrame* m_videoFrame = nullptr;
    AVPacket* m_packet = nullptr;
    // 视频编码器实际接受的输入像素格式（AV_PIX_FMT_*）；YUV420P 直接拷贝，NV12 等经 sws 转换
    int m_videoPixelFormat = 0;
    SwsContext* m_videoScaler = nullptr;

    int m_audioFrameSize = 1024;
    int m_videoFrameIndex = 0;
    bool m_open = false;
};

}  // namespace wpsrecorder::core
