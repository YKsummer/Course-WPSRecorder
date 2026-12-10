#include "editor/MediaEditorEngine.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

constexpr std::int64_t kMaxVideoPixels = 8192LL * 4320LL;
constexpr const char* kFormatWhitelist = "mov,mp4,m4a,3gp,3g2,mj2,avi,flv,matroska,webm,wav";
constexpr int kTargetAudioRate = 48000;
constexpr int kTargetAudioChannels = 2;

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

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return std::wstring();
    }
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return std::wstring();
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string avErrorToString(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buf, sizeof(buf));
    return std::string(buf);
}

void assignError(std::string* errorOut, const std::string& message) {
    if (errorOut != nullptr) {
        *errorOut = message;
    }
    if (!message.empty()) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, message.c_str());
    }
}

bool containsUrlScheme(const std::wstring& path) {
    return path.find(L"://") != std::wstring::npos;
}

bool endsWithInsensitive(const std::wstring& path, const std::wstring& suffix) {
    if (path.size() < suffix.size()) {
        return false;
    }
    const std::size_t start = path.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (towlower(path[start + i]) != towlower(suffix[i])) {
            return false;
        }
    }
    return true;
}

bool needsFaststart(const std::wstring& outputPath) {
    return endsWithInsensitive(outputPath, L".mp4") || endsWithInsensitive(outputPath, L".mov") ||
           endsWithInsensitive(outputPath, L".m4a");
}

// 统一输入安全门禁：本地磁盘单硬链接 + protocol/format 白名单 + 8K/声道上限校验
AVFormatContext* openValidatedInput(const std::wstring& path, std::string* errorOut) {
    if (path.empty() || containsUrlScheme(path) || common::SecureFileGuard::isUnsafeOrDevicePath(path)) {
        assignError(errorOut, "安全门禁拦截：禁止打开网络协议、UNC 或设备路径");
        return nullptr;
    }
    common::UniqueHandle probe = common::SecureFileGuard::openValidatedLocalFile(
        path, 0, common::FileShareMode::AllowConcurrentWriter);
    if (!probe.isValid()) {
        assignError(errorOut, "安全门禁拦截：输入文件不存在或未通过本地磁盘/重解析点/硬链接校验");
        return nullptr;
    }
    probe.reset();

    AVFormatContext* ctx = avformat_alloc_context();
    if (ctx == nullptr) {
        assignError(errorOut, "无法分配解复用上下文");
        return nullptr;
    }
    ctx->probesize = 10 * 1024 * 1024;
    ctx->max_analyze_duration = 5 * AV_TIME_BASE;

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "protocol_whitelist", "file", 0);
    av_dict_set(&opts, "format_whitelist", kFormatWhitelist, 0);

    const std::string utf8 = wideToUtf8(path);
    const int openErr = avformat_open_input(&ctx, utf8.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (openErr < 0) {
        assignError(errorOut, "打开输入媒体失败：" + avErrorToString(openErr));
        avformat_free_context(ctx);
        return nullptr;
    }
    const int findErr = avformat_find_stream_info(ctx, nullptr);
    if (findErr < 0) {
        assignError(errorOut, "读取输入流信息失败：" + avErrorToString(findErr));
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
                assignError(errorOut, "安全门禁拦截：输入视频分辨率超出 8K 上限");
                avformat_close_input(&ctx);
                return nullptr;
            }
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
            const int ch = par->ch_layout.nb_channels;
            if (ch < 1 || ch > 8 || par->sample_rate < 8000 || par->sample_rate > 192000) {
                assignError(errorOut, "安全门禁拦截：输入音频声道数或采样率非法");
                avformat_close_input(&ctx);
                return nullptr;
            }
        }
    }
    return ctx;
}

bool validateOutputPath(const std::wstring& outputPath, std::string* errorOut) {
    if (outputPath.empty() || containsUrlScheme(outputPath) ||
        common::SecureFileGuard::isUnsafeOrDevicePath(outputPath)) {
        assignError(errorOut, "安全门禁拦截：输出路径非法");
        return false;
    }
    if (!common::SecureFileGuard::validateOutputParentDirectory(outputPath)) {
        assignError(errorOut, "安全门禁拦截：输出目录未通过 SecureFileGuard 校验");
        return false;
    }
    return true;
}

std::int64_t computeDurationMs(AVFormatContext* fmt) {
    if (fmt == nullptr) {
        return 0;
    }
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        return fmt->duration / 1000;
    }
    std::int64_t bestMs = 0;
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
            bestMs = std::max(bestMs, av_rescale_q(st->duration, st->time_base, AVRational{1, 1000}));
        }
    }
    return bestMs;
}

bool drainEncoderPackets(AVCodecContext* encCtx, AVFormatContext* outFmt, AVStream* outStream, AVPacket* pkt,
                         std::int64_t& lastDts) {
    while (true) {
        const int res = avcodec_receive_packet(encCtx, pkt);
        if (res == AVERROR(EAGAIN) || res == AVERROR_EOF) {
            return true;
        }
        if (res < 0) {
            return false;
        }
        pkt->stream_index = outStream->index;
        av_packet_rescale_ts(pkt, encCtx->time_base, outStream->time_base);
        if (pkt->dts == AV_NOPTS_VALUE) {
            pkt->dts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : (lastDts + 1);
        }
        if (lastDts != AV_NOPTS_VALUE && pkt->dts <= lastDts) {
            pkt->dts = lastDts + 1;
        }
        if (pkt->pts == AV_NOPTS_VALUE || pkt->pts < pkt->dts) {
            pkt->pts = pkt->dts;
        }
        lastDts = pkt->dts;
        const int writeRes = av_interleaved_write_frame(outFmt, pkt);
        av_packet_unref(pkt);
        if (writeRes < 0) {
            return false;
        }
    }
}

AVCodecContext* openH264VideoEncoder(int width, int height, int fps, bool globalHeader) {
    const char* candidates[] = {"libx264", "mpeg4"};
    for (const char* name : candidates) {
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (codec == nullptr) {
            continue;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if (ctx == nullptr) {
            continue;
        }
        ctx->width = std::max(2, width & ~1);
        ctx->height = std::max(2, height & ~1);
        ctx->time_base = AVRational{1, 1000};
        ctx->framerate = AVRational{std::clamp(fps, 1, 120), 1};
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
        ctx->gop_size = std::clamp(fps, 1, 120) * 2;
        ctx->max_b_frames = 0;
        if (globalHeader) {
            ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }
        if (std::strcmp(name, "libx264") == 0) {
            av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
            av_opt_set(ctx->priv_data, "crf", "21", 0);
        } else {
            ctx->bit_rate = 6000000;
        }
        if (avcodec_open2(ctx, codec, nullptr) >= 0) {
            return ctx;
        }
        avcodec_free_context(&ctx);
    }
    return nullptr;
}

AVCodecContext* openAacAudioEncoder(bool globalHeader) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (codec == nullptr) {
        return nullptr;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (ctx == nullptr) {
        return nullptr;
    }
    ctx->sample_rate = kTargetAudioRate;
    av_channel_layout_default(&ctx->ch_layout, kTargetAudioChannels);
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ctx->bit_rate = 128000;
    ctx->time_base = AVRational{1, kTargetAudioRate};
    if (globalHeader) {
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}

// 无损 Stream Copy 裁剪（IDR 关键帧吸附 + 零起点单调 PTS/DTS + +faststart）
bool trimLossless(AVFormatContext* inFmt, const TrimRequest& req, const MediaEditorEngine::ProgressCallback& onProgress,
                  const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(req.outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        assignError(errorOut, "无法创建输出封装上下文");
        return false;
    }

    std::vector<int> streamMap(inFmt->nb_streams, -1);
    int mainVideoIdx = -1;
    int mainAudioIdx = -1;
    for (unsigned int i = 0; i < inFmt->nb_streams; ++i) {
        AVStream* inStream = inFmt->streams[i];
        const AVMediaType type = inStream->codecpar->codec_type;
        if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }
        if (type == AVMEDIA_TYPE_VIDEO && mainVideoIdx < 0) {
            mainVideoIdx = static_cast<int>(i);
        }
        if (type == AVMEDIA_TYPE_AUDIO && mainAudioIdx < 0) {
            mainAudioIdx = static_cast<int>(i);
        }
        AVStream* outStream = avformat_new_stream(outFmt, nullptr);
        if (outStream == nullptr || avcodec_parameters_copy(outStream->codecpar, inStream->codecpar) < 0) {
            assignError(errorOut, "复制流编码参数失败");
            avformat_free_context(outFmt);
            return false;
        }
        outStream->codecpar->codec_tag = 0;
        outStream->time_base = inStream->time_base;
        streamMap[i] = outStream->index;
    }

    if (mainVideoIdx < 0 && mainAudioIdx < 0) {
        assignError(errorOut, "输入文件不包含可裁剪的音视频流");
        avformat_free_context(outFmt);
        return false;
    }

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        if (avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
            assignError(errorOut, "无法创建裁剪输出文件");
            avformat_free_context(outFmt);
            return false;
        }
    }

    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(req.outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    const int hdrErr = avformat_write_header(outFmt, &muxOpts);
    av_dict_free(&muxOpts);
    if (hdrErr < 0) {
        assignError(errorOut, "写入输出文件头失败：" + avErrorToString(hdrErr));
        if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
            avio_closep(&outFmt->pb);
        }
        avformat_free_context(outFmt);
        ::DeleteFileW(req.outputPath.c_str());
        return false;
    }

    const std::int64_t startUs = req.startMs * 1000LL;
    const std::int64_t endUs = req.endMs * 1000LL;
    const int seekStream = mainVideoIdx >= 0 ? mainVideoIdx : mainAudioIdx;
    const std::int64_t seekTarget =
        av_rescale_q(startUs, AVRational{1, AV_TIME_BASE}, inFmt->streams[seekStream]->time_base);
    av_seek_frame(inFmt, seekStream, seekTarget, AVSEEK_FLAG_BACKWARD);

    AVPacket* pkt = av_packet_alloc();
    std::vector<std::int64_t> lastDts(outFmt->nb_streams, AV_NOPTS_VALUE);
    bool started = false;
    std::int64_t baseUs = startUs;
    bool videoDone = (mainVideoIdx < 0);
    int writtenPackets = 0;
    int lastReportedPct = -1;
    bool cancelled = false;

    while (av_read_frame(inFmt, pkt) >= 0) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            cancelled = true;
            av_packet_unref(pkt);
            break;
        }
        if (pkt->stream_index < 0 || static_cast<unsigned int>(pkt->stream_index) >= inFmt->nb_streams) {
            av_packet_unref(pkt);
            continue;
        }
        const int outIdx = streamMap[static_cast<std::size_t>(pkt->stream_index)];
        if (outIdx < 0) {
            av_packet_unref(pkt);
            continue;
        }
        AVStream* inStream = inFmt->streams[pkt->stream_index];
        AVStream* outStream = outFmt->streams[outIdx];
        const std::int64_t rawTs = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
        const std::int64_t pktUs =
            (rawTs != AV_NOPTS_VALUE) ? av_rescale_q(rawTs, inStream->time_base, AVRational{1, AV_TIME_BASE}) : 0;

        if (!started) {
            if (mainVideoIdx >= 0) {
                if (pkt->stream_index != mainVideoIdx) {
                    av_packet_unref(pkt);
                    continue;
                }
                if ((pkt->flags & AV_PKT_FLAG_KEY) == 0) {
                    av_packet_unref(pkt);
                    continue;
                }
                if (pktUs > endUs) {
                    av_packet_unref(pkt);
                    break;
                }
                baseUs = pktUs;
                started = true;
            } else {
                if (pktUs < startUs) {
                    av_packet_unref(pkt);
                    continue;
                }
                baseUs = pktUs;
                started = true;
            }
        }

        if (pktUs < baseUs) {
            av_packet_unref(pkt);
            continue;
        }
        if (pktUs > endUs) {
            if (pkt->stream_index == mainVideoIdx) {
                videoDone = true;
            }
            av_packet_unref(pkt);
            if (videoDone && (mainAudioIdx < 0 || pktUs > endUs + 50000)) {
                break;
            }
            continue;
        }

        const std::int64_t baseInStream = av_rescale_q(baseUs, AVRational{1, AV_TIME_BASE}, inStream->time_base);
        if (pkt->pts != AV_NOPTS_VALUE) {
            pkt->pts = std::max<std::int64_t>(0, pkt->pts - baseInStream);
        }
        if (pkt->dts != AV_NOPTS_VALUE) {
            pkt->dts = std::max<std::int64_t>(0, pkt->dts - baseInStream);
        }
        av_packet_rescale_ts(pkt, inStream->time_base, outStream->time_base);
        if (pkt->dts == AV_NOPTS_VALUE) {
            pkt->dts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : 0;
        }
        if (lastDts[static_cast<std::size_t>(outIdx)] != AV_NOPTS_VALUE &&
            pkt->dts <= lastDts[static_cast<std::size_t>(outIdx)]) {
            pkt->dts = lastDts[static_cast<std::size_t>(outIdx)] + 1;
        }
        if (pkt->pts == AV_NOPTS_VALUE || pkt->pts < pkt->dts) {
            pkt->pts = pkt->dts;
        }
        lastDts[static_cast<std::size_t>(outIdx)] = pkt->dts;
        pkt->stream_index = outIdx;
        pkt->pos = -1;

        if (av_interleaved_write_frame(outFmt, pkt) < 0) {
            av_packet_unref(pkt);
            assignError(errorOut, "写入裁剪数据包失败");
            av_packet_free(&pkt);
            if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
                avio_closep(&outFmt->pb);
            }
            avformat_free_context(outFmt);
            ::DeleteFileW(req.outputPath.c_str());
            return false;
        }
        ++writtenPackets;
        av_packet_unref(pkt);

        if (onProgress && endUs > baseUs) {
            const int pct =
                std::clamp(static_cast<int>((pktUs - baseUs) * 95LL / std::max<std::int64_t>(1, endUs - baseUs)), 0, 95);
            if (pct != lastReportedPct) {
                lastReportedPct = pct;
                onProgress(pct);
            }
        }
    }

    av_packet_free(&pkt);
    const int trailerErr = cancelled ? -1 : av_write_trailer(outFmt);
    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        avio_closep(&outFmt->pb);
    }
    avformat_free_context(outFmt);

    if (cancelled) {
        ::DeleteFileW(req.outputPath.c_str());
        assignError(errorOut, "裁剪已取消");
        return false;
    }
    if (trailerErr < 0 || writtenPackets == 0) {
        ::DeleteFileW(req.outputPath.c_str());
        assignError(errorOut, writtenPackets == 0 ? "所选裁剪区间内无有效帧（可尝试切换精准切点模式）"
                                                  : "写入输出文件尾失败");
        return false;
    }
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

