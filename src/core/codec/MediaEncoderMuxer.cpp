#include "codec/MediaEncoderMuxer.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"
#include "common/SystemProbe.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace wpsrecorder::core {
namespace {

constexpr int kAudioFallbackFrameSize = 1024;

std::string wideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

const char* formatNameFor(ContainerFormat container) {
    switch (container) {
        case ContainerFormat::Mp4:
            return "mp4";
        case ContainerFormat::Mov:
            return "mov";
        case ContainerFormat::Avi:
            return "avi";
        case ContainerFormat::Flv:
            return "flv";
        case ContainerFormat::Wav:
            return "wav";
    }
    return "mp4";
}

bool isMp4Family(ContainerFormat container) {
    return container == ContainerFormat::Mp4 || container == ContainerFormat::Mov;
}

// 按偏好生成候选编码器列表（末尾始终以 libx264 兜底）
std::vector<const char*> buildEncoderCandidates(VideoEncoderPreference preference, bool hardwareAllowed) {
    if (!hardwareAllowed) {
        return {"libx264"};
    }
    switch (preference) {
        case VideoEncoderPreference::HardwareNvenc:
            return {"h264_nvenc", "libx264"};
        case VideoEncoderPreference::HardwareQsv:
            return {"h264_qsv", "libx264"};
        case VideoEncoderPreference::HardwareAmf:
            return {"h264_amf", "libx264"};
        case VideoEncoderPreference::SoftwareX264:
            return {"libx264"};
        case VideoEncoderPreference::Auto:
        default:
            return {"h264_nvenc", "h264_qsv", "h264_amf", "libx264"};
    }
}

const char* preferenceName(VideoEncoderPreference preference) {
    switch (preference) {
        case VideoEncoderPreference::HardwareNvenc:
            return "nvenc";
        case VideoEncoderPreference::HardwareQsv:
            return "qsv";
        case VideoEncoderPreference::HardwareAmf:
            return "amf";
        case VideoEncoderPreference::SoftwareX264:
            return "x264";
        case VideoEncoderPreference::Auto:
        default:
            return "auto";
    }
}

// 针对不同硬编/软编设置低延迟高兼容参数并透传显式码率（0 = 自动档：libx264 走 CRF 23）
void applyEncoderOptions(const char* codecName, AVCodecContext* context, int configuredBitrate) {
    if (context == nullptr || context->priv_data == nullptr) {
        return;
    }
    if (std::strcmp(codecName, "h264_nvenc") == 0) {
        av_opt_set(context->priv_data, "preset", "p4", 0);
        av_opt_set(context->priv_data, "tune", "ll", 0);
        av_opt_set(context->priv_data, "rc", "vbr", 0);
    } else if (std::strcmp(codecName, "h264_qsv") == 0) {
        av_opt_set(context->priv_data, "preset", "veryfast", 0);
    } else if (std::strcmp(codecName, "h264_amf") == 0) {
        av_opt_set(context->priv_data, "usage", "ultralowlatency", 0);
        av_opt_set(context->priv_data, "quality", "speed", 0);
    } else if (std::strcmp(codecName, "libx264") == 0) {
        av_opt_set(context->priv_data, "preset", "veryfast", 0);
        av_opt_set(context->priv_data, "tune", "zerolatency", 0);
        if (configuredBitrate <= 0) {
            av_opt_set(context->priv_data, "crf", "23", 0);
        }
    }

    if (configuredBitrate > 0) {
        const std::int64_t bitrate = static_cast<std::int64_t>(configuredBitrate);
        context->bit_rate = bitrate;
        context->rc_max_rate = bitrate * 3 / 2;
        context->rc_buffer_size = static_cast<int>(std::min<std::int64_t>(bitrate * 2, 100LL * 1000 * 1000));
    } else if (std::strcmp(codecName, "mpeg4") == 0) {
        context->bit_rate = 6000000;
    }
}

// 编码器实际接受的输入像素格式：优先零转换的 YUV420P；仅 QSV 等只收 NV12 的编码器才走 sws 转换
AVPixelFormat chooseEncoderPixelFormat(const AVCodec* codec) {
    const AVPixelFormat* formats = codec != nullptr ? codec->pix_fmts : nullptr;
    if (formats == nullptr) {
        return AV_PIX_FMT_YUV420P;
    }
    bool hasYuv420p = false;
    bool hasNv12 = false;
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_YUV420P) {
            hasYuv420p = true;
        } else if (*format == AV_PIX_FMT_NV12) {
            hasNv12 = true;
        }
    }
    if (hasYuv420p) {
        return AV_PIX_FMT_YUV420P;
    }
    if (hasNv12) {
        return AV_PIX_FMT_NV12;
    }
    return formats[0];
}

std::wstring makeFaststartTempPath(const std::wstring& outputPath) {
    const std::wstring::size_type slash = outputPath.find_last_of(L"\\/");
    const std::wstring directory = (slash == std::wstring::npos) ? std::wstring(L".") : outputPath.substr(0, slash);
    const std::wstring fileName = (slash == std::wstring::npos) ? outputPath : outputPath.substr(slash + 1);
    const std::wstring::size_type dot = fileName.find_last_of(L'.');
    const std::wstring stem = (dot == std::wstring::npos) ? fileName : fileName.substr(0, dot);
    const std::wstring extension = (dot == std::wstring::npos) ? std::wstring(L"mp4") : fileName.substr(dot + 1);

    wchar_t suffix[64] = {};
    swprintf_s(suffix, L".faststart.%lu_%llu", GetCurrentProcessId(),
               static_cast<unsigned long long>(GetTickCount64()));
    return directory + L"\\" + stem + suffix + L"." + extension;
}

}  // namespace