// 精准毫秒切点裁剪：视频逐帧重编码 + 音频严格经 AVFilterGraph(abuffer->atrim->asetpts->aformat->abuffersink) 流式裁剪
bool trimPrecise(AVFormatContext* inFmt, const TrimRequest& req, const MediaEditorEngine::ProgressCallback& onProgress,
                 const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    const int vIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int aIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIdx < 0 && aIdx < 0) {
        assignError(errorOut, "输入文件不包含可裁剪的音视频流");
        return false;
    }

    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(req.outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        assignError(errorOut, "无法创建精准裁剪输出上下文");
        return false;
    }
    const bool globalHeader = (outFmt->oformat->flags & AVFMT_GLOBALHEADER) != 0;

    AVCodecContext* vDec = nullptr;
    AVCodecContext* vEnc = nullptr;
    AVStream* outVStream = nullptr;
    SwsContext* sws = nullptr;

    AVCodecContext* aDec = nullptr;
    AVCodecContext* aEnc = nullptr;
    AVStream* outAStream = nullptr;
    AVFilterGraph* aGraph = nullptr;
    AVFilterContext* aBufSrc = nullptr;
    AVFilterContext* aBufSink = nullptr;
    AVAudioFifo* aFifo = nullptr;

    const auto cleanup = [&](bool deleteFile) {
        if (aFifo != nullptr) {
            av_audio_fifo_free(aFifo);
        }
        if (aGraph != nullptr) {
            avfilter_graph_free(&aGraph);
        }
        if (sws != nullptr) {
            sws_freeContext(sws);
        }
        if (vDec != nullptr) {
            avcodec_free_context(&vDec);
        }
        if (vEnc != nullptr) {
            avcodec_free_context(&vEnc);
        }
        if (aDec != nullptr) {
            avcodec_free_context(&aDec);
        }
        if (aEnc != nullptr) {
            avcodec_free_context(&aEnc);
        }
        if (outFmt != nullptr) {
            if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && outFmt->pb != nullptr) {
                avio_closep(&outFmt->pb);
            }
            avformat_free_context(outFmt);
        }
        if (deleteFile) {
            ::DeleteFileW(req.outputPath.c_str());
        }
    };

    if (vIdx >= 0) {
        AVStream* inV = inFmt->streams[vIdx];
        const AVCodec* dec = avcodec_find_decoder(inV->codecpar->codec_id);
        if (dec == nullptr) {
            assignError(errorOut, "未找到视频解码器");
            cleanup(false);
            return false;
        }
        vDec = avcodec_alloc_context3(dec);
        if (vDec == nullptr || avcodec_parameters_to_context(vDec, inV->codecpar) < 0 ||
            avcodec_open2(vDec, dec, nullptr) < 0) {
            assignError(errorOut, "打开视频解码器失败");
            cleanup(false);
            return false;
        }
        const AVRational fr = av_guess_frame_rate(inFmt, inV, nullptr);
        const int fps = (fr.num > 0 && fr.den > 0) ? std::clamp(static_cast<int>(std::lround(av_q2d(fr))), 1, 120) : 30;
        vEnc = openH264VideoEncoder(vDec->width, vDec->height, fps, globalHeader);
        if (vEnc == nullptr) {
            assignError(errorOut, "打开视频编码器失败");
            cleanup(false);
            return false;
        }
        outVStream = avformat_new_stream(outFmt, nullptr);
        if (outVStream == nullptr || avcodec_parameters_from_context(outVStream->codecpar, vEnc) < 0) {
            assignError(errorOut, "创建输出视频流失败");
            cleanup(false);
            return false;
        }
        outVStream->time_base = vEnc->time_base;
    }

    if (aIdx >= 0) {
        AVStream* inA = inFmt->streams[aIdx];
        const AVCodec* dec = avcodec_find_decoder(inA->codecpar->codec_id);
        if (dec == nullptr) {
            assignError(errorOut, "未找到音频解码器");
            cleanup(false);
            return false;
        }
        aDec = avcodec_alloc_context3(dec);
        if (aDec == nullptr || avcodec_parameters_to_context(aDec, inA->codecpar) < 0 ||
            avcodec_open2(aDec, dec, nullptr) < 0) {
            assignError(errorOut, "打开音频解码器失败");
            cleanup(false);
            return false;
        }
        aEnc = openAacAudioEncoder(globalHeader);
        if (aEnc == nullptr) {
            assignError(errorOut, "打开 AAC 音频编码器失败");
            cleanup(false);
            return false;
        }
        outAStream = avformat_new_stream(outFmt, nullptr);
        if (outAStream == nullptr || avcodec_parameters_from_context(outAStream->codecpar, aEnc) < 0) {
            assignError(errorOut, "创建输出音频流失败");
            cleanup(false);
            return false;
        }
        outAStream->time_base = aEnc->time_base;

        // 构建流式 AVFilterGraph: abuffer -> atrim -> asetpts -> aformat -> abuffersink
        aGraph = avfilter_graph_alloc();
        const AVFilter* abuffer = avfilter_get_by_name("abuffer");
        const AVFilter* atrim = avfilter_get_by_name("atrim");
        const AVFilter* asetpts = avfilter_get_by_name("asetpts");
        const AVFilter* aformat = avfilter_get_by_name("aformat");
        const AVFilter* abuffersink = avfilter_get_by_name("abuffersink");
        if (aGraph == nullptr || abuffer == nullptr || atrim == nullptr || asetpts == nullptr || aformat == nullptr ||
            abuffersink == nullptr) {
            assignError(errorOut, "初始化音频裁剪滤镜图失败");
            cleanup(false);
            return false;
        }
        char chLayoutDesc[64] = {};
        if (aDec->ch_layout.nb_channels <= 0) {
            av_channel_layout_default(&aDec->ch_layout, std::max(1, inA->codecpar->ch_layout.nb_channels));
        }
        av_channel_layout_describe(&aDec->ch_layout, chLayoutDesc, sizeof(chLayoutDesc));
        const char* srcSampleFmt = av_get_sample_fmt_name(aDec->sample_fmt);
        char srcArgs[256] = {};
        std::snprintf(srcArgs, sizeof(srcArgs), "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
                      inA->time_base.num, inA->time_base.den, aDec->sample_rate,
                      srcSampleFmt != nullptr ? srcSampleFmt : "fltp", chLayoutDesc);

        char trimArgs[128] = {};
        std::snprintf(trimArgs, sizeof(trimArgs), "start=%.6f:end=%.6f", static_cast<double>(req.startMs) / 1000.0,
                      static_cast<double>(req.endMs) / 1000.0);
        char fmtArgs[128] = {};
        std::snprintf(fmtArgs, sizeof(fmtArgs), "sample_fmts=fltp:sample_rates=%d:channel_layouts=stereo",
                      kTargetAudioRate);

        AVFilterContext* trimCtx = nullptr;
        AVFilterContext* ptsCtx = nullptr;
        AVFilterContext* fmtCtx = nullptr;
        if (avfilter_graph_create_filter(&aBufSrc, abuffer, "ain", srcArgs, nullptr, aGraph) < 0 ||
            avfilter_graph_create_filter(&trimCtx, atrim, "atrim", trimArgs, nullptr, aGraph) < 0 ||
            avfilter_graph_create_filter(&ptsCtx, asetpts, "asetpts", "PTS-STARTPTS", nullptr, aGraph) < 0 ||
            avfilter_graph_create_filter(&fmtCtx, aformat, "aformat", fmtArgs, nullptr, aGraph) < 0 ||
            avfilter_graph_create_filter(&aBufSink, abuffersink, "aout", nullptr, nullptr, aGraph) < 0 ||
            avfilter_link(aBufSrc, 0, trimCtx, 0) < 0 || avfilter_link(trimCtx, 0, ptsCtx, 0) < 0 ||
            avfilter_link(ptsCtx, 0, fmtCtx, 0) < 0 || avfilter_link(fmtCtx, 0, aBufSink, 0) < 0 ||
            avfilter_graph_config(aGraph, nullptr) < 0) {
            assignError(errorOut, "配置流式音频裁剪 AVFilterGraph 失败");
            cleanup(false);
            return false;
        }
        aFifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, kTargetAudioChannels, 4096);
        if (aFifo == nullptr) {
            assignError(errorOut, "分配音频 FIFO 失败");
            cleanup(false);
            return false;
        }
    }

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        if (avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
            assignError(errorOut, "无法打开精准裁剪输出文件");
            cleanup(false);
            return false;
        }
    }
    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(req.outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(outFmt, &muxOpts) < 0) {
        av_dict_free(&muxOpts);
        assignError(errorOut, "写入精准裁剪文件头失败");
        cleanup(true);
        return false;
    }
    av_dict_free(&muxOpts);

    AVPacket* inPkt = av_packet_alloc();
    AVPacket* outPkt = av_packet_alloc();
    AVFrame* decFrame = av_frame_alloc();
    AVFrame* filtFrame = av_frame_alloc();
    AVFrame* yuvFrame = nullptr;
    if (vEnc != nullptr) {
        yuvFrame = av_frame_alloc();
        yuvFrame->format = vEnc->pix_fmt;
        yuvFrame->width = vEnc->width;
        yuvFrame->height = vEnc->height;
        av_frame_get_buffer(yuvFrame, 32);
    }

    std::int64_t lastVDts = AV_NOPTS_VALUE;
    std::int64_t lastADts = AV_NOPTS_VALUE;
    std::int64_t lastOutVPtsMs = -1;
    std::int64_t audioNextPtsSamples = 0;
    int encodedVideoFrames = 0;
    int encodedAudioFrames = 0;
    int lastPct = -1;
    bool cancelled = false;
    bool writeFailed = false;

    const auto drainAudioFifo = [&](bool flushAll) -> bool {
        if (aEnc == nullptr || aFifo == nullptr || outAStream == nullptr) {
            return true;
        }
        const int frameSize = aEnc->frame_size > 0 ? aEnc->frame_size : 1024;
        while (av_audio_fifo_size(aFifo) >= frameSize || (flushAll && av_audio_fifo_size(aFifo) > 0)) {
            const int take = std::min(av_audio_fifo_size(aFifo), frameSize);
            AVFrame* encFrame = av_frame_alloc();
            encFrame->nb_samples = take;
            encFrame->format = aEnc->sample_fmt;
            encFrame->sample_rate = aEnc->sample_rate;
            av_channel_layout_copy(&encFrame->ch_layout, &aEnc->ch_layout);
            if (av_frame_get_buffer(encFrame, 0) < 0) {
                av_frame_free(&encFrame);
                return false;
            }
            av_audio_fifo_read(aFifo, reinterpret_cast<void**>(encFrame->data), take);
            encFrame->pts = audioNextPtsSamples;
            audioNextPtsSamples += take;
            const int sendRes = avcodec_send_frame(aEnc, encFrame);
            av_frame_free(&encFrame);
            if (sendRes < 0 || !drainEncoderPackets(aEnc, outFmt, outAStream, outPkt, lastADts)) {
                return false;
            }
            ++encodedAudioFrames;
        }
        return true;
    };

    bool audioFilterEof = false;
    const auto pushFilteredAudio = [&](AVFrame* audioDecFrame) -> bool {
        if (aBufSrc == nullptr || aBufSink == nullptr || audioFilterEof) {
            return true;
        }
        const int addRes = av_buffersrc_add_frame_flags(aBufSrc, audioDecFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
        if (addRes == AVERROR_EOF) {
            audioFilterEof = true;
            return true;
        }
        if (addRes < 0) {
            return false;
        }
        while (true) {
            const int getRes = av_buffersink_get_frame(aBufSink, filtFrame);
            if (getRes == AVERROR(EAGAIN)) {
                break;
            }
            if (getRes == AVERROR_EOF) {
                audioFilterEof = true;
                break;
            }
            if (getRes < 0) {
                return false;
            }
            const int curSize = av_audio_fifo_size(aFifo);
            if (av_audio_fifo_realloc(aFifo, curSize + filtFrame->nb_samples) < 0) {
                av_frame_unref(filtFrame);
                return false;
            }
            av_audio_fifo_write(aFifo, reinterpret_cast<void**>(filtFrame->data), filtFrame->nb_samples);
            av_frame_unref(filtFrame);
            if (!drainAudioFifo(false)) {
                return false;
            }
        }
        return true;
    };

    const auto encodeVideoFrameIfInRange = [&](AVFrame* vf) -> bool {
        const AVRational tb = inFmt->streams[vIdx]->time_base;
        const std::int64_t rawPts = (vf->best_effort_timestamp != AV_NOPTS_VALUE) ? vf->best_effort_timestamp : vf->pts;
        const std::int64_t ptsMs = (rawPts != AV_NOPTS_VALUE) ? av_rescale_q(rawPts, tb, AVRational{1, 1000}) : 0;
        // 严格左闭右开 [startMs, endMs)：拆分出的 part1 尾与 part2 头零重合
        if (ptsMs < req.startMs || ptsMs >= req.endMs) {
            return true;
        }
        std::int64_t outPts = ptsMs - req.startMs;
        if (outPts <= lastOutVPtsMs) {
            outPts = lastOutVPtsMs + 1;
        }
        lastOutVPtsMs = outPts;
        av_frame_make_writable(yuvFrame);
        if (vf->format == vEnc->pix_fmt && vf->width == vEnc->width && vf->height == vEnc->height) {
            av_frame_copy(yuvFrame, vf);
        } else {
            if (sws == nullptr) {
                sws = sws_getContext(vf->width, vf->height, static_cast<AVPixelFormat>(vf->format), vEnc->width,
                                     vEnc->height, vEnc->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
            }
            if (sws == nullptr) {
                return false;
            }
            sws_scale(sws, vf->data, vf->linesize, 0, vf->height, yuvFrame->data, yuvFrame->linesize);
        }
        yuvFrame->pts = outPts;
        if (avcodec_send_frame(vEnc, yuvFrame) < 0 ||
            !drainEncoderPackets(vEnc, outFmt, outVStream, outPkt, lastVDts)) {
            return false;
        }
        ++encodedVideoFrames;
        return true;
    };

    bool videoPastEnd = (vIdx < 0);
    bool audioPastEnd = (aIdx < 0);

    while (av_read_frame(inFmt, inPkt) >= 0) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            cancelled = true;
            av_packet_unref(inPkt);
            break;
        }
        const int sIdx = inPkt->stream_index;
        const std::int64_t rawTs = (inPkt->pts != AV_NOPTS_VALUE) ? inPkt->pts : inPkt->dts;
        const std::int64_t pktMs =
            (rawTs != AV_NOPTS_VALUE && sIdx >= 0 && static_cast<unsigned int>(sIdx) < inFmt->nb_streams)
                ? av_rescale_q(rawTs, inFmt->streams[sIdx]->time_base, AVRational{1, 1000})
                : 0;

        if (sIdx == vIdx && vDec != nullptr) {
            if (pktMs > req.endMs + 150) {
                videoPastEnd = true;
            } else if (avcodec_send_packet(vDec, inPkt) >= 0) {
                while (avcodec_receive_frame(vDec, decFrame) >= 0) {
                    if (!encodeVideoFrameIfInRange(decFrame)) {
                        writeFailed = true;
                    }
                    av_frame_unref(decFrame);
                }
            }
        } else if (sIdx == aIdx && aDec != nullptr) {
            if (pktMs > req.endMs + 150) {
                audioPastEnd = true;
            } else if (avcodec_send_packet(aDec, inPkt) >= 0) {
                while (avcodec_receive_frame(aDec, decFrame) >= 0) {
                    if (!pushFilteredAudio(decFrame)) {
                        writeFailed = true;
                    }
                    av_frame_unref(decFrame);
                }
            }
        }
        av_packet_unref(inPkt);
        if (writeFailed || (videoPastEnd && audioPastEnd)) {
            break;
        }
        if (onProgress && req.endMs > 0) {
            const int pct = std::clamp(static_cast<int>(pktMs * 95LL / std::max<std::int64_t>(1, req.endMs)), 0, 95);
            if (pct != lastPct) {
                lastPct = pct;
                onProgress(pct);
            }
        }
    }

    if (!cancelled && !writeFailed) {
        if (vDec != nullptr) {
            avcodec_send_packet(vDec, nullptr);
            while (avcodec_receive_frame(vDec, decFrame) >= 0) {
                if (!encodeVideoFrameIfInRange(decFrame)) {
                    writeFailed = true;
                }
                av_frame_unref(decFrame);
            }
            avcodec_send_frame(vEnc, nullptr);
            if (!drainEncoderPackets(vEnc, outFmt, outVStream, outPkt, lastVDts)) {
                writeFailed = true;
            }
        }
        if (aDec != nullptr) {
            avcodec_send_packet(aDec, nullptr);
            while (avcodec_receive_frame(aDec, decFrame) >= 0) {
                if (!pushFilteredAudio(decFrame)) {
                    writeFailed = true;
                }
                av_frame_unref(decFrame);
            }
            if (aBufSrc != nullptr) {
                av_buffersrc_add_frame_flags(aBufSrc, nullptr, 0);
                while (av_buffersink_get_frame(aBufSink, filtFrame) >= 0) {
                    const int curSize = av_audio_fifo_size(aFifo);
                    if (av_audio_fifo_realloc(aFifo, curSize + filtFrame->nb_samples) >= 0) {
                        av_audio_fifo_write(aFifo, reinterpret_cast<void**>(filtFrame->data), filtFrame->nb_samples);
                    }
                    av_frame_unref(filtFrame);
                }
            }
            if (!drainAudioFifo(true)) {
                writeFailed = true;
            }
            avcodec_send_frame(aEnc, nullptr);
            if (!drainEncoderPackets(aEnc, outFmt, outAStream, outPkt, lastADts)) {
                writeFailed = true;
            }
        }
    }

    av_packet_free(&inPkt);
    av_packet_free(&outPkt);
    av_frame_free(&decFrame);
    av_frame_free(&filtFrame);
    av_frame_free(&yuvFrame);

    if (cancelled) {
        cleanup(true);
        assignError(errorOut, "精准裁剪已取消");
        return false;
    }
    if (writeFailed || (encodedVideoFrames == 0 && encodedAudioFrames == 0)) {
        cleanup(true);
        assignError(errorOut, "精准裁剪失败或区间内无有效帧");
        return false;
    }
    if (av_write_trailer(outFmt) < 0) {
        cleanup(true);
        assignError(errorOut, "写入精准裁剪文件尾失败");
        return false;
    }
    cleanup(false);
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

struct InputSignature {
    int videoIdx = -1;
    int audioIdx = -1;
    AVCodecID vCodecId = AV_CODEC_ID_NONE;
    int width = 0;
    int height = 0;
    int pixFmt = -1;
    AVCodecID aCodecId = AV_CODEC_ID_NONE;
    int sampleRate = 0;
    int channels = 0;
    std::int64_t durationMs = 0;
};

InputSignature inspectSignature(AVFormatContext* fmt) {
    InputSignature sig;
    sig.videoIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    sig.audioIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (sig.videoIdx >= 0) {
        const AVCodecParameters* vp = fmt->streams[sig.videoIdx]->codecpar;
        sig.vCodecId = vp->codec_id;
        sig.width = vp->width;
        sig.height = vp->height;
        sig.pixFmt = vp->format;
    }
    if (sig.audioIdx >= 0) {
        const AVCodecParameters* ap = fmt->streams[sig.audioIdx]->codecpar;
        sig.aCodecId = ap->codec_id;
        sig.sampleRate = ap->sample_rate;
        sig.channels = ap->ch_layout.nb_channels;
    }
    sig.durationMs = computeDurationMs(fmt);
    return sig;
}

bool areSignaturesStreamCopyCompatible(const std::vector<InputSignature>& sigs) {
    if (sigs.size() < 2) {
        return false;
    }
    const InputSignature& base = sigs[0];
    for (std::size_t i = 1; i < sigs.size(); ++i) {
        const InputSignature& cur = sigs[i];
        if ((base.videoIdx >= 0) != (cur.videoIdx >= 0) || (base.audioIdx >= 0) != (cur.audioIdx >= 0)) {
            return false;
        }
        if (base.videoIdx >= 0 &&
            (base.vCodecId != cur.vCodecId || base.width != cur.width || base.height != cur.height ||
             base.pixFmt != cur.pixFmt)) {
            return false;
        }
        if (base.audioIdx >= 0 &&
            (base.aCodecId != cur.aCodecId || base.sampleRate != cur.sampleRate || base.channels != cur.channels)) {
            return false;
        }
    }
    return true;
}

bool mergeLossless(const std::vector<std::wstring>& inputPaths, const std::wstring& outputPath,
                   const MediaEditorEngine::ProgressCallback& onProgress, const std::atomic<bool>& cancelFlag,
                   std::string* errorOut) {
    AVFormatContext* firstIn = openValidatedInput(inputPaths[0], errorOut);
    if (firstIn == nullptr) {
        return false;
    }
    const InputSignature baseSig = inspectSignature(firstIn);

    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        avformat_close_input(&firstIn);
        assignError(errorOut, "无法创建合并输出封装上下文");
        return false;
    }

    AVStream* outV = nullptr;
    AVStream* outA = nullptr;
    if (baseSig.videoIdx >= 0) {
        outV = avformat_new_stream(outFmt, nullptr);
        avcodec_parameters_copy(outV->codecpar, firstIn->streams[baseSig.videoIdx]->codecpar);
        outV->codecpar->codec_tag = 0;
        outV->time_base = firstIn->streams[baseSig.videoIdx]->time_base;
    }
    if (baseSig.audioIdx >= 0) {
        outA = avformat_new_stream(outFmt, nullptr);
        avcodec_parameters_copy(outA->codecpar, firstIn->streams[baseSig.audioIdx]->codecpar);
        outA->codecpar->codec_tag = 0;
        outA->time_base = firstIn->streams[baseSig.audioIdx]->time_base;
    }
    avformat_close_input(&firstIn);

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
        avformat_free_context(outFmt);
        assignError(errorOut, "无法打开合并输出文件");
        return false;
    }
    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(outFmt, &muxOpts) < 0) {
        av_dict_free(&muxOpts);
        if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
            avio_closep(&outFmt->pb);
        }
        avformat_free_context(outFmt);
        ::DeleteFileW(outputPath.c_str());
        assignError(errorOut, "写入合并输出文件头失败");
        return false;
    }
    av_dict_free(&muxOpts);

    AVPacket* pkt = av_packet_alloc();
    std::int64_t offsetUs = 0;
    std::int64_t lastVDts = AV_NOPTS_VALUE;
    std::int64_t lastADts = AV_NOPTS_VALUE;
    bool ok = true;

    for (std::size_t segIdx = 0; segIdx < inputPaths.size() && ok; ++segIdx) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "合并已取消");
            ok = false;
            break;
        }
        AVFormatContext* inFmt = openValidatedInput(inputPaths[segIdx], errorOut);
        if (inFmt == nullptr) {
            ok = false;
            break;
        }
        const InputSignature sig = inspectSignature(inFmt);
        std::int64_t segMaxUs = 0;
        std::int64_t segMinUs = std::numeric_limits<std::int64_t>::max();
        bool haveBase = false;

        while (av_read_frame(inFmt, pkt) >= 0) {
            if (cancelFlag.load(std::memory_order_acquire)) {
                assignError(errorOut, "合并已取消");
                ok = false;
                av_packet_unref(pkt);
                break;
            }
            AVStream* outSt = nullptr;
            std::int64_t* lastDtsPtr = nullptr;
            if (pkt->stream_index == sig.videoIdx && outV != nullptr) {
                outSt = outV;
                lastDtsPtr = &lastVDts;
            } else if (pkt->stream_index == sig.audioIdx && outA != nullptr) {
                outSt = outA;
                lastDtsPtr = &lastADts;
            } else {
                av_packet_unref(pkt);
                continue;
            }
            AVStream* inSt = inFmt->streams[pkt->stream_index];
            const std::int64_t rawTs = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
            const std::int64_t pktUs =
                (rawTs != AV_NOPTS_VALUE) ? av_rescale_q(rawTs, inSt->time_base, AVRational{1, AV_TIME_BASE}) : 0;
            if (!haveBase) {
                segMinUs = std::max<std::int64_t>(0, pktUs);
                haveBase = true;
            }
            const std::int64_t relUs = std::max<std::int64_t>(0, pktUs - segMinUs);
            const std::int64_t durUs =
                (pkt->duration > 0) ? av_rescale_q(pkt->duration, inSt->time_base, AVRational{1, AV_TIME_BASE}) : 0;
            segMaxUs = std::max(segMaxUs, relUs + durUs);

            const std::int64_t outUs = offsetUs + relUs;
            const std::int64_t outTs = av_rescale_q(outUs, AVRational{1, AV_TIME_BASE}, outSt->time_base);
            pkt->dts = outTs;
            pkt->pts = outTs;
            if (pkt->duration > 0) {
                pkt->duration = av_rescale_q(pkt->duration, inSt->time_base, outSt->time_base);
            }
            if (*lastDtsPtr != AV_NOPTS_VALUE && pkt->dts <= *lastDtsPtr) {
                pkt->dts = *lastDtsPtr + 1;
            }
            if (pkt->pts < pkt->dts) {
                pkt->pts = pkt->dts;
            }
            *lastDtsPtr = pkt->dts;
            pkt->stream_index = outSt->index;
            pkt->pos = -1;

            if (av_interleaved_write_frame(outFmt, pkt) < 0) {
                assignError(errorOut, "写入合并数据包失败");
                ok = false;
                av_packet_unref(pkt);
                break;
            }
            av_packet_unref(pkt);
        }
        avformat_close_input(&inFmt);

        offsetUs += std::max(segMaxUs, sig.durationMs * 1000LL);
        if (onProgress) {
            onProgress(static_cast<int>((segIdx + 1) * 95 / inputPaths.size()));
        }
    }

    av_packet_free(&pkt);
    if (ok && av_write_trailer(outFmt) < 0) {
        assignError(errorOut, "写入合并文件尾失败");
        ok = false;
    }
    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        avio_closep(&outFmt->pb);
    }
    avformat_free_context(outFmt);
    if (!ok) {
        ::DeleteFileW(outputPath.c_str());
        return false;
    }
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