MediaEncoderMuxer::MediaEncoderMuxer() = default;

MediaEncoderMuxer::~MediaEncoderMuxer() {
    abort();
}

void MediaEncoderMuxer::setError(const char* message, int errorCode) {
    m_lastError = message != nullptr ? message : "媒体封装错误";
    if (errorCode < 0) {
        char detail[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(errorCode, detail, sizeof(detail));
        m_lastError += ": ";
        m_lastError += detail;
    }
    common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Error, m_lastError.c_str());
}

bool MediaEncoderMuxer::openVideoEncoder(const char* encoderName, AVCodecContext*& codecContext, int& pixelFormat) {
    const AVCodec* codec = avcodec_find_encoder_by_name(encoderName);
    if (codec == nullptr || codec->type != AVMEDIA_TYPE_VIDEO) {
        return false;
    }
    const AVPixelFormat chosenFormat = chooseEncoderPixelFormat(codec);
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        return false;
    }
    context->width = m_config.width;
    context->height = m_config.height;
    // 时间基锁定毫秒：支持真实墙钟 VFR PTS，丢帧时不会因 1/fps 取整产生重复 PTS
    context->time_base = AVRational{1, 1000};
    context->framerate = AVRational{m_config.fps, 1};
    context->pix_fmt = chosenFormat;
    // 编码色彩链路显式锁死 BT.709（Limited Range），与 SceneCompositor 的 sws 配置严格一致
    context->color_primaries = AVCOL_PRI_BT709;
    context->color_trc = AVCOL_TRC_BT709;
    context->colorspace = AVCOL_SPC_BT709;
    context->color_range = AVCOL_RANGE_MPEG;
    context->gop_size = m_config.fps * 2;  // 每 2 秒一个 IDR
    context->max_b_frames = 0;             // 无 B 帧：DTS == PTS，兼容 FLV 与后续 Smart Cut
    if ((m_formatContext->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    applyEncoderOptions(encoderName, context, m_config.videoBitrate);

    // 真试探：硬编符号存在不代表本机有对应显卡/驱动，必须 avcodec_open2 成功才算可用
    const int result = avcodec_open2(context, codec, nullptr);
    if (result < 0) {
        avcodec_free_context(&context);
        return false;
    }
    codecContext = context;
    pixelFormat = static_cast<int>(chosenFormat);
    m_activeVideoBitrate = context->bit_rate;
    return true;
}

bool MediaEncoderMuxer::addVideoStream() {
    std::string encoderName;
    if (m_config.container == ContainerFormat::Avi) {
        if (!openVideoEncoder("mpeg4", m_videoCodecContext, m_videoPixelFormat)) {
            setError("未找到可用的 AVI 视频编码器（mpeg4）");
            return false;
        }
        encoderName = "mpeg4";
    } else {
        // Win7 无硬件编码器可用（驱动与 API 均不保证），直接走 libx264
        const bool hardwareAllowed = common::SystemProbe::detectOsVersion().isWin81OrGreater;
        const std::vector<const char*> candidates =
            buildEncoderCandidates(m_config.encoderPreference, hardwareAllowed);
        bool opened = false;
        for (const char* candidate : candidates) {
            if (openVideoEncoder(candidate, m_videoCodecContext, m_videoPixelFormat)) {
                encoderName = candidate;
                opened = true;
                break;
            }
            if (std::strcmp(candidate, "libx264") == 0) {
                setError("视频编码器打开失败（libx264 兜底亦失败）");
                return false;
            }
            common::DiagnosticLogger::instance().logf(common::DiagnosticLogger::Level::Warning,
                                                      "硬件编码器 %s 不可用，已自动回退", candidate);
        }
        if (!opened) {
            setError("视频编码器打开失败");
            return false;
        }
        common::DiagnosticLogger::instance().logf(
            common::DiagnosticLogger::Level::Info, "视频编码器已就绪: %s (偏好=%s, %dx%d@%dfps)",
            encoderName.c_str(), preferenceName(m_config.encoderPreference), m_config.width, m_config.height,
            m_config.fps);
    }

    m_videoStream = avformat_new_stream(m_formatContext, nullptr);
    if (m_videoStream == nullptr) {
        setError("视频流创建失败");
        return false;
    }
    m_videoStream->time_base = m_videoCodecContext->time_base;
    if (avcodec_parameters_from_context(m_videoStream->codecpar, m_videoCodecContext) < 0) {
        setError("视频编码参数导出失败");
        return false;
    }
    m_videoStream->codecpar->codec_tag = 0;

    m_videoFrame = av_frame_alloc();
    if (m_videoFrame == nullptr) {
        setError("视频帧对象分配失败");
        return false;
    }
    m_videoEncoderName = encoderName;
    return true;
}

bool MediaEncoderMuxer::addAudioTrack(int index) {
    const AVCodecID codecId =
        (m_config.container == ContainerFormat::Avi || m_config.container == ContainerFormat::Wav)
            ? AV_CODEC_ID_PCM_S16LE
            : AV_CODEC_ID_AAC;
    const AVCodec* codec = avcodec_find_encoder(codecId);
    if (codec == nullptr) {
        setError(codecId == AV_CODEC_ID_AAC ? "未找到 AAC 编码器" : "未找到 PCM 编码器");
        return false;
    }
    AudioTrackState& track = m_audioTracks[static_cast<std::size_t>(index)];
    track.codecContext = avcodec_alloc_context3(codec);
    if (track.codecContext == nullptr) {
        setError("音频编码器上下文分配失败");
        return false;
    }
    AVCodecContext* context = track.codecContext;
    context->sample_rate = m_config.audioSampleRate;
    av_channel_layout_default(&context->ch_layout, m_config.audioChannels);
    context->sample_fmt = (codecId == AV_CODEC_ID_AAC) ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_S16;
    context->time_base = AVRational{1, m_config.audioSampleRate};
    if (codecId == AV_CODEC_ID_AAC) {
        context->bit_rate = m_config.audioBitrate;
    }
    if ((m_formatContext->oformat->flags & AVFMT_GLOBALHEADER) != 0) {
        context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    const int result = avcodec_open2(context, codec, nullptr);
    if (result < 0) {
        setError("音频编码器打开失败", result);
        return false;
    }

    track.stream = avformat_new_stream(m_formatContext, nullptr);
    if (track.stream == nullptr) {
        setError("音频流创建失败");
        return false;
    }
    track.stream->time_base = context->time_base;
    if (avcodec_parameters_from_context(track.stream->codecpar, context) < 0) {
        setError("音频编码参数导出失败");
        return false;
    }
    track.stream->codecpar->codec_tag = 0;
    // 轨道标题元数据：a:0 系统声 / a:1 麦克风（MKV/MOV 可直接显示，MP4 落到 handler_name）
    const char* title = m_config.audioTrackTitles[static_cast<std::size_t>(index)].c_str();
    av_dict_set(&track.stream->metadata, "title", title, 0);
    av_dict_set(&track.stream->metadata, "handler_name", title, 0);

    m_audioFrameSize = context->frame_size > 0 ? context->frame_size : kAudioFallbackFrameSize;
    track.frame = av_frame_alloc();
    if (m_packet == nullptr) {
        m_packet = av_packet_alloc();
    }
    if (track.frame == nullptr || m_packet == nullptr) {
        setError("音频帧/包对象分配失败");
        return false;
    }
    track.fifo = av_audio_fifo_alloc(context->sample_fmt, m_config.audioChannels, 4096);
    if (track.fifo == nullptr) {
        setError("音频 FIFO 分配失败");
        return false;
    }

    AVChannelLayout inputLayout;
    av_channel_layout_default(&inputLayout, m_config.audioChannels);
    AVChannelLayout outputLayout;
    av_channel_layout_copy(&outputLayout, &context->ch_layout);
    const int swrResult =
        swr_alloc_set_opts2(&track.swrContext, &outputLayout, context->sample_fmt, context->sample_rate, &inputLayout,
                            AV_SAMPLE_FMT_FLT, m_config.audioSampleRate, 0, nullptr);
    av_channel_layout_uninit(&inputLayout);
    av_channel_layout_uninit(&outputLayout);
    if (swrResult < 0 || track.swrContext == nullptr) {
        setError("音频重采样上下文创建失败", swrResult);
        return false;
    }
    if (swr_init(track.swrContext) < 0) {
        setError("音频重采样上下文初始化失败");
        return false;
    }
    return true;
}

bool MediaEncoderMuxer::open(const EncoderConfig& config) {
    abort();
    m_config = config;
    m_lastError.clear();
    m_videoEncoderName.clear();

    if (m_config.outputPath.empty()) {
        setError("输出路径为空");
        return false;
    }
    if (common::SecureFileGuard::isUnsafeOrDevicePath(m_config.outputPath)) {
        setError("输出路径命中不安全/设备路径黑名单，已拒绝创建媒体文件");
        return false;
    }
    if (!common::SecureFileGuard::validateOutputParentDirectory(m_config.outputPath)) {
        setError("输出目录未通过安全检查（拒绝系统目录树/Junction 逃逸）");
        return false;
    }

    const bool needVideo = m_config.hasVideo && m_config.container != ContainerFormat::Wav;
    if (needVideo) {
        m_config.width &= ~1;  // YUV420P 偶数保护
        m_config.height &= ~1;
        if (m_config.width <= 0 || m_config.height <= 0) {
            setError("视频尺寸非法");
            return false;
        }
    }
    if (m_config.fps <= 0 || m_config.fps > 240) {
        setError("帧率非法");
        return false;
    }
    m_formatName = formatNameFor(m_config.container);

    av_log_set_level(AV_LOG_ERROR);
    const std::string utf8Path = wideToUtf8(m_config.outputPath);
    if (utf8Path.empty()) {
        setError("输出路径编码转换失败");
        return false;
    }

    const int allocResult = avformat_alloc_output_context2(&m_formatContext, nullptr, m_formatName.c_str(), nullptr);
    if (allocResult < 0 || m_formatContext == nullptr) {
        setError("封装上下文创建失败", allocResult);
        teardown();
        return false;
    }

    if (needVideo && !addVideoStream()) {
        teardown();
        return false;
    }
    if (m_config.hasAudio) {
        int requestedTracks = std::clamp(m_config.audioTrackCount, 1, 2);
        if (requestedTracks > 1 && !isMp4Family(m_config.container)) {
            // FLV/WAV/AVI 不支持双 AAC 轨：自动回退单轨混音并留痕
            common::DiagnosticLogger::instance().log(
                common::DiagnosticLogger::Level::Warning,
                "[WARN] 当前容器不支持双音轨，已自动回退单轨混音");
            requestedTracks = 1;
        }
        m_activeAudioTracks = requestedTracks;
        for (int index = 0; index < m_activeAudioTracks; ++index) {
            if (!addAudioTrack(index)) {
                teardown();
                return false;
            }
        }
    }
    if (m_videoStream == nullptr && m_activeAudioTracks == 0) {
        setError("未创建任何音视频流");
        teardown();
        return false;
    }
    if (m_packet == nullptr) {
        m_packet = av_packet_alloc();
        if (m_packet == nullptr) {
            setError("包对象分配失败");
            teardown();
            return false;
        }
    }

    if ((m_formatContext->oformat->flags & AVFMT_NOFILE) == 0) {
        const int ioResult = avio_open(&m_formatContext->pb, utf8Path.c_str(), AVIO_FLAG_WRITE);
        if (ioResult < 0) {
            setError("输出文件打开失败（可能被占用或无写权限）", ioResult);
            teardown();
            return false;
        }
    }

    AVDictionary* options = nullptr;
    if (isMp4Family(m_config.container)) {
        // 录制期即写成分段 MP4：进程被强杀后磁盘文件仍可播放
        av_dict_set(&options, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
    }
    const int headerResult = avformat_write_header(m_formatContext, &options);
    av_dict_free(&options);
    if (headerResult < 0) {
        setError("封装头写入失败", headerResult);
        teardown();
        return false;
    }

    m_videoFrameIndex = 0;
    m_open = true;
    return true;
}

bool MediaEncoderMuxer::writePacket(AVPacket* packet, AVStream* stream, AVCodecContext* codecContext) {
    av_packet_rescale_ts(packet, codecContext->time_base, stream->time_base);
    packet->stream_index = stream->index;
    const bool keyFrame = (packet->flags & AV_PKT_FLAG_KEY) != 0;
    const int result = av_interleaved_write_frame(m_formatContext, packet);
    av_packet_unref(packet);
    if (result < 0) {
        setError("媒体包写入失败", result);
        return false;
    }
    if (keyFrame && m_formatContext->pb != nullptr) {
        avio_flush(m_formatContext->pb);  // 关键帧后立即落盘
    }
    return true;
}

bool MediaEncoderMuxer::writeVideoPacketLoop() {
    while (true) {
        const int result = avcodec_receive_packet(m_videoCodecContext, m_packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return true;
        }
        if (result < 0) {
            setError("视频编码包读取失败", result);
            return false;
        }
        if (!writePacket(m_packet, m_videoStream, m_videoCodecContext)) {
            return false;
        }
    }
}

bool MediaEncoderMuxer::writeAudioPacketLoop(AudioTrackState& track) {
    while (true) {
        const int result = avcodec_receive_packet(track.codecContext, m_packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return true;
        }
        if (result < 0) {
            setError("音频编码包读取失败", result);
            return false;
        }
        if (!writePacket(m_packet, track.stream, track.codecContext)) {
            return false;
        }
    }
}

bool MediaEncoderMuxer::writeVideoFrame(const VideoFrame& frame) {
    if (!m_open || m_videoCodecContext == nullptr) {
        setError("编码器尚未打开或未启用视频流");
        return false;
    }
    if (frame.format != PixelFormat::Yuv420p) {
        setError("写入视频帧必须为 YUV420P（BGRA 请先经合成器转换）");
        return false;
    }
    if (frame.width != m_config.width || frame.height != m_config.height) {
        setError("视频帧尺寸与编码配置不一致");
        return false;
    }

    av_frame_unref(m_videoFrame);
    m_videoFrame->format = static_cast<AVPixelFormat>(m_videoPixelFormat);
    m_videoFrame->width = m_config.width;
    m_videoFrame->height = m_config.height;
    // 优先使用调用方给出的真实墙钟毫秒 PTS（VFR），缺省时按目标帧率折算
    if (frame.ptsMs > 0) {
        m_videoFrame->pts = frame.ptsMs;
    } else {
        m_videoFrame->pts = static_cast<std::int64_t>(m_videoFrameIndex) * 1000 / std::max(1, m_config.fps);
    }
    m_videoFrame->pict_type = m_videoFrameIndex == 0 ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    const int bufferResult = av_frame_get_buffer(m_videoFrame, 32);
    if (bufferResult < 0) {
        setError("视频帧缓冲分配失败", bufferResult);
        return false;
    }
    const std::uint8_t* sourcePlanes[4] = {frame.data[0], frame.data[1], frame.data[2], frame.data[3]};
    const int sourceLinesize[4] = {frame.linesize[0], frame.linesize[1], frame.linesize[2], frame.linesize[3]};
    if (m_videoPixelFormat == AV_PIX_FMT_YUV420P) {
        av_image_copy(m_videoFrame->data, m_videoFrame->linesize, sourcePlanes, sourceLinesize, AV_PIX_FMT_YUV420P,
                      m_config.width, m_config.height);
    } else {
        // 仅硬编要求非 YUV420P（如 QSV 的 NV12）时才做一次 sws 转换
        if (m_videoScaler == nullptr) {
            m_videoScaler = sws_getContext(m_config.width, m_config.height, AV_PIX_FMT_YUV420P, m_config.width,
                                           m_config.height, static_cast<AVPixelFormat>(m_videoPixelFormat),
                                           SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (m_videoScaler == nullptr) {
                setError("视频像素格式转换上下文创建失败");
                return false;
            }
        }
        sws_scale(m_videoScaler, sourcePlanes, sourceLinesize, 0, m_config.height, m_videoFrame->data,
                  m_videoFrame->linesize);
    }

    const int sendResult = avcodec_send_frame(m_videoCodecContext, m_videoFrame);
    if (sendResult < 0) {
        setError("视频帧送入编码器失败", sendResult);
        return false;
    }
    ++m_videoFrameIndex;
    return writeVideoPacketLoop();
}

bool MediaEncoderMuxer::drainAudioFifo(AudioTrackState& track, bool flushing) {
    while (true) {
        const int available = av_audio_fifo_size(track.fifo);
        if (available >= m_audioFrameSize) {
            // 正常路径：攒满一帧再送编码器
        } else if (flushing && available > 0) {
            // 收尾路径：不足一帧补零后送出
        } else {
            return true;
        }

        const int samples = std::min(available, m_audioFrameSize);
        av_frame_unref(track.frame);
        track.frame->nb_samples = m_audioFrameSize;
        track.frame->format = track.codecContext->sample_fmt;
        track.frame->sample_rate = track.codecContext->sample_rate;
        av_channel_layout_copy(&track.frame->ch_layout, &track.codecContext->ch_layout);
        const int bufferResult = av_frame_get_buffer(track.frame, 0);
        if (bufferResult < 0) {
            setError("音频帧缓冲分配失败", bufferResult);
            return false;
        }
        if (av_audio_fifo_read(track.fifo, reinterpret_cast<void**>(track.frame->data), samples) < samples) {
            setError("音频 FIFO 读取不足");
            return false;
        }
        if (samples < m_audioFrameSize) {
            av_samples_set_silence(track.frame->data, samples, m_audioFrameSize - samples,
                                   track.codecContext->ch_layout.nb_channels, track.codecContext->sample_fmt);
        }
        track.frame->pts = track.samplePts;
        track.samplePts += m_audioFrameSize;

        const int sendResult = avcodec_send_frame(track.codecContext, track.frame);
        if (sendResult < 0) {
            setError("音频帧送入编码器失败", sendResult);
            return false;
        }
        if (!writeAudioPacketLoop(track)) {
            return false;
        }
    }
}

bool MediaEncoderMuxer::writeAudioChunk(const AudioChunk& chunk) {
    return writeAudioChunk(chunk, 0);
}

bool MediaEncoderMuxer::writeAudioChunk(const AudioChunk& chunk, int trackIndex) {
    return writeAudioChunkForTrack(chunk, trackIndex);
}

bool MediaEncoderMuxer::writeAudioChunkForTrack(const AudioChunk& chunk, int trackIndex) {
    if (!m_open) {
        setError("编码器尚未打开或未启用音频流");
        return false;
    }
    if (trackIndex < 0 || trackIndex >= m_activeAudioTracks) {
        setError("音频轨索引超出已启用的轨道数");
        return false;
    }
    AudioTrackState& track = m_audioTracks[static_cast<std::size_t>(trackIndex)];
    if (track.codecContext == nullptr) {
        setError("编码器尚未打开或未启用音频流");
        return false;
    }
    if (chunk.interleavedPcm == nullptr || chunk.numFrames <= 0) {
        setError("音频块数据非法");
        return false;
    }
    if (chunk.sampleRate != m_config.audioSampleRate || chunk.channels != m_config.audioChannels) {
        setError("音频块采样率/声道数与编码配置不一致");
        return false;
    }

    const int requiredSamples = chunk.numFrames + 512;
    if (track.swrBuffer == nullptr || track.swrBufferSamples < requiredSamples) {
        if (track.swrBuffer != nullptr) {
            av_freep(&track.swrBuffer[0]);
            av_freep(&track.swrBuffer);
        }
        const int allocResult = av_samples_alloc_array_and_samples(
            &track.swrBuffer, nullptr, m_config.audioChannels, requiredSamples, track.codecContext->sample_fmt, 32);
        if (allocResult < 0) {
            setError("音频重采样缓冲分配失败", allocResult);
            return false;
        }
        track.swrBufferSamples = requiredSamples;
    }

    const auto* inputData = reinterpret_cast<const std::uint8_t*>(chunk.interleavedPcm);
    const std::uint8_t* inputPlanes[1] = {inputData};
    const int converted =
        swr_convert(track.swrContext, track.swrBuffer, track.swrBufferSamples, inputPlanes, chunk.numFrames);
    if (converted < 0) {
        setError("音频重采样失败", converted);
        return false;
    }
    if (converted > 0) {
        if (av_audio_fifo_write(track.fifo, reinterpret_cast<void**>(track.swrBuffer), converted) < converted) {
            setError("音频 FIFO 写入失败");
            return false;
        }
    }
    return drainAudioFifo(track, false);
}

bool MediaEncoderMuxer::finalize() {
    if (!m_open) {
        return false;
    }
    bool success = true;
    if (m_videoCodecContext != nullptr) {
        if (avcodec_send_frame(m_videoCodecContext, nullptr) < 0 || !writeVideoPacketLoop()) {
            success = false;
        }
    }
    for (int trackIndex = 0; trackIndex < m_activeAudioTracks; ++trackIndex) {
        AudioTrackState& track = m_audioTracks[static_cast<std::size_t>(trackIndex)];
        if (track.codecContext == nullptr) {
            continue;
        }
        if (!drainAudioFifo(track, true)) {
            success = false;
        }
        if (avcodec_send_frame(track.codecContext, nullptr) < 0 || !writeAudioPacketLoop(track)) {
            success = false;
        }
    }

    const ContainerFormat container = m_config.container;
    const std::wstring outputPath = m_config.outputPath;
    if (m_formatContext != nullptr) {
        const int trailerResult = av_write_trailer(m_formatContext);
        if (trailerResult < 0) {
            setError("封装尾写入失败", trailerResult);
            success = false;
        }
    }
    if (m_formatContext != nullptr && m_formatContext->pb != nullptr) {
        avio_flush(m_formatContext->pb);
    }
    teardown();
    m_open = false;

    if (!success) {
        return false;
    }
    if (!isMp4Family(container)) {
        return true;
    }
    // 正常停止：毫秒级零拷贝重封装为 moov 前置（+faststart）
    return remuxWithFaststart();
}

void MediaEncoderMuxer::abort() {
    if (m_formatContext != nullptr && m_formatContext->pb != nullptr) {
        avio_flush(m_formatContext->pb);  // 不写 trailer：分段 MP4 已可直接播放
    }
    teardown();
    m_open = false;
}

bool MediaEncoderMuxer::remuxWithFaststart() {
    const std::string sourcePath = wideToUtf8(m_config.outputPath);
    const std::wstring tempPath = makeFaststartTempPath(m_config.outputPath);
    const std::string tempUtf8 = wideToUtf8(tempPath);
    if (sourcePath.empty() || tempUtf8.empty()) {
        setError("重封装路径转换失败");
        return false;
    }

    AVFormatContext* input = nullptr;
    AVDictionary* inputOptions = nullptr;
    av_dict_set(&inputOptions, "protocol_whitelist", "file", 0);
    int result = avformat_open_input(&input, sourcePath.c_str(), nullptr, &inputOptions);
    av_dict_free(&inputOptions);
    if (result < 0 || input == nullptr) {
        setError("重封装打开录制文件失败", result);
        return false;
    }
    result = avformat_find_stream_info(input, nullptr);
    if (result < 0) {
        avformat_close_input(&input);
        setError("重封装读取流信息失败", result);
        return false;
    }

    AVFormatContext* output = nullptr;
    result = avformat_alloc_output_context2(&output, nullptr, m_formatName.c_str(), tempUtf8.c_str());
    if (result < 0 || output == nullptr) {
        avformat_close_input(&input);
        setError("重封装输出上下文创建失败", result);
        return false;
    }

    std::vector<int> streamMap(input->nb_streams, -1);
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        const AVStream* inputStream = input->streams[index];
        if (inputStream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
            inputStream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }
        AVStream* outputStream = avformat_new_stream(output, nullptr);
        if (outputStream == nullptr) {
            avformat_free_context(output);
            avformat_close_input(&input);
            setError("重封装输出流创建失败");
            return false;
        }
        if (avcodec_parameters_copy(outputStream->codecpar, inputStream->codecpar) < 0) {
            avformat_free_context(output);
            avformat_close_input(&input);
            setError("重封装编码参数拷贝失败");
            return false;
        }
        outputStream->codecpar->codec_tag = 0;
        outputStream->time_base = inputStream->time_base;
        streamMap[index] = static_cast<int>(outputStream->index);
    }
    if (output->nb_streams == 0) {
        avformat_free_context(output);
        avformat_close_input(&input);
        setError("重封装未找到可拷贝的音视频流");
        return false;
    }

    result = avio_open(&output->pb, tempUtf8.c_str(), AVIO_FLAG_WRITE);
    if (result < 0) {
        avformat_free_context(output);
        avformat_close_input(&input);
        setError("重封装临时文件打开失败", result);
        return false;
    }
    AVDictionary* outputOptions = nullptr;
    av_dict_set(&outputOptions, "movflags", "+faststart", 0);
    result = avformat_write_header(output, &outputOptions);
    av_dict_free(&outputOptions);
    if (result < 0) {
        avio_closep(&output->pb);
        avformat_free_context(output);
        avformat_close_input(&input);
        setError("重封装头写入失败", result);
        DeleteFileW(tempPath.c_str());
        return false;
    }

    AVPacket* packet = av_packet_alloc();
    bool success = packet != nullptr;
    if (packet != nullptr) {
        while (av_read_frame(input, packet) >= 0) {
            const int outputIndex = streamMap[static_cast<std::size_t>(packet->stream_index)];
            if (outputIndex < 0) {
                av_packet_unref(packet);
                continue;
            }
            AVStream* inputStream = input->streams[packet->stream_index];
            AVStream* outputStream = output->streams[outputIndex];
            av_packet_rescale_ts(packet, inputStream->time_base, outputStream->time_base);
            packet->stream_index = outputIndex;
            if (av_interleaved_write_frame(output, packet) < 0) {
                success = false;
                break;
            }
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
    }

    if (success) {
        result = av_write_trailer(output);
        if (result < 0) {
            setError("重封装尾写入失败", result);
            success = false;
        }
    }
    avio_closep(&output->pb);
    avformat_free_context(output);
    avformat_close_input(&input);

    if (!success) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    if (!MoveFileExW(tempPath.c_str(), m_config.outputPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        setError("重封装原子替换失败");
        return false;
    }
    return true;
}

bool MediaEncoderMuxer::concatSegmentsLossless(const std::vector<std::wstring>& segmentPaths,
                                               const std::wstring& outputPath, std::string* error) {
    const auto fail = [error](const char* message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (segmentPaths.size() < 2 || outputPath.empty()) {
        return fail("分段数量不足 2，无需无损拼接");
    }
    const std::string firstUtf8 = wideToUtf8(segmentPaths.front());
    if (firstUtf8.empty()) {
        return fail("无损拼接首段路径转换失败");
    }
    AVFormatContext* first = nullptr;
    if (avformat_open_input(&first, firstUtf8.c_str(), nullptr, nullptr) < 0 || first == nullptr) {
        return fail("无损拼接打开首段失败");
    }
    if (avformat_find_stream_info(first, nullptr) < 0) {
        avformat_close_input(&first);
        return fail("无损拼接读取首段流信息失败");
    }

    const std::wstring tempPath = makeFaststartTempPath(outputPath);
    const std::string tempUtf8 = wideToUtf8(tempPath);
    if (tempUtf8.empty()) {
        avformat_close_input(&first);
        return fail("无损拼接临时文件路径转换失败");
    }

    AVFormatContext* output = nullptr;
    if (avformat_alloc_output_context2(&output, nullptr, nullptr, tempUtf8.c_str()) < 0 || output == nullptr) {
        avformat_close_input(&first);
        return fail("无损拼接输出上下文创建失败");
    }

    // 输出流布局严格复用首段（同一编码配置），后续分段按索引/编码类型映射
    std::vector<int> streamMap(first->nb_streams, -1);
    for (unsigned index = 0; index < first->nb_streams; ++index) {
        const AVStream* inputStream = first->streams[index];
        if (inputStream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
            inputStream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }
        AVStream* outputStream = avformat_new_stream(output, nullptr);
        if (outputStream == nullptr) {
            avformat_free_context(output);
            avformat_close_input(&first);
            return fail("无损拼接输出流创建失败");
        }
        if (avcodec_parameters_copy(outputStream->codecpar, inputStream->codecpar) < 0) {
            avformat_free_context(output);
            avformat_close_input(&first);
            return fail("无损拼接编码参数拷贝失败");
        }
        outputStream->codecpar->codec_tag = 0;
        outputStream->time_base = inputStream->time_base;
        streamMap[index] = static_cast<int>(outputStream->index);
    }
    if (output->nb_streams == 0) {
        avformat_free_context(output);
        avformat_close_input(&first);
        return fail("无损拼接未找到可拷贝的音视频流");
    }

    if (avio_open(&output->pb, tempUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
        avformat_free_context(output);
        avformat_close_input(&first);
        return fail("无损拼接临时文件打开失败");
    }
    AVDictionary* outputOptions = nullptr;
    av_dict_set(&outputOptions, "movflags", "+faststart", 0);
    const int headerResult = avformat_write_header(output, &outputOptions);
    av_dict_free(&outputOptions);
    if (headerResult < 0) {
        avio_closep(&output->pb);
        avformat_free_context(output);
        avformat_close_input(&first);
        DeleteFileW(tempPath.c_str());
        return fail("无损拼接头写入失败");
    }

    const std::size_t streamCount = output->nb_streams;
    // 每段都以本段每路流的首个 DTS 为基准归零，再平移到已写入时间轴末端（timelineEnd）
    std::vector<std::int64_t> segmentBase(streamCount, 0);
    std::vector<bool> baseCaptured(streamCount, false);
    std::vector<std::int64_t> timelineEnd(streamCount, 0);

    AVPacket* packet = av_packet_alloc();
    bool success = packet != nullptr;
    if (!success) {
        fail("无损拼接包对象分配失败");
    }

    for (const std::wstring& segmentPath : segmentPaths) {
        if (!success) {
            break;
        }
        const std::string segmentUtf8 = wideToUtf8(segmentPath);
        AVFormatContext* input = nullptr;
        if (segmentUtf8.empty() || avformat_open_input(&input, segmentUtf8.c_str(), nullptr, nullptr) < 0 ||
            input == nullptr || avformat_find_stream_info(input, nullptr) < 0) {
            if (input != nullptr) {
                avformat_close_input(&input);
            }
            fail("无损拼接读取分段失败");
            success = false;
            break;
        }
        std::vector<int> segmentMap(input->nb_streams, -1);
        for (unsigned index = 0; index < input->nb_streams && index < first->nb_streams; ++index) {
            if (streamMap[index] >= 0 &&
                input->streams[index]->codecpar->codec_type == first->streams[index]->codecpar->codec_type) {
                segmentMap[index] = streamMap[index];
            }
        }
        for (std::size_t slot = 0; slot < streamCount; ++slot) {
            baseCaptured[slot] = false;
        }
        // 本段整体平移到已写入时间轴末端；段内各包使用同一偏移，段末再推进 timelineEnd
        const std::vector<std::int64_t> segmentOffset = timelineEnd;
        while (success && av_read_frame(input, packet) >= 0) {
            const std::size_t inputIndex = static_cast<std::size_t>(packet->stream_index);
            const int outputIndex = inputIndex < segmentMap.size() ? segmentMap[inputIndex] : -1;
            if (outputIndex < 0) {
                av_packet_unref(packet);
                continue;
            }
            AVStream* inputStream = input->streams[packet->stream_index];
            AVStream* outputStream = output->streams[outputIndex];
            av_packet_rescale_ts(packet, inputStream->time_base, outputStream->time_base);
            packet->stream_index = outputIndex;
            const std::size_t slot = static_cast<std::size_t>(outputIndex);
            if (!baseCaptured[slot]) {
                const std::int64_t anchor = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
                if (anchor != AV_NOPTS_VALUE) {
                    segmentBase[slot] = anchor;
                    baseCaptured[slot] = true;
                }
            }
            const std::int64_t offset = segmentOffset[slot];
            const std::int64_t base = segmentBase[slot];
            if (packet->dts != AV_NOPTS_VALUE) {
                packet->dts = packet->dts - base + offset;
                const std::int64_t end = packet->dts + std::max<std::int64_t>(0, packet->duration);
                if (end > timelineEnd[slot]) {
                    timelineEnd[slot] = end;
                }
            }
            if (packet->pts != AV_NOPTS_VALUE) {
                packet->pts = packet->pts - base + offset;
            }
            if (av_interleaved_write_frame(output, packet) < 0) {
                av_packet_unref(packet);
                fail("无损拼接分段写入失败");
                success = false;
                break;
            }
        }
        avformat_close_input(&input);
    }
    if (packet != nullptr) {
        av_packet_free(&packet);
    }
    if (success && av_write_trailer(output) < 0) {
        fail("无损拼接尾写入失败");
        success = false;
    }
    avio_closep(&output->pb);
    avformat_free_context(output);
    avformat_close_input(&first);
    if (!success) {
        DeleteFileW(tempPath.c_str());
        return false;
    }

    // 产物校验：重新打开确认流信息完整，再原子替换到最终输出路径
    AVFormatContext* verify = nullptr;
    const bool verified = avformat_open_input(&verify, tempUtf8.c_str(), nullptr, nullptr) >= 0 &&
                          verify != nullptr && avformat_find_stream_info(verify, nullptr) >= 0;
    if (verify != nullptr) {
        avformat_close_input(&verify);
    }
    if (!verified) {
        DeleteFileW(tempPath.c_str());
        return fail("无损拼接产物校验失败");
    }
    if (!MoveFileExW(tempPath.c_str(), outputPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return fail("无损拼接原子替换失败");
    }
    return true;
}

void MediaEncoderMuxer::teardown() {
    if (m_videoScaler != nullptr) {
        sws_freeContext(m_videoScaler);
        m_videoScaler = nullptr;
    }
    m_videoPixelFormat = AV_PIX_FMT_YUV420P;
    for (AudioTrackState& track : m_audioTracks) {
        if (track.swrBuffer != nullptr) {
            av_freep(&track.swrBuffer[0]);
            av_freep(&track.swrBuffer);
            track.swrBuffer = nullptr;
        }
        track.swrBufferSamples = 0;
        if (track.swrContext != nullptr) {
            swr_free(&track.swrContext);
            track.swrContext = nullptr;
        }
        if (track.fifo != nullptr) {
            av_audio_fifo_free(track.fifo);
            track.fifo = nullptr;
        }
        if (track.frame != nullptr) {
            av_frame_free(&track.frame);
        }
        if (track.codecContext != nullptr) {
            avcodec_free_context(&track.codecContext);
        }
        track.stream = nullptr;
        track.samplePts = 0;
    }
    m_activeAudioTracks = 0;
    if (m_videoFrame != nullptr) {
        av_frame_free(&m_videoFrame);
    }
    if (m_packet != nullptr) {
        av_packet_free(&m_packet);
    }
    if (m_videoCodecContext != nullptr) {
        avcodec_free_context(&m_videoCodecContext);
    }
    if (m_formatContext != nullptr) {
        if (m_formatContext->pb != nullptr) {
            avio_closep(&m_formatContext->pb);
        }
        avformat_free_context(m_formatContext);
        m_formatContext = nullptr;
    }
    m_videoStream = nullptr;
    m_videoFrameIndex = 0;
}

}  // namespace wpsrecorder::core