// 异参数自适应重编码合并：统一缩放至首段分辨率 + 统一 48kHz 立体声 AAC，保证不同分辨率/容器 100% 合并成功
bool mergeTranscode(const std::vector<std::wstring>& inputPaths, const std::wstring& outputPath,
                    const MediaEditorEngine::ProgressCallback& onProgress, const std::atomic<bool>& cancelFlag,
                    std::string* errorOut) {
    AVFormatContext* firstIn = openValidatedInput(inputPaths[0], errorOut);
    if (firstIn == nullptr) {
        return false;
    }
    const InputSignature baseSig = inspectSignature(firstIn);
    const int baseVIdx = baseSig.videoIdx;
    int targetFps = 30;
    if (baseVIdx >= 0) {
        const AVRational fr = av_guess_frame_rate(firstIn, firstIn->streams[baseVIdx], nullptr);
        if (fr.num > 0 && fr.den > 0) {
            targetFps = std::clamp(static_cast<int>(std::lround(av_q2d(fr))), 1, 120);
        }
    }
    avformat_close_input(&firstIn);

    bool anyHasVideo = baseSig.videoIdx >= 0;
    bool anyHasAudio = baseSig.audioIdx >= 0;
    int targetW = baseSig.width;
    int targetH = baseSig.height;
    for (std::size_t i = 1; i < inputPaths.size(); ++i) {
        AVFormatContext* probe = openValidatedInput(inputPaths[i], errorOut);
        if (probe == nullptr) {
            return false;
        }
        const InputSignature sig = inspectSignature(probe);
        if (sig.videoIdx >= 0) {
            anyHasVideo = true;
            if (targetW <= 0 || targetH <= 0) {
                targetW = sig.width;
                targetH = sig.height;
            }
        }
        if (sig.audioIdx >= 0) {
            anyHasAudio = true;
        }
        avformat_close_input(&probe);
    }

    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        assignError(errorOut, "无法创建重编码合并输出上下文");
        return false;
    }
    const bool globalHeader = (outFmt->oformat->flags & AVFMT_GLOBALHEADER) != 0;

    AVCodecContext* vEnc = nullptr;
    AVStream* outV = nullptr;
    AVCodecContext* aEnc = nullptr;
    AVStream* outA = nullptr;
    AVAudioFifo* aFifo = nullptr;

    const auto cleanup = [&](bool deleteFile) {
        if (aFifo != nullptr) {
            av_audio_fifo_free(aFifo);
        }
        if (vEnc != nullptr) {
            avcodec_free_context(&vEnc);
        }
        if (aEnc != nullptr) {
            avcodec_free_context(&aEnc);
        }
        if (outFmt != nullptr) {
            if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && outFmt->pb != nullptr) {
                avio_closep(&outFmt->pb);
            }
            avformat_free_context(outFmt);
        }
        if (deleteFile) {
            ::DeleteFileW(outputPath.c_str());
        }
    };

    if (anyHasVideo) {
        vEnc = openH264VideoEncoder(std::max(2, targetW), std::max(2, targetH), targetFps, globalHeader);
        if (vEnc == nullptr) {
            assignError(errorOut, "打开合并视频编码器失败");
            cleanup(false);
            return false;
        }
        outV = avformat_new_stream(outFmt, nullptr);
        avcodec_parameters_from_context(outV->codecpar, vEnc);
        outV->time_base = vEnc->time_base;
    }
    if (anyHasAudio) {
        aEnc = openAacAudioEncoder(globalHeader);
        if (aEnc == nullptr) {
            assignError(errorOut, "打开合并音频编码器失败");
            cleanup(false);
            return false;
        }
        outA = avformat_new_stream(outFmt, nullptr);
        avcodec_parameters_from_context(outA->codecpar, aEnc);
        outA->time_base = aEnc->time_base;
        aFifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, kTargetAudioChannels, 4096);
    }

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
        assignError(errorOut, "无法打开合并输出文件");
        cleanup(false);
        return false;
    }
    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(outFmt, &muxOpts) < 0) {
        av_dict_free(&muxOpts);
        assignError(errorOut, "写入合并文件头失败");
        cleanup(true);
        return false;
    }
    av_dict_free(&muxOpts);

    AVPacket* inPkt = av_packet_alloc();
    AVPacket* outPkt = av_packet_alloc();
    AVFrame* decFrame = av_frame_alloc();
    AVFrame* yuvFrame = nullptr;
    if (vEnc != nullptr) {
        yuvFrame = av_frame_alloc();
        yuvFrame->format = vEnc->pix_fmt;
        yuvFrame->width = vEnc->width;
        yuvFrame->height = vEnc->height;
        av_frame_get_buffer(yuvFrame, 32);
    }

    std::int64_t lastVDts = AV_NOPTS_VALUE;
    std::int64_t lastADts = AV_NOPTS_VALUE;
    std::int64_t vOffsetMs = 0;
    std::int64_t lastVPtsMs = -1;
    std::int64_t audioNextSamples = 0;
    bool ok = true;

    const auto drainFifo = [&](bool flushAll) -> bool {
        if (aEnc == nullptr || aFifo == nullptr || outA == nullptr) {
            return true;
        }
        const int frameSize = aEnc->frame_size > 0 ? aEnc->frame_size : 1024;
        while (av_audio_fifo_size(aFifo) >= frameSize || (flushAll && av_audio_fifo_size(aFifo) > 0)) {
            const int take = std::min(av_audio_fifo_size(aFifo), frameSize);
            AVFrame* encFrame = av_frame_alloc();
            encFrame->nb_samples = take;
            encFrame->format = aEnc->sample_fmt;
            encFrame->sample_rate = aEnc->sample_rate;
            av_channel_layout_copy(&encFrame->ch_layout, &aEnc->ch_layout);
            av_frame_get_buffer(encFrame, 0);
            av_audio_fifo_read(aFifo, reinterpret_cast<void**>(encFrame->data), take);
            encFrame->pts = audioNextSamples;
            audioNextSamples += take;
            const int sres = avcodec_send_frame(aEnc, encFrame);
            av_frame_free(&encFrame);
            if (sres < 0 || !drainEncoderPackets(aEnc, outFmt, outA, outPkt, lastADts)) {
                return false;
            }
        }
        return true;
    };

    for (std::size_t segIdx = 0; segIdx < inputPaths.size() && ok; ++segIdx) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "合并已取消");
            ok = false;
            break;
        }
        AVFormatContext* inFmt = openValidatedInput(inputPaths[segIdx], errorOut);
        if (inFmt == nullptr) {
            ok = false;
            break;
        }
        const InputSignature sig = inspectSignature(inFmt);
        AVCodecContext* vDec = nullptr;
        AVCodecContext* aDec = nullptr;
        SwsContext* sws = nullptr;
        SwrContext* swr = nullptr;

        if (sig.videoIdx >= 0 && vEnc != nullptr) {
            const AVCodec* dec = avcodec_find_decoder(inFmt->streams[sig.videoIdx]->codecpar->codec_id);
            if (dec != nullptr) {
                vDec = avcodec_alloc_context3(dec);
                avcodec_parameters_to_context(vDec, inFmt->streams[sig.videoIdx]->codecpar);
                if (avcodec_open2(vDec, dec, nullptr) < 0) {
                    avcodec_free_context(&vDec);
                }
            }
        }
        if (sig.audioIdx >= 0 && aEnc != nullptr) {
            const AVCodec* dec = avcodec_find_decoder(inFmt->streams[sig.audioIdx]->codecpar->codec_id);
            if (dec != nullptr) {
                aDec = avcodec_alloc_context3(dec);
                avcodec_parameters_to_context(aDec, inFmt->streams[sig.audioIdx]->codecpar);
                if (avcodec_open2(aDec, dec, nullptr) >= 0) {
                    AVChannelLayout outLayout{};
                    av_channel_layout_default(&outLayout, kTargetAudioChannels);
                    AVChannelLayout inLayout{};
                    if (aDec->ch_layout.nb_channels > 0) {
                        av_channel_layout_copy(&inLayout, &aDec->ch_layout);
                    } else {
                        av_channel_layout_default(&inLayout,
                                                  std::max(1, inFmt->streams[sig.audioIdx]->codecpar->ch_layout.nb_channels));
                    }
                    if (swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_FLTP, kTargetAudioRate, &inLayout,
                                            aDec->sample_fmt, aDec->sample_rate, 0, nullptr) >= 0) {
                        swr_init(swr);
                    }
                    av_channel_layout_uninit(&outLayout);
                    av_channel_layout_uninit(&inLayout);
                } else {
                    avcodec_free_context(&aDec);
                }
            }
        }

        std::int64_t segMaxVMsec = 0;
        std::int64_t segMinVMsec = -1;
        std::int64_t segAudioSamplesWritten = 0;

        const auto handleVideo = [&](AVFrame* vf) -> bool {
            const AVRational tb = inFmt->streams[sig.videoIdx]->time_base;
            const std::int64_t raw = (vf->best_effort_timestamp != AV_NOPTS_VALUE) ? vf->best_effort_timestamp : vf->pts;
            const std::int64_t ms = (raw != AV_NOPTS_VALUE) ? av_rescale_q(raw, tb, AVRational{1, 1000}) : 0;
            if (segMinVMsec < 0) {
                segMinVMsec = ms;
            }
            const std::int64_t relMs = std::max<std::int64_t>(0, ms - segMinVMsec);
            segMaxVMsec = std::max(segMaxVMsec, relMs);
            std::int64_t outPts = vOffsetMs + relMs;
            if (outPts <= lastVPtsMs) {
                outPts = lastVPtsMs + 1;
            }
            lastVPtsMs = outPts;
            av_frame_make_writable(yuvFrame);
            if (sws == nullptr) {
                sws = sws_getContext(vf->width, vf->height, static_cast<AVPixelFormat>(vf->format), vEnc->width,
                                     vEnc->height, vEnc->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
            }
            if (sws == nullptr) {
                return false;
            }
            sws_scale(sws, vf->data, vf->linesize, 0, vf->height, yuvFrame->data, yuvFrame->linesize);
            yuvFrame->pts = outPts;
            return avcodec_send_frame(vEnc, yuvFrame) >= 0 &&
                   drainEncoderPackets(vEnc, outFmt, outV, outPkt, lastVDts);
        };

        const auto handleAudio = [&](AVFrame* af) -> bool {
            if (swr == nullptr || aFifo == nullptr) {
                return true;
            }
            const int maxOut = static_cast<int>(av_rescale_rnd(
                swr_get_delay(swr, aDec->sample_rate) + af->nb_samples, kTargetAudioRate, aDec->sample_rate, AV_ROUND_UP));
            if (maxOut <= 0) {
                return true;
            }
            AVFrame* tmp = av_frame_alloc();
            tmp->nb_samples = maxOut;
            tmp->format = AV_SAMPLE_FMT_FLTP;
            av_channel_layout_default(&tmp->ch_layout, kTargetAudioChannels);
            av_frame_get_buffer(tmp, 0);
            const int converted =
                swr_convert(swr, tmp->data, maxOut, const_cast<const std::uint8_t**>(af->extended_data), af->nb_samples);
            bool res = true;
            if (converted > 0) {
                const int cur = av_audio_fifo_size(aFifo);
                if (av_audio_fifo_realloc(aFifo, cur + converted) >= 0) {
                    av_audio_fifo_write(aFifo, reinterpret_cast<void**>(tmp->data), converted);
                    segAudioSamplesWritten += converted;
                    res = drainFifo(false);
                }
            }
            av_frame_free(&tmp);
            return res;
        };

        while (av_read_frame(inFmt, inPkt) >= 0 && ok) {
            if (cancelFlag.load(std::memory_order_acquire)) {
                assignError(errorOut, "合并已取消");
                ok = false;
                av_packet_unref(inPkt);
                break;
            }
            if (inPkt->stream_index == sig.videoIdx && vDec != nullptr) {
                if (avcodec_send_packet(vDec, inPkt) >= 0) {
                    while (avcodec_receive_frame(vDec, decFrame) >= 0) {
                        if (!handleVideo(decFrame)) {
                            ok = false;
                        }
                        av_frame_unref(decFrame);
                    }
                }
            } else if (inPkt->stream_index == sig.audioIdx && aDec != nullptr) {
                if (avcodec_send_packet(aDec, inPkt) >= 0) {
                    while (avcodec_receive_frame(aDec, decFrame) >= 0) {
                        if (!handleAudio(decFrame)) {
                            ok = false;
                        }
                        av_frame_unref(decFrame);
                    }
                }
            }
            av_packet_unref(inPkt);
        }

        if (ok && vDec != nullptr) {
            avcodec_send_packet(vDec, nullptr);
            while (avcodec_receive_frame(vDec, decFrame) >= 0) {
                if (!handleVideo(decFrame)) {
                    ok = false;
                }
                av_frame_unref(decFrame);
            }
        }
        if (ok && aDec != nullptr) {
            avcodec_send_packet(aDec, nullptr);
            while (avcodec_receive_frame(aDec, decFrame) >= 0) {
                if (!handleAudio(decFrame)) {
                    ok = false;
                }
                av_frame_unref(decFrame);
            }
        }

        const std::int64_t segDurationMs = std::max(segMaxVMsec + (1000 / targetFps), sig.durationMs);
        // 若全局有音轨但本段无音轨，补等长静音保持后续段音画对齐
        if (ok && aEnc != nullptr && aFifo != nullptr && sig.audioIdx < 0 && segDurationMs > 0) {
            const std::int64_t silenceSamples = (segDurationMs * kTargetAudioRate) / 1000;
            std::vector<float> zeros(1024, 0.0f);
            void* zeroPlanes[2] = {zeros.data(), zeros.data()};
            std::int64_t remain = silenceSamples;
            while (remain > 0 && ok) {
                const int chunk = static_cast<int>(std::min<std::int64_t>(remain, 1024));
                const int cur = av_audio_fifo_size(aFifo);
                av_audio_fifo_realloc(aFifo, cur + chunk);
                av_audio_fifo_write(aFifo, zeroPlanes, chunk);
                remain -= chunk;
                ok = drainFifo(false);
            }
        }
        vOffsetMs += std::max<std::int64_t>(segDurationMs, (segAudioSamplesWritten * 1000LL) / kTargetAudioRate);

        if (sws != nullptr) {
            sws_freeContext(sws);
        }
        if (swr != nullptr) {
            swr_free(&swr);
        }
        if (vDec != nullptr) {
            avcodec_free_context(&vDec);
        }
        if (aDec != nullptr) {
            avcodec_free_context(&aDec);
        }
        avformat_close_input(&inFmt);

        if (onProgress) {
            onProgress(static_cast<int>((segIdx + 1) * 95 / inputPaths.size()));
        }
    }

    if (ok) {
        if (vEnc != nullptr) {
            avcodec_send_frame(vEnc, nullptr);
            ok = drainEncoderPackets(vEnc, outFmt, outV, outPkt, lastVDts);
        }
        if (ok && aEnc != nullptr) {
            ok = drainFifo(true);
            if (ok) {
                avcodec_send_frame(aEnc, nullptr);
                ok = drainEncoderPackets(aEnc, outFmt, outA, outPkt, lastADts);
            }
        }
    }

    av_packet_free(&inPkt);
    av_packet_free(&outPkt);
    av_frame_free(&decFrame);
    av_frame_free(&yuvFrame);

    if (ok && av_write_trailer(outFmt) < 0) {
        assignError(errorOut, "写入重编码合并文件尾失败");
        ok = false;
    }
    cleanup(!ok);
    if (ok && onProgress) {
        onProgress(100);
    }
    return ok;
}

}  // namespace

bool MediaEditorEngine::trim(const TrimRequest& request, const ProgressCallback& onProgress,
                             const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    if (request.startMs < 0 || request.endMs <= request.startMs) {
        assignError(errorOut, "裁剪时间区间非法（要求 0 <= startMs < endMs）");
        return false;
    }
    if (!validateOutputPath(request.outputPath, errorOut)) {
        return false;
    }
    AVFormatContext* inFmt = openValidatedInput(request.inputPath, errorOut);
    if (inFmt == nullptr) {
        return false;
    }
    const bool ok = request.losslessStreamCopy ? trimLossless(inFmt, request, onProgress, cancelFlag, errorOut)
                                               : trimPrecise(inFmt, request, onProgress, cancelFlag, errorOut);
    avformat_close_input(&inFmt);
    return ok;
}

bool MediaEditorEngine::split(const SplitRequest& request, std::vector<std::wstring>& outFiles,
                              const ProgressCallback& onProgress, const std::atomic<bool>& cancelFlag,
                              std::string* errorOut) {
    outFiles.clear();
    if (request.outputDir.empty()) {
        assignError(errorOut, "拆分输出目录为空");
        return false;
    }
    AVFormatContext* probe = openValidatedInput(request.inputPath, errorOut);
    if (probe == nullptr) {
        return false;
    }
    const std::int64_t totalMs = computeDurationMs(probe);
    avformat_close_input(&probe);
    if (totalMs <= 0) {
        assignError(errorOut, "无法获取输入视频时长");
        return false;
    }

    std::vector<std::pair<std::int64_t, std::int64_t>> segments;
    if (!request.intervalsMs.empty()) {
        for (const auto& iv : request.intervalsMs) {
            if (iv.first >= 0 && iv.second > iv.first) {
                segments.push_back(iv);
            }
        }
    } else {
        std::vector<std::int64_t> pts;
        for (std::int64_t p : request.splitPointsMs) {
            if (p > 0 && p < totalMs) {
                pts.push_back(p);
            }
        }
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
        if (pts.empty()) {
            assignError(errorOut, "请至少设置一个位于 (0, 总时长) 内的有效切点");
            return false;
        }
        std::int64_t prev = 0;
        for (std::int64_t p : pts) {
            segments.emplace_back(prev, p);
            prev = p;
        }
        segments.emplace_back(prev, totalMs);
    }
    if (segments.empty()) {
        assignError(errorOut, "没有有效的拆分区间");
        return false;
    }

    // 解析默认基名与扩展名
    std::wstring stem = request.baseName;
    std::wstring ext = L".mp4";
    const std::size_t slash = request.inputPath.find_last_of(L"\\/");
    const std::wstring fileName = (slash == std::wstring::npos) ? request.inputPath : request.inputPath.substr(slash + 1);
    const std::size_t dot = fileName.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        ext = fileName.substr(dot);
        if (stem.empty()) {
            stem = fileName.substr(0, dot);
        }
    } else if (stem.empty()) {
        stem = fileName;
    }
    std::wstring dir = request.outputDir;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }

    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "拆分已取消");
            return false;
        }
        wchar_t partSuffix[32] = {};
        swprintf_s(partSuffix, L"_part%zu", i + 1);
        const std::wstring outPath = dir + L"\\" + stem + partSuffix + ext;
        TrimRequest trimReq;
        trimReq.inputPath = request.inputPath;
        trimReq.outputPath = outPath;
        trimReq.startMs = segments[i].first;
        trimReq.endMs = segments[i].second;
        trimReq.losslessStreamCopy = request.losslessStreamCopy;

        const std::size_t totalSegs = segments.size();
        const bool segOk = trim(
            trimReq,
            [&](int subPct) {
                if (onProgress) {
                    const int overall = static_cast<int>((i * 100u + static_cast<std::size_t>(subPct)) / totalSegs);
                    onProgress(std::clamp(overall, 0, 99));
                }
            },
            cancelFlag, errorOut);
        if (!segOk) {
            return false;
        }
        outFiles.push_back(outPath);
    }
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

bool MediaEditorEngine::merge(const MergeRequest& request, const ProgressCallback& onProgress,
                              const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    if (request.inputPaths.size() < 2) {
        assignError(errorOut, "多段合并至少需要选择 2 个输入文件");
        return false;
    }
    if (!validateOutputPath(request.outputPath, errorOut)) {
        return false;
    }

    std::vector<InputSignature> sigs;
    sigs.reserve(request.inputPaths.size());
    for (const std::wstring& path : request.inputPaths) {
        AVFormatContext* fmt = openValidatedInput(path, errorOut);
        if (fmt == nullptr) {
            return false;
        }
        sigs.push_back(inspectSignature(fmt));
        avformat_close_input(&fmt);
    }

    if (areSignaturesStreamCopyCompatible(sigs)) {
        return mergeLossless(request.inputPaths, request.outputPath, onProgress, cancelFlag, errorOut);
    }
    return mergeTranscode(request.inputPaths, request.outputPath, onProgress, cancelFlag, errorOut);
}

bool MediaEditorEngine::exportTimeline(const TimelineExportRequest& request, const ProgressCallback& onProgress,
                                       const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    if (request.clips.empty()) {
        assignError(errorOut, "时间轴没有可导出的有效片段");
        return false;
    }
    if (!validateOutputPath(request.outputPath, errorOut)) {
        return false;
    }

    struct ResolvedClip {
        std::wstring inputPath;
        std::int64_t startMs = 0;
        std::int64_t endMs = 0;
        std::int64_t totalMs = 0;
    };
    std::vector<ResolvedClip> resolved;
    resolved.reserve(request.clips.size());
    for (const TimelineClipSpec& clip : request.clips) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "导出已取消");
            return false;
        }
        AVFormatContext* fmt = openValidatedInput(clip.inputPath, errorOut);
        if (fmt == nullptr) {
            return false;
        }
        const std::int64_t totalMs = computeDurationMs(fmt);
        avformat_close_input(&fmt);
        if (totalMs <= 0) {
            assignError(errorOut, "无法获取时间轴片段时长");
            return false;
        }
        const std::int64_t startMs = std::max<std::int64_t>(0, clip.startMs);
        const std::int64_t endMs =
            (clip.endMs <= 0 || clip.endMs > totalMs) ? totalMs : clip.endMs;
        if (endMs <= startMs) {
            assignError(errorOut, "时间轴片段区间非法（要求 0 <= startMs < endMs）");
            return false;
        }
        resolved.push_back(ResolvedClip{clip.inputPath, startMs, endMs, totalMs});
    }

    // 单片段直接走 trim（同样带 +faststart 与安全校验）
    if (resolved.size() == 1) {
        TrimRequest trimReq;
        trimReq.inputPath = resolved[0].inputPath;
        trimReq.outputPath = request.outputPath;
        trimReq.startMs = resolved[0].startMs;
        trimReq.endMs = resolved[0].endMs;
        trimReq.losslessStreamCopy = request.losslessPreferred;
        std::string trimErr;
        if (trim(trimReq, onProgress, cancelFlag, &trimErr)) {
            return true;
        }
        // 若无损模式因短区间无关键帧失败，自动降级为精准重编码裁剪
        if (request.losslessPreferred && !cancelFlag.load(std::memory_order_acquire)) {
            trimReq.losslessStreamCopy = false;
            return trim(trimReq, onProgress, cancelFlag, errorOut);
        }
        assignError(errorOut, trimErr);
        return false;
    }

    // 多片段：在输出目录生成带进程隔离后缀的临时子片段，RAII 确保任何退出路径都清理干净
    std::wstring outDir;
    const std::size_t slash = request.outputPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        outDir = request.outputPath.substr(0, slash);
    } else {
        outDir = L".";
    }

    std::vector<std::wstring> tempFiles;
    struct TempFileCleaner {
        std::vector<std::wstring>& files;
        ~TempFileCleaner() {
            for (const std::wstring& path : files) {
                ::DeleteFileW(path.c_str());
            }
        }
    } cleaner{tempFiles};

    std::vector<std::wstring> mergeInputs;
    mergeInputs.reserve(resolved.size());
    const unsigned long pid = ::GetCurrentProcessId();
    const unsigned long long tick = ::GetTickCount64();

    for (std::size_t i = 0; i < resolved.size(); ++i) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "导出已取消");
            return false;
        }
        const ResolvedClip& rc = resolved[i];
        const bool isFullRange = (rc.startMs <= 30 && rc.endMs >= rc.totalMs - 30);
        if (isFullRange && request.losslessPreferred) {
            mergeInputs.push_back(rc.inputPath);
            if (onProgress) {
                const int pct = static_cast<int>(((i + 1) * 65u) / resolved.size());
                onProgress(std::clamp(pct, 0, 65));
            }
            continue;
        }

        wchar_t tempName[128] = {};
        swprintf_s(tempName, L"\\.wpsrec_tl_%lu_%llu_%zu.mp4", pid, tick, i);
        const std::wstring tempPath = outDir + tempName;
        tempFiles.push_back(tempPath);

        TrimRequest subReq;
        subReq.inputPath = rc.inputPath;
        subReq.outputPath = tempPath;
        subReq.startMs = rc.startMs;
        subReq.endMs = rc.endMs;
        subReq.losslessStreamCopy = request.losslessPreferred;

        const std::size_t totalClips = resolved.size();
        const auto subProgress = [&](int subPct) {
            if (onProgress) {
                const int overall = static_cast<int>(
                    ((i * 100u + static_cast<std::size_t>(std::clamp(subPct, 0, 100))) * 65u) /
                    (totalClips * 100u));
                onProgress(std::clamp(overall, 0, 65));
            }
        };

        std::string subErr;
        bool subOk = trim(subReq, subProgress, cancelFlag, &subErr);
        if (!subOk && request.losslessPreferred && !cancelFlag.load(std::memory_order_acquire)) {
            subReq.losslessStreamCopy = false;
            subErr.clear();
            subOk = trim(subReq, subProgress, cancelFlag, &subErr);
        }
        if (!subOk) {
            assignError(errorOut, subErr.empty() ? "时间轴子片段裁剪失败" : subErr);
            return false;
        }
        mergeInputs.push_back(tempPath);
    }

    MergeRequest mergeReq;
    mergeReq.inputPaths = std::move(mergeInputs);
    mergeReq.outputPath = request.outputPath;
    const bool merged = merge(
        mergeReq,
        [&](int mergePct) {
            if (onProgress) {
                const int overall = 65 + (std::clamp(mergePct, 0, 100) * 35) / 100;
                onProgress(std::clamp(overall, 65, 100));
            }
        },
        cancelFlag, errorOut);
    if (merged && onProgress) {
        onProgress(100);
    }
    return merged;
}

namespace {

// 纯 Win32 GDI 32 位 DIB 抗锯齿字幕光栅化与缓存器（零 Qt、零第三方字体库依赖、100% Win7 SP1 原生）
class SubtitleOverlayRasterizer {
public:
    void blendOntoYuv420p(AVFrame* yuvFrame, const std::string& utf8Text, int requestedFontPx) {
        if (yuvFrame == nullptr || yuvFrame->format != AV_PIX_FMT_YUV420P || yuvFrame->width <= 0 ||
            yuvFrame->height <= 0 || utf8Text.empty()) {
            return;
        }
        const int videoW = yuvFrame->width;
        const int videoH = yuvFrame->height;
        const int fontPx = (requestedFontPx > 0) ? std::clamp(requestedFontPx, 14, 96)
                                                 : std::clamp(videoH * 48 / 1000, 18, 56);
        if (m_cachedText != utf8Text || m_cachedVideoW != videoW || m_cachedVideoH != videoH ||
            m_cachedFontPx != fontPx) {
            rasterizePill(utf8Text, videoW, videoH, fontPx);
        }
        if (m_pillBgra.empty() || m_pillW <= 0 || m_pillH <= 0) {
            return;
        }
        if (av_frame_make_writable(yuvFrame) < 0) {
            return;
        }

        const int bottomMargin = std::max(14, videoH * 6 / 100);
        const int dstX = std::clamp((videoW - m_pillW) / 2, 0, std::max(0, videoW - m_pillW));
        const int dstY = std::clamp(videoH - m_pillH - bottomMargin, 0, std::max(0, videoH - m_pillH));
        const int copyW = std::min(m_pillW, videoW - dstX);
        const int copyH = std::min(m_pillH, videoH - dstY);
        if (copyW <= 0 || copyH <= 0) {
            return;
        }

        // 1. 逐像素融合 Y 平面（BT.601 studio range，精确保留抗锯齿字体边缘与半透明圆角底框）
        for (int py = 0; py < copyH; ++py) {
            std::uint8_t* yRow = yuvFrame->data[0] + static_cast<std::size_t>(dstY + py) * yuvFrame->linesize[0];
            const std::uint8_t* srcRow =
                m_pillBgra.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(m_pillW) * 4u;
            for (int px = 0; px < copyW; ++px) {
                const int a = srcRow[static_cast<std::size_t>(px) * 4u + 3u];
                if (a <= 0) {
                    continue;
                }
                const int b = srcRow[static_cast<std::size_t>(px) * 4u + 0u];
                const int g = srcRow[static_cast<std::size_t>(px) * 4u + 1u];
                const int r = srcRow[static_cast<std::size_t>(px) * 4u + 2u];
                const int srcY = std::clamp(16 + ((66 * r + 129 * g + 25 * b + 128) >> 8), 16, 235);
                const int x = dstX + px;
                if (a >= 255) {
                    yRow[x] = static_cast<std::uint8_t>(srcY);
                } else {
                    yRow[x] = static_cast<std::uint8_t>((srcY * a + static_cast<int>(yRow[x]) * (255 - a) + 127) / 255);
                }
            }
        }

        // 2. 按 2x2 色度块融合 U/V 平面（仅在胶囊区域内计算，外部原画零损耗）
        const int uvStartX = (dstX / 2) * 2;
        const int uvStartY = (dstY / 2) * 2;
        const int uvEndX = std::min(videoW, dstX + copyW);
        const int uvEndY = std::min(videoH, dstY + copyH);
        for (int y = uvStartY; y < uvEndY; y += 2) {
            std::uint8_t* uRow = yuvFrame->data[1] + static_cast<std::size_t>(y / 2) * yuvFrame->linesize[1];
            std::uint8_t* vRow = yuvFrame->data[2] + static_cast<std::size_t>(y / 2) * yuvFrame->linesize[2];
            for (int x = uvStartX; x < uvEndX; x += 2) {
                int sumR = 0;
                int sumG = 0;
                int sumB = 0;
                int sumA = 0;
                int samples = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    const int py = (y + dy) - dstY;
                    if (py < 0 || py >= copyH) {
                        continue;
                    }
                    const std::uint8_t* srcRow =
                        m_pillBgra.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(m_pillW) * 4u;
                    for (int dx = 0; dx < 2; ++dx) {
                        const int px = (x + dx) - dstX;
                        if (px < 0 || px >= copyW) {
                            continue;
                        }
                        const int a = srcRow[static_cast<std::size_t>(px) * 4u + 3u];
                        sumB += srcRow[static_cast<std::size_t>(px) * 4u + 0u] * a;
                        sumG += srcRow[static_cast<std::size_t>(px) * 4u + 1u] * a;
                        sumR += srcRow[static_cast<std::size_t>(px) * 4u + 2u] * a;
                        sumA += a;
                        ++samples;
                    }
                }
                if (samples == 0 || sumA <= 0) {
                    continue;
                }
                const int avgA = std::clamp(sumA / samples, 0, 255);
                const int r = sumR / sumA;
                const int g = sumG / sumA;
                const int b = sumB / sumA;
                const int srcU = std::clamp(128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8), 16, 240);
                const int srcV = std::clamp(128 + ((112 * r - 94 * g - 18 * b + 128) >> 8), 16, 240);
                const int cx = x / 2;
                uRow[cx] =
                    static_cast<std::uint8_t>((srcU * avgA + static_cast<int>(uRow[cx]) * (255 - avgA) + 127) / 255);
                vRow[cx] =
                    static_cast<std::uint8_t>((srcV * avgA + static_cast<int>(vRow[cx]) * (255 - avgA) + 127) / 255);
            }
        }
    }

private:
    void rasterizePill(const std::string& utf8Text, int videoW, int videoH, int fontPx) {
        m_cachedText = utf8Text;
        m_cachedVideoW = videoW;
        m_cachedVideoH = videoH;
        m_cachedFontPx = fontPx;
        m_pillBgra.clear();
        m_pillW = 0;
        m_pillH = 0;

        const std::wstring wide = utf8ToWide(utf8Text);
        if (wide.empty()) {
            return;
        }

        HDC memDc = ::CreateCompatibleDC(nullptr);
        if (memDc == nullptr) {
            return;
        }
        HFONT font = ::CreateFontW(-fontPx, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                   L"Microsoft YaHei UI");
        if (font == nullptr) {
            font = ::CreateFontW(-fontPx, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"SimHei");
        }
        if (font == nullptr) {
            ::DeleteDC(memDc);
            return;
        }
        HGDIOBJ oldFont = ::SelectObject(memDc, font);

        const int padX = std::clamp(fontPx * 7 / 10, 12, 28);
        const int padY = std::clamp(fontPx * 35 / 100, 6, 16);
        const int maxTextW = std::max(80, videoW - std::max(32, videoW / 10) - padX * 2);

        RECT measure = {0, 0, maxTextW, 0};
        ::DrawTextW(memDc, wide.c_str(), static_cast<int>(wide.size()), &measure,
                    DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        const int textW = std::clamp<int>(measure.right - measure.left + 4, 1, maxTextW);
        const int textH = std::clamp<int>(measure.bottom - measure.top + 4, 1, std::max(24, videoH / 2));

        const int pillW = std::min(videoW - 8, textW + padX * 2);
        const int pillH = std::min(videoH - 8, textH + padY * 2);
        if (pillW <= 4 || pillH <= 4) {
            ::SelectObject(memDc, oldFont);
            ::DeleteObject(font);
            ::DeleteDC(memDc);
            return;
        }

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = pillW;
        bmi.bmiHeader.biHeight = -pillH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = ::CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dib == nullptr || bits == nullptr) {
            if (dib != nullptr) {
                ::DeleteObject(dib);
            }
            ::SelectObject(memDc, oldFont);
            ::DeleteObject(font);
            ::DeleteDC(memDc);
            return;
        }

        HGDIOBJ oldBmp = ::SelectObject(memDc, dib);
        std::memset(bits, 0, static_cast<std::size_t>(pillW) * static_cast<std::size_t>(pillH) * 4u);
        ::SetBkMode(memDc, TRANSPARENT);
        ::SetTextColor(memDc, RGB(255, 255, 255));

        RECT drawRect = {padX, padY, pillW - padX, pillH - padY};
        ::DrawTextW(memDc, wide.c_str(), static_cast<int>(wide.size()), &drawRect,
                    DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);

        m_pillBgra.assign(static_cast<std::size_t>(pillW) * static_cast<std::size_t>(pillH) * 4u, 0);
        const auto* mask = static_cast<const std::uint8_t*>(bits);
        const float radius = static_cast<float>(std::clamp(fontPx / 3, 6, 14));
        const float halfW = static_cast<float>(pillW) * 0.5f;
        const float halfH = static_cast<float>(pillH) * 0.5f;
        const float innerW = std::max(0.0f, halfW - radius);
        const float innerH = std::max(0.0f, halfH - radius);

        for (int y = 0; y < pillH; ++y) {
            for (int x = 0; x < pillW; ++x) {
                // 圆角胶囊符号距离抗锯齿背景遮罩
                const float qx = std::fabs((static_cast<float>(x) + 0.5f) - halfW) - innerW;
                const float qy = std::fabs((static_cast<float>(y) + 0.5f) - halfH) - innerH;
                const float outside = std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) +
                                                std::max(qy, 0.0f) * std::max(qy, 0.0f));
                const float sdf = outside + std::min(std::max(qx, qy), 0.0f) - radius;
                const float pillCov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                const int bgA = static_cast<int>(pillCov * 204.0f + 0.5f);

                const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(pillW) +
                                         static_cast<std::size_t>(x)) *
                                        4u;
                const int fgA = mask[idx + 2u];
                int shadowA = 0;
                if (x > 0 && y > 0) {
                    const std::size_t sIdx = (static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(pillW) +
                                              static_cast<std::size_t>(x - 1)) *
                                             4u;
                    shadowA = (mask[sIdx + 2u] * 140) / 255;
                }

                // 逐层 Alpha 合成：半透明深灰圆角底框 -> 轻微黑投影 -> 纯白粗体文字
                const int baseA = std::min(255, bgA + (shadowA * (255 - bgA)) / 255);
                const int baseR = (bgA > 0) ? (12 * bgA) / std::max(1, baseA) : 0;
                const int baseG = (bgA > 0) ? (16 * bgA) / std::max(1, baseA) : 0;
                const int baseB = (bgA > 0) ? (24 * bgA) / std::max(1, baseA) : 0;

                const int outA = fgA + (baseA * (255 - fgA)) / 255;
                if (outA <= 0) {
                    continue;
                }
                const int outR = (255 * fgA + baseR * (outA - fgA)) / outA;
                const int outG = (255 * fgA + baseG * (outA - fgA)) / outA;
                const int outB = (255 * fgA + baseB * (outA - fgA)) / outA;

                m_pillBgra[idx + 0u] = static_cast<std::uint8_t>(std::clamp(outB, 0, 255));
                m_pillBgra[idx + 1u] = static_cast<std::uint8_t>(std::clamp(outG, 0, 255));
                m_pillBgra[idx + 2u] = static_cast<std::uint8_t>(std::clamp(outR, 0, 255));
                m_pillBgra[idx + 3u] = static_cast<std::uint8_t>(std::clamp(outA, 0, 255));
            }
        }

        ::SelectObject(memDc, oldBmp);
        ::DeleteObject(dib);
        ::SelectObject(memDc, oldFont);
        ::DeleteObject(font);
        ::DeleteDC(memDc);

        m_pillW = pillW;
        m_pillH = pillH;
    }

    std::string m_cachedText;
    int m_cachedVideoW = 0;
    int m_cachedVideoH = 0;
    int m_cachedFontPx = 0;
    int m_pillW = 0;
    int m_pillH = 0;
    std::vector<std::uint8_t> m_pillBgra;
};

}  // namespace

bool MediaEditorEngine::burnHardSubtitles(const HardSubtitleRequest& request, const ProgressCallback& onProgress,
                                          const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    if (!validateOutputPath(request.outputPath, errorOut)) {
        return false;
    }

    SrtSubtitleParser parser;
    if (!request.cues.empty()) {
        parser.setCues(request.cues);
    } else if (!request.srtPath.empty()) {
        if (!parser.loadFromFile(request.srtPath, errorOut)) {
            return false;
        }
    }
    if (parser.empty()) {
        assignError(errorOut, "字幕条目为空，请先导入或添加字幕");
        return false;
    }

    AVFormatContext* inFmt = openValidatedInput(request.inputVideoPath, errorOut);
    if (inFmt == nullptr) {
        return false;
    }
    const int vIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int aIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&inFmt);
        assignError(errorOut, "输入文件不包含视频流，无法烧录硬字幕");
        return false;
    }

    AVStream* inV = inFmt->streams[vIdx];
    const AVCodec* vDec = avcodec_find_decoder(inV->codecpar->codec_id);
    AVCodecContext* vDecCtx = vDec != nullptr ? avcodec_alloc_context3(vDec) : nullptr;
    if (vDec == nullptr || vDecCtx == nullptr || avcodec_parameters_to_context(vDecCtx, inV->codecpar) < 0 ||
        avcodec_open2(vDecCtx, vDec, nullptr) < 0) {
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        assignError(errorOut, "无法打开视频解码器");
        return false;
    }

    const int fps = (inV->avg_frame_rate.num > 0 && inV->avg_frame_rate.den > 0)
                        ? std::clamp<int>(static_cast<int>(av_q2d(inV->avg_frame_rate) + 0.5), 15, 60)
                        : 30;
    const std::int64_t totalDurMs = std::max<std::int64_t>(1, computeDurationMs(inFmt));

    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(request.outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        assignError(errorOut, "无法创建硬字幕输出封装上下文");
        return false;
    }

    const bool globalHeader = (outFmt->oformat->flags & AVFMT_GLOBALHEADER) != 0;
    AVCodecContext* vEncCtx = openH264VideoEncoder(vDecCtx->width, vDecCtx->height, fps, globalHeader);
    if (vEncCtx == nullptr) {
        avformat_free_context(outFmt);
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        assignError(errorOut, "无法打开 H.264 视频编码器");
        return false;
    }

    AVStream* outV = avformat_new_stream(outFmt, nullptr);
    if (outV == nullptr || avcodec_parameters_from_context(outV->codecpar, vEncCtx) < 0) {
        avcodec_free_context(&vEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        assignError(errorOut, "初始化输出视频流失败");
        return false;
    }
    outV->time_base = vEncCtx->time_base;

    // 音频流采用无损 Stream Copy，既避免重编码损失又大幅提升导出速度
    AVStream* outA = nullptr;
    if (aIdx >= 0) {
        outA = avformat_new_stream(outFmt, nullptr);
        if (outA == nullptr || avcodec_parameters_copy(outA->codecpar, inFmt->streams[aIdx]->codecpar) < 0) {
            avcodec_free_context(&vEncCtx);
            avformat_free_context(outFmt);
            avcodec_free_context(&vDecCtx);
            avformat_close_input(&inFmt);
            assignError(errorOut, "初始化输出音频流失败");
            return false;
        }
        outA->codecpar->codec_tag = 0;
        outA->time_base = inFmt->streams[aIdx]->time_base;
    }

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
        avcodec_free_context(&vEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        assignError(errorOut, "无法打开硬字幕输出文件进行写入");
        return false;
    }

    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(request.outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(outFmt, &muxOpts) < 0) {
        av_dict_free(&muxOpts);
        if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
            avio_closep(&outFmt->pb);
        }
        avcodec_free_context(&vEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&vDecCtx);
        avformat_close_input(&inFmt);
        ::DeleteFileW(request.outputPath.c_str());
        assignError(errorOut, "写入硬字幕输出文件头失败");
        return false;
    }
    av_dict_free(&muxOpts);

    // 双路径自适应：优先探测 FFmpeg libass/subtitles 滤镜；若当前精简构建无该滤镜则无缝启用 RecorderCore 原生 GDI 光栅烧录
    AVFilterGraph* subGraph = nullptr;
    AVFilterContext* subSrcCtx = nullptr;
    AVFilterContext* subSinkCtx = nullptr;
    std::wstring tempAsciiSrtPath;
    struct TempSrtGuard {
        std::wstring& path;
        ~TempSrtGuard() {
            if (!path.empty()) {
                ::DeleteFileW(path.c_str());
            }
        }
    } tempSrtGuard{tempAsciiSrtPath};

    if (avfilter_get_by_name("subtitles") != nullptr) {
        wchar_t tempDir[MAX_PATH] = {};
        const DWORD len = ::GetTempPathW(MAX_PATH, tempDir);
        if (len > 0 && len < MAX_PATH) {
            wchar_t fileName[96] = {};
            swprintf_s(fileName, L"wpsrec_sub_%lu_%llu.srt", ::GetCurrentProcessId(), ::GetTickCount64());
            const std::wstring candidate = std::wstring(tempDir) + fileName;
            if (parser.saveToFile(candidate, nullptr)) {
                tempAsciiSrtPath = candidate;
                subGraph = avfilter_graph_alloc();
                const AVFilter* bufSrc = avfilter_get_by_name("buffer");
                const AVFilter* subFlt = avfilter_get_by_name("subtitles");
                const AVFilter* fmtFlt = avfilter_get_by_name("format");
                const AVFilter* bufSink = avfilter_get_by_name("buffersink");
                if (subGraph != nullptr && bufSrc != nullptr && subFlt != nullptr && fmtFlt != nullptr &&
                    bufSink != nullptr) {
                    char srcArgs[256] = {};
                    std::snprintf(srcArgs, sizeof(srcArgs), "video_size=%dx%d:pix_fmt=%d:time_base=1/1000:pixel_aspect=1/1",
                                  vEncCtx->width, vEncCtx->height, static_cast<int>(AV_PIX_FMT_YUV420P));
                    AVFilterContext* subCtx = nullptr;
                    AVFilterContext* fmtCtx = nullptr;
                    const std::string srtUtf8 = wideToUtf8(tempAsciiSrtPath);
                    bool graphOk =
                        avfilter_graph_create_filter(&subSrcCtx, bufSrc, "in", srcArgs, nullptr, subGraph) >= 0 &&
                        (subCtx = avfilter_graph_alloc_filter(subGraph, subFlt, "sub")) != nullptr &&
                        av_opt_set(subCtx, "filename", srtUtf8.c_str(), AV_OPT_SEARCH_CHILDREN) >= 0 &&
                        avfilter_init_str(subCtx, nullptr) >= 0 &&
                        avfilter_graph_create_filter(&fmtCtx, fmtFlt, "fmt", "pix_fmts=yuv420p", nullptr, subGraph) >= 0 &&
                        avfilter_graph_create_filter(&subSinkCtx, bufSink, "out", nullptr, nullptr, subGraph) >= 0 &&
                        avfilter_link(subSrcCtx, 0, subCtx, 0) >= 0 &&
                        avfilter_link(subCtx, 0, fmtCtx, 0) >= 0 &&
                        avfilter_link(fmtCtx, 0, subSinkCtx, 0) >= 0 &&
                        avfilter_graph_config(subGraph, nullptr) >= 0;
                    if (!graphOk) {
                        avfilter_graph_free(&subGraph);
                        subSrcCtx = nullptr;
                        subSinkCtx = nullptr;
                    }
                } else if (subGraph != nullptr) {
                    avfilter_graph_free(&subGraph);
                }
            }
        }
    }

    SubtitleOverlayRasterizer rasterizer;
    SwsContext* sws = nullptr;
    int swsFmt = -1;
    int swsSrcW = 0;
    int swsSrcH = 0;

    AVPacket* inPkt = av_packet_alloc();
    AVPacket* encPkt = av_packet_alloc();
    AVFrame* decFrame = av_frame_alloc();
    AVFrame* yuvFrame = av_frame_alloc();
    AVFrame* filtFrame = av_frame_alloc();

    std::int64_t lastVDts = AV_NOPTS_VALUE;
    std::int64_t lastADts = AV_NOPTS_VALUE;
    std::int64_t lastVPtsMs = -1;
    int lastReportedPct = -1;
    bool ok = true;

    const auto encodeVideoFrame = [&](AVFrame* vf) -> bool {
        if (av_frame_make_writable(yuvFrame) < 0) {
            yuvFrame->format = AV_PIX_FMT_YUV420P;
            yuvFrame->width = vEncCtx->width;
            yuvFrame->height = vEncCtx->height;
            if (av_frame_get_buffer(yuvFrame, 32) < 0) {
                return false;
            }
        }
        if (sws == nullptr || swsFmt != vf->format || swsSrcW != vf->width || swsSrcH != vf->height) {
            if (sws != nullptr) {
                sws_freeContext(sws);
            }
            sws = sws_getContext(vf->width, vf->height, static_cast<AVPixelFormat>(vf->format), vEncCtx->width,
                                 vEncCtx->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (sws == nullptr) {
                return false;
            }
            swsFmt = vf->format;
            swsSrcW = vf->width;
            swsSrcH = vf->height;
        }
        sws_scale(sws, vf->data, vf->linesize, 0, vf->height, yuvFrame->data, yuvFrame->linesize);

        const std::int64_t rawTs = (vf->best_effort_timestamp != AV_NOPTS_VALUE) ? vf->best_effort_timestamp : vf->pts;
        std::int64_t ptsMs = (rawTs != AV_NOPTS_VALUE)
                                 ? av_rescale_q(rawTs, inV->time_base, AVRational{1, 1000})
                                 : (lastVPtsMs + std::max(1, 1000 / fps));
        if (ptsMs <= lastVPtsMs) {
            ptsMs = lastVPtsMs + 1;
        }
        lastVPtsMs = ptsMs;
        yuvFrame->pts = ptsMs;

        if (subGraph != nullptr && subSrcCtx != nullptr && subSinkCtx != nullptr) {
            if (av_buffersrc_add_frame_flags(subSrcCtx, yuvFrame, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0) {
                while (av_buffersink_get_frame(subSinkCtx, filtFrame) >= 0) {
                    filtFrame->pts = ptsMs;
                    const bool sent = (avcodec_send_frame(vEncCtx, filtFrame) >= 0) &&
                                      drainEncoderPackets(vEncCtx, outFmt, outV, encPkt, lastVDts);
                    av_frame_unref(filtFrame);
                    if (!sent) {
                        return false;
                    }
                }
            }
        } else {
            const std::string subText = parser.subtitleAtMs(ptsMs);
            if (!subText.empty()) {
                rasterizer.blendOntoYuv420p(yuvFrame, subText, request.fontSizePx);
            }
            if (avcodec_send_frame(vEncCtx, yuvFrame) < 0 ||
                !drainEncoderPackets(vEncCtx, outFmt, outV, encPkt, lastVDts)) {
                return false;
            }
        }

        if (onProgress) {
            const int pct = std::clamp<int>(static_cast<int>((ptsMs * 96LL) / totalDurMs), 0, 96);
            if (pct != lastReportedPct) {
                lastReportedPct = pct;
                onProgress(pct);
            }
        }
        return true;
    };

    yuvFrame->format = AV_PIX_FMT_YUV420P;
    yuvFrame->width = vEncCtx->width;
    yuvFrame->height = vEncCtx->height;
    if (av_frame_get_buffer(yuvFrame, 32) < 0) {
        ok = false;
        assignError(errorOut, "无法分配硬字幕视频帧缓冲区");
    }

    while (ok && av_read_frame(inFmt, inPkt) >= 0) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "硬字幕烧录已取消");
            ok = false;
            av_packet_unref(inPkt);
            break;
        }
        if (inPkt->stream_index == vIdx) {
            if (avcodec_send_packet(vDecCtx, inPkt) >= 0) {
                while (avcodec_receive_frame(vDecCtx, decFrame) >= 0) {
                    if (!encodeVideoFrame(decFrame)) {
                        assignError(errorOut, "硬字幕视频帧编码失败");
                        ok = false;
                        av_frame_unref(decFrame);
                        break;
                    }
                    av_frame_unref(decFrame);
                }
            }
        } else if (inPkt->stream_index == aIdx && outA != nullptr) {
            AVStream* inA = inFmt->streams[aIdx];
            av_packet_rescale_ts(inPkt, inA->time_base, outA->time_base);
            if (inPkt->dts == AV_NOPTS_VALUE) {
                inPkt->dts = (inPkt->pts != AV_NOPTS_VALUE) ? inPkt->pts : (lastADts + 1);
            }
            if (lastADts != AV_NOPTS_VALUE && inPkt->dts <= lastADts) {
                inPkt->dts = lastADts + 1;
            }
            if (inPkt->pts == AV_NOPTS_VALUE || inPkt->pts < inPkt->dts) {
                inPkt->pts = inPkt->dts;
            }
            lastADts = inPkt->dts;
            inPkt->stream_index = outA->index;
            inPkt->pos = -1;
            if (av_interleaved_write_frame(outFmt, inPkt) < 0) {
                assignError(errorOut, "写入硬字幕音频包失败");
                ok = false;
            }
        }
        av_packet_unref(inPkt);
    }

    if (ok) {
        avcodec_send_packet(vDecCtx, nullptr);
        while (avcodec_receive_frame(vDecCtx, decFrame) >= 0) {
            if (!encodeVideoFrame(decFrame)) {
                assignError(errorOut, "冲刷硬字幕视频解码器失败");
                ok = false;
                av_frame_unref(decFrame);
                break;
            }
            av_frame_unref(decFrame);
        }
    }
    if (ok) {
        avcodec_send_frame(vEncCtx, nullptr);
        if (!drainEncoderPackets(vEncCtx, outFmt, outV, encPkt, lastVDts)) {
            assignError(errorOut, "冲刷硬字幕视频编码器失败");
            ok = false;
        }
    }
    if (ok && av_write_trailer(outFmt) < 0) {
        assignError(errorOut, "写入硬字幕输出文件尾失败");
        ok = false;
    }

    if (subGraph != nullptr) {
        avfilter_graph_free(&subGraph);
    }
    if (sws != nullptr) {
        sws_freeContext(sws);
    }
    av_frame_free(&filtFrame);
    av_frame_free(&yuvFrame);
    av_frame_free(&decFrame);
    av_packet_free(&encPkt);
    av_packet_free(&inPkt);
    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        avio_closep(&outFmt->pb);
    }
    avcodec_free_context(&vEncCtx);
    avformat_free_context(outFmt);
    avcodec_free_context(&vDecCtx);
    avformat_close_input(&inFmt);

    if (!ok) {
        ::DeleteFileW(request.outputPath.c_str());
        return false;
    }
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

bool MediaEditorEngine::mixNarrationAudio(const MixNarrationRequest& request, const ProgressCallback& onProgress,
                                          const std::atomic<bool>& cancelFlag, std::string* errorOut) {
    if (!validateOutputPath(request.outputPath, errorOut)) {
        return false;
    }

    AVFormatContext* inVidFmt = openValidatedInput(request.inputVideoPath, errorOut);
    if (inVidFmt == nullptr) {
        return false;
    }
    AVFormatContext* inNarrFmt = openValidatedInput(request.narrationWavPath, errorOut);
    if (inNarrFmt == nullptr) {
        avformat_close_input(&inVidFmt);
        return false;
    }

    const int vIdx = av_find_best_stream(inVidFmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int origAIdx = av_find_best_stream(inVidFmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    const int narrAIdx = av_find_best_stream(inNarrFmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "输入视频不含视频流，无法执行旁白混音");
        return false;
    }
    if (narrAIdx < 0) {
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "旁白 WAV 文件不含有效音频流");
        return false;
    }

    const auto openAudioDecoder = [](AVStream* st) -> AVCodecContext* {
        if (st == nullptr) {
            return nullptr;
        }
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        AVCodecContext* ctx = dec != nullptr ? avcodec_alloc_context3(dec) : nullptr;
        if (dec == nullptr || ctx == nullptr || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
            avcodec_open2(ctx, dec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            return nullptr;
        }
        if (ctx->ch_layout.nb_channels <= 0) {
            av_channel_layout_default(&ctx->ch_layout, 2);
        }
        return ctx;
    };

    AVCodecContext* origADec = (origAIdx >= 0) ? openAudioDecoder(inVidFmt->streams[origAIdx]) : nullptr;
    AVCodecContext* narrADec = openAudioDecoder(inNarrFmt->streams[narrAIdx]);
    if (narrADec == nullptr || (origAIdx >= 0 && origADec == nullptr)) {
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "无法打开混音音频解码器");
        return false;
    }

    AVFormatContext* outFmt = nullptr;
    const std::string outUtf8 = wideToUtf8(request.outputPath);
    if (avformat_alloc_output_context2(&outFmt, nullptr, nullptr, outUtf8.c_str()) < 0 || outFmt == nullptr) {
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "无法创建混音输出封装上下文");
        return false;
    }

    const bool globalHeader = (outFmt->oformat->flags & AVFMT_GLOBALHEADER) != 0;
    // 视频流全程无损 Stream Copy，零画质损失
    AVStream* outV = avformat_new_stream(outFmt, nullptr);
    if (outV == nullptr || avcodec_parameters_copy(outV->codecpar, inVidFmt->streams[vIdx]->codecpar) < 0) {
        avformat_free_context(outFmt);
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "初始化混音输出视频流失败");
        return false;
    }
    outV->codecpar->codec_tag = 0;
    outV->time_base = inVidFmt->streams[vIdx]->time_base;

    AVCodecContext* aEncCtx = openAacAudioEncoder(globalHeader);
    AVStream* outA = (aEncCtx != nullptr) ? avformat_new_stream(outFmt, nullptr) : nullptr;
    if (aEncCtx == nullptr || outA == nullptr || avcodec_parameters_from_context(outA->codecpar, aEncCtx) < 0) {
        avcodec_free_context(&aEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "无法初始化 AAC 混音音频编码器");
        return false;
    }
    outA->time_base = aEncCtx->time_base;

    // 构建 AVFilterGraph：abuffer + aformat + adelay + volume + amix + abuffersink
    const auto buildAbufferArgs = [](AVCodecContext* dec, AVRational tb) -> std::string {
        char chBuf[64] = {};
        if (av_channel_layout_describe(&dec->ch_layout, chBuf, sizeof(chBuf)) <= 0 || chBuf[0] == '\0') {
            std::snprintf(chBuf, sizeof(chBuf), "%s", dec->ch_layout.nb_channels == 1 ? "mono" : "stereo");
        }
        const char* fmtName = av_get_sample_fmt_name(dec->sample_fmt);
        char args[256] = {};
        std::snprintf(args, sizeof(args), "time_base=%d/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
                      tb.num > 0 ? tb.num : 1, tb.den > 0 ? tb.den : dec->sample_rate, dec->sample_rate,
                      fmtName != nullptr ? fmtName : "s16", chBuf);
        return std::string(args);
    };

    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext* origSrcCtx = nullptr;
    AVFilterContext* narrSrcCtx = nullptr;
    AVFilterContext* sinkCtx = nullptr;
    bool graphOk = (graph != nullptr);

    const AVFilter* abufFlt = avfilter_get_by_name("abuffer");
    const AVFilter* afmtFlt = avfilter_get_by_name("aformat");
    const AVFilter* volFlt = avfilter_get_by_name("volume");
    const AVFilter* delayFlt = avfilter_get_by_name("adelay");
    const AVFilter* amixFlt = avfilter_get_by_name("amix");
    const AVFilter* sinkFlt = avfilter_get_by_name("abuffersink");

    const std::int64_t offsetMs = std::max<std::int64_t>(0, request.insertOffsetMs);
    const float origVol = std::clamp(request.originalVolume, 0.0f, 2.0f);
    const float narrVol = std::clamp(request.narrationVolume, 0.0f, 2.0f);

    if (graphOk && (abufFlt == nullptr || afmtFlt == nullptr || volFlt == nullptr || sinkFlt == nullptr ||
                    (offsetMs > 0 && delayFlt == nullptr) || (origADec != nullptr && amixFlt == nullptr))) {
        graphOk = false;
    }

    if (graphOk) {
        const std::string narrArgs = buildAbufferArgs(narrADec, inNarrFmt->streams[narrAIdx]->time_base);
        AVFilterContext* narrFmtCtx = nullptr;
        AVFilterContext* narrVolCtx = nullptr;
        AVFilterContext* narrDelayCtx = nullptr;
        AVFilterContext* outFmtCtx = nullptr;

        char narrVolArgs[64] = {};
        std::snprintf(narrVolArgs, sizeof(narrVolArgs), "volume=%.3f", static_cast<double>(narrVol));

        graphOk =
            avfilter_graph_create_filter(&narrSrcCtx, abufFlt, "narr_in", narrArgs.c_str(), nullptr, graph) >= 0 &&
            avfilter_graph_create_filter(&narrFmtCtx, afmtFlt, "narr_fmt",
                                         "sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo", nullptr,
                                         graph) >= 0 &&
            avfilter_graph_create_filter(&narrVolCtx, volFlt, "narr_vol", narrVolArgs, nullptr, graph) >= 0 &&
            avfilter_graph_create_filter(&outFmtCtx, afmtFlt, "out_fmt",
                                         "sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo", nullptr,
                                         graph) >= 0 &&
            avfilter_graph_create_filter(&sinkCtx, sinkFlt, "sink", nullptr, nullptr, graph) >= 0 &&
            avfilter_link(narrSrcCtx, 0, narrFmtCtx, 0) >= 0;

        AVFilterContext* narrTail = narrFmtCtx;
        if (graphOk && offsetMs > 0) {
            char delayArgs[64] = {};
            std::snprintf(delayArgs, sizeof(delayArgs), "%lld|%lld", static_cast<long long>(offsetMs),
                          static_cast<long long>(offsetMs));
            graphOk = avfilter_graph_create_filter(&narrDelayCtx, delayFlt, "narr_delay", delayArgs, nullptr, graph) >=
                          0 &&
                      avfilter_link(narrTail, 0, narrDelayCtx, 0) >= 0;
            narrTail = narrDelayCtx;
        }
        if (graphOk) {
            graphOk = avfilter_link(narrTail, 0, narrVolCtx, 0) >= 0;
            narrTail = narrVolCtx;
        }

        if (graphOk && origADec != nullptr) {
            const std::string origArgs = buildAbufferArgs(origADec, inVidFmt->streams[origAIdx]->time_base);
            AVFilterContext* origFmtCtx = nullptr;
            AVFilterContext* origVolCtx = nullptr;
            AVFilterContext* mixCtx = nullptr;
            char origVolArgs[64] = {};
            std::snprintf(origVolArgs, sizeof(origVolArgs), "volume=%.3f", static_cast<double>(origVol));
            graphOk =
                avfilter_graph_create_filter(&origSrcCtx, abufFlt, "orig_in", origArgs.c_str(), nullptr, graph) >= 0 &&
                avfilter_graph_create_filter(&origFmtCtx, afmtFlt, "orig_fmt",
                                             "sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo", nullptr,
                                             graph) >= 0 &&
                avfilter_graph_create_filter(&origVolCtx, volFlt, "orig_vol", origVolArgs, nullptr, graph) >= 0 &&
                avfilter_graph_create_filter(&mixCtx, amixFlt, "mix",
                                             "inputs=2:duration=first:dropout_transition=0:normalize=0", nullptr,
                                             graph) >= 0 &&
                avfilter_link(origSrcCtx, 0, origFmtCtx, 0) >= 0 &&
                avfilter_link(origFmtCtx, 0, origVolCtx, 0) >= 0 && avfilter_link(origVolCtx, 0, mixCtx, 0) >= 0 &&
                avfilter_link(narrTail, 0, mixCtx, 1) >= 0 && avfilter_link(mixCtx, 0, outFmtCtx, 0) >= 0 &&
                avfilter_link(outFmtCtx, 0, sinkCtx, 0) >= 0;
        } else if (graphOk) {
            graphOk = avfilter_link(narrTail, 0, outFmtCtx, 0) >= 0 && avfilter_link(outFmtCtx, 0, sinkCtx, 0) >= 0;
        }

        if (graphOk) {
            graphOk = (avfilter_graph_config(graph, nullptr) >= 0);
        }
    }

    if (!graphOk) {
        avfilter_graph_free(&graph);
        avcodec_free_context(&aEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "构建 FFmpeg amix 音频混音滤镜图失败");
        return false;
    }

    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0 && avio_open(&outFmt->pb, outUtf8.c_str(), AVIO_FLAG_WRITE) < 0) {
        avfilter_graph_free(&graph);
        avcodec_free_context(&aEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        assignError(errorOut, "无法打开混音输出文件进行写入");
        return false;
    }

    AVDictionary* muxOpts = nullptr;
    if (needsFaststart(request.outputPath)) {
        av_dict_set(&muxOpts, "movflags", "+faststart", 0);
    }
    if (avformat_write_header(outFmt, &muxOpts) < 0) {
        av_dict_free(&muxOpts);
        if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
            avio_closep(&outFmt->pb);
        }
        avfilter_graph_free(&graph);
        avcodec_free_context(&aEncCtx);
        avformat_free_context(outFmt);
        avcodec_free_context(&origADec);
        avcodec_free_context(&narrADec);
        avformat_close_input(&inNarrFmt);
        avformat_close_input(&inVidFmt);
        ::DeleteFileW(request.outputPath.c_str());
        assignError(errorOut, "写入混音输出文件头失败");
        return false;
    }
    av_dict_free(&muxOpts);

    const int encFrameSize = (aEncCtx->frame_size > 0) ? aEncCtx->frame_size : 1024;
    AVAudioFifo* fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, kTargetAudioChannels, encFrameSize * 8);
    AVPacket* inPkt = av_packet_alloc();
    AVPacket* encPkt = av_packet_alloc();
    AVFrame* decFrame = av_frame_alloc();
    AVFrame* sinkFrame = av_frame_alloc();
    AVFrame* encFrame = av_frame_alloc();

    std::int64_t lastVDts = AV_NOPTS_VALUE;
    std::int64_t lastADts = AV_NOPTS_VALUE;
    std::int64_t nextAudioPtsSamples = 0;
    const std::int64_t totalDurMs = std::max<std::int64_t>(1, computeDurationMs(inVidFmt));
    int lastReportedPct = -1;
    bool ok = (fifo != nullptr && inPkt != nullptr && encPkt != nullptr && decFrame != nullptr &&
               sinkFrame != nullptr && encFrame != nullptr);

    const auto drainFifoToEncoder = [&](bool flushPartial) -> bool {
        while (av_audio_fifo_size(fifo) >= encFrameSize || (flushPartial && av_audio_fifo_size(fifo) > 0)) {
            const int take = std::min(encFrameSize, av_audio_fifo_size(fifo));
            av_frame_unref(encFrame);
            encFrame->format = AV_SAMPLE_FMT_FLTP;
            encFrame->sample_rate = kTargetAudioRate;
            av_channel_layout_default(&encFrame->ch_layout, kTargetAudioChannels);
            encFrame->nb_samples = take;
            if (av_frame_get_buffer(encFrame, 0) < 0) {
                return false;
            }
            if (av_audio_fifo_read(fifo, reinterpret_cast<void**>(encFrame->data), take) < take) {
                return false;
            }
            encFrame->pts = nextAudioPtsSamples;
            nextAudioPtsSamples += take;
            if (avcodec_send_frame(aEncCtx, encFrame) < 0 ||
                !drainEncoderPackets(aEncCtx, outFmt, outA, encPkt, lastADts)) {
                return false;
            }
        }
        return true;
    };

    const auto drainFilterSink = [&]() -> bool {
        while (true) {
            const int res = av_buffersink_get_frame(sinkCtx, sinkFrame);
            if (res == AVERROR(EAGAIN) || res == AVERROR_EOF) {
                return true;
            }
            if (res < 0) {
                return false;
            }
            if (av_audio_fifo_realloc(fifo, av_audio_fifo_size(fifo) + sinkFrame->nb_samples) < 0) {
                av_frame_unref(sinkFrame);
                return false;
            }
            av_audio_fifo_write(fifo, reinterpret_cast<void**>(sinkFrame->data), sinkFrame->nb_samples);
            av_frame_unref(sinkFrame);
            if (!drainFifoToEncoder(false)) {
                return false;
            }
        }
    };

    bool vidFileEof = false;
    bool origAudioFlushed = (origADec == nullptr);
    bool narrFileEof = false;
    bool narrAudioFlushed = false;

    while (ok && (!vidFileEof || !narrFileEof)) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            assignError(errorOut, "旁白混音导出已取消");
            ok = false;
            break;
        }

        // 交替推进视频文件（含原音轨）与旁白 WAV，避免 amix 双输入内存积压或饥饿
        if (!vidFileEof) {
            if (av_read_frame(inVidFmt, inPkt) >= 0) {
                if (inPkt->stream_index == vIdx) {
                    AVStream* inV = inVidFmt->streams[vIdx];
                    const std::int64_t rawTs = (inPkt->pts != AV_NOPTS_VALUE) ? inPkt->pts : inPkt->dts;
                    const std::int64_t curMs =
                        (rawTs != AV_NOPTS_VALUE) ? av_rescale_q(rawTs, inV->time_base, AVRational{1, 1000}) : 0;
                    av_packet_rescale_ts(inPkt, inV->time_base, outV->time_base);
                    if (inPkt->dts == AV_NOPTS_VALUE) {
                        inPkt->dts = (inPkt->pts != AV_NOPTS_VALUE) ? inPkt->pts : (lastVDts + 1);
                    }
                    if (lastVDts != AV_NOPTS_VALUE && inPkt->dts <= lastVDts) {
                        inPkt->dts = lastVDts + 1;
                    }
                    if (inPkt->pts == AV_NOPTS_VALUE || inPkt->pts < inPkt->dts) {
                        inPkt->pts = inPkt->dts;
                    }
                    lastVDts = inPkt->dts;
                    inPkt->stream_index = outV->index;
                    inPkt->pos = -1;
                    if (av_interleaved_write_frame(outFmt, inPkt) < 0) {
                        assignError(errorOut, "写入混音视频包失败");
                        ok = false;
                    }
                    if (onProgress && curMs > 0) {
                        const int pct = std::clamp<int>(static_cast<int>((curMs * 92LL) / totalDurMs), 0, 92);
                        if (pct != lastReportedPct) {
                            lastReportedPct = pct;
                            onProgress(pct);
                        }
                    }
                } else if (inPkt->stream_index == origAIdx && origADec != nullptr && origSrcCtx != nullptr) {
                    if (avcodec_send_packet(origADec, inPkt) >= 0) {
                        while (avcodec_receive_frame(origADec, decFrame) >= 0) {
                            if (decFrame->ch_layout.nb_channels <= 0) {
                                av_channel_layout_copy(&decFrame->ch_layout, &origADec->ch_layout);
                            }
                            if (av_buffersrc_add_frame_flags(origSrcCtx, decFrame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
                                ok = false;
                            }
                            av_frame_unref(decFrame);
                            if (!ok) {
                                break;
                            }
                        }
                    }
                }
                av_packet_unref(inPkt);
            } else {
                vidFileEof = true;
                if (!origAudioFlushed && origADec != nullptr && origSrcCtx != nullptr) {
                    avcodec_send_packet(origADec, nullptr);
                    while (avcodec_receive_frame(origADec, decFrame) >= 0) {
                        if (decFrame->ch_layout.nb_channels <= 0) {
                            av_channel_layout_copy(&decFrame->ch_layout, &origADec->ch_layout);
                        }
                        av_buffersrc_add_frame_flags(origSrcCtx, decFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
                        av_frame_unref(decFrame);
                    }
                    av_buffersrc_add_frame(origSrcCtx, nullptr);
                    origAudioFlushed = true;
                }
            }
        }

        if (ok && !narrFileEof) {
            if (av_read_frame(inNarrFmt, inPkt) >= 0) {
                if (inPkt->stream_index == narrAIdx && narrADec != nullptr && narrSrcCtx != nullptr) {
                    if (avcodec_send_packet(narrADec, inPkt) >= 0) {
                        while (avcodec_receive_frame(narrADec, decFrame) >= 0) {
                            if (decFrame->ch_layout.nb_channels <= 0) {
                                av_channel_layout_copy(&decFrame->ch_layout, &narrADec->ch_layout);
                            }
                            if (av_buffersrc_add_frame_flags(narrSrcCtx, decFrame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
                                ok = false;
                            }
                            av_frame_unref(decFrame);
                            if (!ok) {
                                break;
                            }
                        }
                    }
                }
                av_packet_unref(inPkt);
            } else {
                narrFileEof = true;
                if (!narrAudioFlushed && narrADec != nullptr && narrSrcCtx != nullptr) {
                    avcodec_send_packet(narrADec, nullptr);
                    while (avcodec_receive_frame(narrADec, decFrame) >= 0) {
                        if (decFrame->ch_layout.nb_channels <= 0) {
                            av_channel_layout_copy(&decFrame->ch_layout, &narrADec->ch_layout);
                        }
                        av_buffersrc_add_frame_flags(narrSrcCtx, decFrame, AV_BUFFERSRC_FLAG_KEEP_REF);
                        av_frame_unref(decFrame);
                    }
                    av_buffersrc_add_frame(narrSrcCtx, nullptr);
                    narrAudioFlushed = true;
                }
            }
        }

        if (ok && !drainFilterSink()) {
            assignError(errorOut, "读取混音滤镜音频帧失败");
            ok = false;
        }
    }

    if (ok) {
        if (!drainFilterSink() || !drainFifoToEncoder(true)) {
            assignError(errorOut, "冲刷混音音频缓冲区失败");
            ok = false;
        }
    }
    if (ok) {
        avcodec_send_frame(aEncCtx, nullptr);
        if (!drainEncoderPackets(aEncCtx, outFmt, outA, encPkt, lastADts)) {
            assignError(errorOut, "冲刷 AAC 混音编码器失败");
            ok = false;
        }
    }
    if (ok && av_write_trailer(outFmt) < 0) {
        assignError(errorOut, "写入混音输出文件尾失败");
        ok = false;
    }

    if (fifo != nullptr) {
        av_audio_fifo_free(fifo);
    }
    av_frame_free(&encFrame);
    av_frame_free(&sinkFrame);
    av_frame_free(&decFrame);
    av_packet_free(&encPkt);
    av_packet_free(&inPkt);
    if ((outFmt->oformat->flags & AVFMT_NOFILE) == 0) {
        avio_closep(&outFmt->pb);
    }
    avfilter_graph_free(&graph);
    avcodec_free_context(&aEncCtx);
    avformat_free_context(outFmt);
    avcodec_free_context(&origADec);
    avcodec_free_context(&narrADec);
    avformat_close_input(&inNarrFmt);
    avformat_close_input(&inVidFmt);

    if (!ok) {
        ::DeleteFileW(request.outputPath.c_str());
        return false;
    }
    if (onProgress) {
        onProgress(100);
    }
    return true;
}

}  // namespace wpsrecorder::core
