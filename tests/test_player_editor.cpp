// M3-S1 B5 播放器（FFmpegPlayerEngine + SrtSubtitleParser）与剪辑引擎（MediaEditorEngine）单元测试
// 覆盖：TPly001（五格式打开/解码/Seek/倍速/SRT）、TPly002（协议白名单与畸形头安全门禁）、TEdt001（Trim/Split/Merge）

#include <gtest/gtest.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include "ai/TtsNarrationEngine.h"
#include "codec/MediaEncoderMuxer.h"
#include "editor/MediaEditorEngine.h"
#include "player/FFmpegPlayerEngine.h"
#include "player/SrtSubtitleParser.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::core::AudioChunk;
using wpsrecorder::core::ContainerFormat;
using wpsrecorder::core::EncoderConfig;
using wpsrecorder::core::FFmpegPlayerEngine;
using wpsrecorder::core::FilmstripThumbnail;
using wpsrecorder::core::HardSubtitleRequest;
using wpsrecorder::core::MediaEditorEngine;
using wpsrecorder::core::MediaEncoderMuxer;
using wpsrecorder::core::MediaInfo;
using wpsrecorder::core::MergeRequest;
using wpsrecorder::core::MixNarrationRequest;
using wpsrecorder::core::PixelFormat;
using wpsrecorder::core::PlayerState;
using wpsrecorder::core::SplitRequest;
using wpsrecorder::core::SrtCue;
using wpsrecorder::core::SrtSubtitleParser;
using wpsrecorder::core::TimelineClipSpec;
using wpsrecorder::core::TimelineExportRequest;
using wpsrecorder::core::TrimRequest;
using wpsrecorder::core::TtsNarrationEngine;
using wpsrecorder::core::TtsSynthesizeRequest;
using wpsrecorder::core::TtsVoiceInfo;
using wpsrecorder::core::VideoEncoderPreference;
using wpsrecorder::core::VideoFrame;

std::string wideToUtf8Local(const std::wstring& wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int n =
        ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(0, n)), '\0');
    if (n > 0) {
        ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    }
    return out;
}

bool generateSyntheticMedia(const std::wstring& path, ContainerFormat container, int width, int height,
                            int durationSec, bool hasVideo, bool hasAudio) {
    EncoderConfig cfg;
    cfg.container = container;
    cfg.outputPath = path;
    cfg.width = hasVideo ? width : 0;
    cfg.height = hasVideo ? height : 0;
    cfg.fps = 25;
    cfg.hasVideo = hasVideo;
    cfg.hasAudio = hasAudio;
    cfg.audioSampleRate = 48000;
    cfg.audioChannels = 2;
    cfg.encoderPreference = VideoEncoderPreference::SoftwareX264;

    MediaEncoderMuxer muxer;
    if (!muxer.open(cfg)) {
        return false;
    }

    const int totalVideoFrames = hasVideo ? (durationSec * cfg.fps) : 0;
    std::vector<std::uint8_t> yPlane;
    std::vector<std::uint8_t> uPlane;
    std::vector<std::uint8_t> vPlane;
    if (hasVideo) {
        yPlane.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 120);
        uPlane.assign(static_cast<std::size_t>(width / 2) * static_cast<std::size_t>(height / 2), 110);
        vPlane.assign(static_cast<std::size_t>(width / 2) * static_cast<std::size_t>(height / 2), 140);
    }

    constexpr int kAudioChunkFrames = 480;  // 10 ms @ 48 kHz
    const int totalAudioChunks = hasAudio ? (durationSec * 100) : 0;
    std::vector<float> pcm(static_cast<std::size_t>(kAudioChunkFrames) * 2u, 0.0f);

    int vIndex = 0;
    int aIndex = 0;
    while (vIndex < totalVideoFrames || aIndex < totalAudioChunks) {
        const std::int64_t nextVMs = (vIndex < totalVideoFrames) ? (static_cast<std::int64_t>(vIndex) * 40) : 1000000;
        const std::int64_t nextAMs = (aIndex < totalAudioChunks) ? (static_cast<std::int64_t>(aIndex) * 10) : 1000000;
        if (nextVMs <= nextAMs && vIndex < totalVideoFrames) {
            std::memset(yPlane.data(), static_cast<int>(40 + (vIndex * 3) % 180), yPlane.size());
            VideoFrame vf;
            vf.width = width;
            vf.height = height;
            vf.format = PixelFormat::Yuv420p;
            vf.ptsMs = nextVMs;
            vf.data[0] = yPlane.data();
            vf.data[1] = uPlane.data();
            vf.data[2] = vPlane.data();
            vf.linesize[0] = width;
            vf.linesize[1] = width / 2;
            vf.linesize[2] = width / 2;
            if (!muxer.writeVideoFrame(vf)) {
                return false;
            }
            ++vIndex;
        } else if (aIndex < totalAudioChunks) {
            for (int i = 0; i < kAudioChunkFrames; ++i) {
                const double t = static_cast<double>(aIndex * kAudioChunkFrames + i) / 48000.0;
                const float sample = static_cast<float>(0.25 * std::sin(2.0 * 3.14159265358979323846 * 440.0 * t));
                pcm[static_cast<std::size_t>(i) * 2u] = sample;
                pcm[static_cast<std::size_t>(i) * 2u + 1u] = sample;
            }
            AudioChunk ac;
            ac.interleavedPcm = pcm.data();
            ac.numFrames = kAudioChunkFrames;
            ac.sampleRate = 48000;
            ac.channels = 2;
            ac.ptsMs = nextAMs;
            if (!muxer.writeAudioChunk(ac)) {
                return false;
            }
            ++aIndex;
        }
    }
    return muxer.finalize();
}

struct DemuxSummary {
    bool ok = false;
    int videoStreams = 0;
    int audioStreams = 0;
    int width = 0;
    int height = 0;
    bool firstVideoKeyframe = false;
    double durationSec = 0.0;
    double videoSpanSec = 0.0;
    double audioSpanSec = 0.0;
};

DemuxSummary inspectOutputMedia(const std::wstring& path) {
    DemuxSummary summary;
    AVFormatContext* fmt = nullptr;
    const std::string utf8 = wideToUtf8Local(path);
    if (avformat_open_input(&fmt, utf8.c_str(), nullptr, nullptr) < 0 || fmt == nullptr) {
        return summary;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return summary;
    }
    int vIdx = -1;
    int aIdx = -1;
    for (unsigned int i = 0; i < fmt->nb_streams; ++i) {
        const AVCodecParameters* par = fmt->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO) {
            ++summary.videoStreams;
            if (vIdx < 0) {
                vIdx = static_cast<int>(i);
                summary.width = par->width;
                summary.height = par->height;
            }
        } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++summary.audioStreams;
            if (aIdx < 0) {
                aIdx = static_cast<int>(i);
            }
        }
    }
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        summary.durationSec = static_cast<double>(fmt->duration) / static_cast<double>(AV_TIME_BASE);
    }

    AVPacket* pkt = av_packet_alloc();
    bool gotFirstV = false;
    double vMin = 1e9;
    double vMax = -1e9;
    double aMin = 1e9;
    double aMax = -1e9;
    while (av_read_frame(fmt, pkt) >= 0) {
        AVStream* st = fmt->streams[pkt->stream_index];
        const std::int64_t ts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
        const double sec = (ts != AV_NOPTS_VALUE) ? (static_cast<double>(ts) * av_q2d(st->time_base)) : 0.0;
        const double dur = (pkt->duration > 0) ? (static_cast<double>(pkt->duration) * av_q2d(st->time_base)) : 0.0;
        if (pkt->stream_index == vIdx) {
            if (!gotFirstV) {
                gotFirstV = true;
                summary.firstVideoKeyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            }
            vMin = std::min(vMin, sec);
            vMax = std::max(vMax, sec + dur);
        } else if (pkt->stream_index == aIdx) {
            aMin = std::min(aMin, sec);
            aMax = std::max(aMax, sec + dur);
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    if (vMax >= vMin) {
        summary.videoSpanSec = vMax - vMin;
    }
    if (aMax >= aMin) {
        summary.audioSpanSec = aMax - aMin;
    }
    summary.ok = (summary.videoStreams > 0 || summary.audioStreams > 0);
    avformat_close_input(&fmt);
    return summary;
}

bool checkMoovBeforeMdat(const std::wstring& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff total = file.tellg();
    file.seekg(0, std::ios::beg);
    std::streamoff pos = 0;
    std::streamoff moovPos = -1;
    std::streamoff mdatPos = -1;
    while (pos + 8 <= total) {
        file.seekg(pos, std::ios::beg);
        unsigned char header[8] = {};
        file.read(reinterpret_cast<char*>(header), 8);
        if (!file) {
            break;
        }
        std::uint64_t size = (static_cast<std::uint64_t>(header[0]) << 24) |
                             (static_cast<std::uint64_t>(header[1]) << 16) |
                             (static_cast<std::uint64_t>(header[2]) << 8) | static_cast<std::uint64_t>(header[3]);
        if (std::memcmp(header + 4, "moov", 4) == 0 && moovPos < 0) {
            moovPos = pos;
        } else if (std::memcmp(header + 4, "mdat", 4) == 0 && mdatPos < 0) {
            mdatPos = pos;
        }
        if (size < 8) {
            break;
        }
        pos += static_cast<std::streamoff>(size);
    }
    return moovPos >= 0 && mdatPos >= 0 && moovPos < mdatPos;
}

}  // namespace

// TPly001：MP4 / MOV / AVI / FLV / WAV 五格式打开、解码 BGRA、Seek < 100ms、倍速切换与 SRT 字幕查询
TEST(TPly001MultiFormatOpenAndSeek, PlaysFiveFormatsSeeksFastAndParsesSrt) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_ply001");
    ASSERT_FALSE(dir.empty());

    struct FormatCase {
        const wchar_t* name;
        ContainerFormat container;
        bool hasVideo;
        bool hasAudio;
    };
    const FormatCase cases[] = {
        {L"sample.mp4", ContainerFormat::Mp4, true, true},
        {L"sample.mov", ContainerFormat::Mov, true, true},
        {L"sample.avi", ContainerFormat::Avi, true, true},
        {L"sample.flv", ContainerFormat::Flv, true, true},
        {L"sample.wav", ContainerFormat::Wav, false, true},
    };

    for (const FormatCase& tc : cases) {
        const std::wstring path = dir + L"\\" + tc.name;
        ASSERT_TRUE(generateSyntheticMedia(path, tc.container, 320, 180, 2, tc.hasVideo, tc.hasAudio))
            << "测试媒体生成失败: " << wideToUtf8Local(path);

        FFmpegPlayerEngine player;
        std::atomic<int> decodedFrames{0};
        std::atomic<int> lastW{0};
        std::atomic<int> lastH{0};
        player.setVideoFrameCallback([&](const std::uint8_t* bgra, int w, int h, int stride, std::int64_t) {
            if (bgra != nullptr && w > 0 && h > 0 && stride >= w * 4) {
                ++decodedFrames;
                lastW.store(w);
                lastH.store(h);
            }
        });

        std::string err;
        ASSERT_TRUE(player.open(path, &err)) << wideToUtf8Local(path) << " err=" << err;
        const MediaInfo info = player.mediaInfo();
        EXPECT_EQ(info.hasVideo, tc.hasVideo);
        EXPECT_EQ(info.hasAudio, tc.hasAudio);
        EXPECT_GE(info.durationMs, 1500);
        if (tc.hasVideo) {
            EXPECT_EQ(info.width, 320);
            EXPECT_EQ(info.height, 180);
            EXPECT_GE(decodedFrames.load(), 1) << "打开视频必须立即解码首帧 BGRA";
            EXPECT_EQ(lastW.load(), 320);
            EXPECT_EQ(lastH.load(), 180);
        }

        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(player.seekMs(900));
        const auto seekMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("[TPly001] %s duration=%lldms seek=%lldms\n", wideToUtf8Local(tc.name).c_str(),
                    static_cast<long long>(info.durationMs), static_cast<long long>(seekMs));
        EXPECT_LT(seekMs, 100) << "Seek 响应耗时必须 < 100ms";

        // 测试 0.5x / 1.5x / 2.0x 倍速与音量控制
        player.setVolume(0.0f);  // 静音不打扰宿主机
        for (double rate : {0.5, 1.5, 2.0}) {
            player.setPlaybackRate(rate);
            EXPECT_NEAR(player.playbackRate(), rate, 1e-6);
        }
        ASSERT_TRUE(player.play());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        player.pause();
        EXPECT_EQ(player.state(), PlayerState::Paused);
        player.close();
        EXPECT_FALSE(player.isOpen());
    }

    // SRT 字幕解析（UTF-8 BOM + ASS/HTML 标签清洗 + 时间轴查询）
    const std::wstring srtPath = dir + L"\\demo.srt";
    {
        std::ofstream f(srtPath, std::ios::binary);
        const std::string content =
            "\xEF\xBB\xBF"
            "1\r\n"
            "00:00:00,500 --> 00:00:02,000\r\n"
            "{\\an8}<font color=\"red\">你好 WPSRecorder</font>\r\n"
            "\r\n"
            "2\r\n"
            "00:00:02,500 --> 00:00:04,000\r\n"
            "第二句字幕\r\n";
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    SrtSubtitleParser srt;
    std::string srtErr;
    ASSERT_TRUE(srt.loadFromFile(srtPath, &srtErr)) << srtErr;
    EXPECT_EQ(srt.cues().size(), 2u);
    EXPECT_EQ(srt.subtitleAtMs(200), "");
    EXPECT_EQ(srt.subtitleAtMs(1200), "你好 WPSRecorder");
    EXPECT_EQ(srt.subtitleAtMs(3000), "第二句字幕");

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TPly002：协议白名单与安全门禁拦截网络 URL、UNC、设备路径及恶意外部引用/畸形媒体
TEST(TPly002ProtocolWhitelistBlocksUnsafeInput, RejectsNetworkUncDeviceAndMalformedInputs) {
    FFmpegPlayerEngine player;
    std::string err;

    EXPECT_FALSE(player.open(L"http://127.0.0.1:8080/evil.mp4", &err));
    EXPECT_FALSE(err.empty());

    err.clear();
    EXPECT_FALSE(player.open(L"\\\\evil-server\\share\\video.mp4", &err));
    EXPECT_FALSE(err.empty());

    err.clear();
    EXPECT_FALSE(player.open(L"\\\\.\\NUL", &err));
    EXPECT_FALSE(err.empty());

    // 伪造含外部 http:// dref 引用的恶意 .mov：protocol_whitelist="file" 必须拒绝外连且返回失败
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_ply002");
    ASSERT_FALSE(dir.empty());
    const std::wstring evilMov = dir + L"\\evil_ssrf.mov";
    {
        std::ofstream f(evilMov, std::ios::binary);
        const char fakePayload[] =
            "\x00\x00\x00\x14" "ftypqt  \x00\x00\x02\x00qt  "
            "\x00\x00\x00\x24" "url \x00\x00\x00\x00http://127.0.0.1:9/ssrf.m3u8\x00";
        f.write(fakePayload, sizeof(fakePayload) - 1);
    }
    err.clear();
    EXPECT_FALSE(player.open(evilMov, &err)) << "恶意外部引用 .mov 必须被安全门禁拒绝";

    // 剪辑引擎同样拦截非法输入与系统目录输出
    TrimRequest badTrim;
    badTrim.inputPath = L"http://127.0.0.1:9/a.mp4";
    badTrim.outputPath = dir + L"\\out.mp4";
    badTrim.startMs = 0;
    badTrim.endMs = 1000;
    std::atomic<bool> cancel{false};
    err.clear();
    EXPECT_FALSE(MediaEditorEngine::trim(badTrim, nullptr, cancel, &err));

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TEdt001：4 秒样片执行 Trim（无损 + 精准 AVFilterGraph）、Split（2000ms 拆 2 段）与 Merge（无损 + 异参重编码）
TEST(TEdt001TrimSplitMergeAndFfprobeVerify, ExecutesFullEditPipelineAndVerifiesStreams) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_edt001");
    ASSERT_FALSE(dir.empty());

    const std::wstring src4s = dir + L"\\source_4s.mp4";
    ASSERT_TRUE(generateSyntheticMedia(src4s, ContainerFormat::Mp4, 320, 180, 4, true, true));

    std::atomic<bool> cancel{false};
    std::string err;

    // 1a. Trim 无损模式 [1000ms, 3000ms]
    const std::wstring trimLosslessPath = dir + L"\\trim_lossless.mp4";
    {
        TrimRequest req;
        req.inputPath = src4s;
        req.outputPath = trimLosslessPath;
        req.startMs = 1000;
        req.endMs = 3000;
        req.losslessStreamCopy = true;
        int lastPct = 0;
        ASSERT_TRUE(MediaEditorEngine::trim(req, [&](int p) { lastPct = p; }, cancel, &err)) << err;
        EXPECT_EQ(lastPct, 100);
        EXPECT_TRUE(checkMoovBeforeMdat(trimLosslessPath)) << "无损裁剪 MP4 必须满足 +faststart (moov < mdat)";
        const DemuxSummary info = inspectOutputMedia(trimLosslessPath);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_TRUE(info.firstVideoKeyframe) << "无损裁剪首帧必须为 IDR 关键帧，杜绝黑屏";
        EXPECT_GE(info.durationSec, 1.5);
        EXPECT_LE(info.durationSec, 3.6);
    }

    // 1b. Trim 精准模式 [1000ms, 3000ms]（视频重编码 + AVFilterGraph 流式音频裁剪）
    const std::wstring trimPrecisePath = dir + L"\\trim_precise.mp4";
    {
        TrimRequest req;
        req.inputPath = src4s;
        req.outputPath = trimPrecisePath;
        req.startMs = 1000;
        req.endMs = 3000;
        req.losslessStreamCopy = false;
        ASSERT_TRUE(MediaEditorEngine::trim(req, nullptr, cancel, &err)) << err;
        EXPECT_TRUE(checkMoovBeforeMdat(trimPrecisePath));
        const DemuxSummary info = inspectOutputMedia(trimPrecisePath);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_TRUE(info.firstVideoKeyframe);
        EXPECT_NEAR(info.durationSec, 2.0, 0.35);
        EXPECT_LT(std::fabs(info.videoSpanSec - info.audioSpanSec), 0.15);
    }

    // 2. Split：在 2000ms 拆分 4 秒样片为 2 段独立可播 MP4
    std::vector<std::wstring> splitOutputs;
    {
        SplitRequest req;
        req.inputPath = src4s;
        req.outputDir = dir;
        req.baseName = L"split_demo";
        req.splitPointsMs = {2000};
        req.losslessStreamCopy = false;
        ASSERT_TRUE(MediaEditorEngine::split(req, splitOutputs, nullptr, cancel, &err)) << err;
        ASSERT_EQ(splitOutputs.size(), 2u);
        for (const std::wstring& part : splitOutputs) {
            const DemuxSummary info = inspectOutputMedia(part);
            ASSERT_TRUE(info.ok);
            EXPECT_EQ(info.videoStreams, 1);
            EXPECT_EQ(info.audioStreams, 1);
            EXPECT_TRUE(info.firstVideoKeyframe);
            EXPECT_NEAR(info.durationSec, 2.0, 0.4);
        }
    }

    // 3a. Merge 同参快速无损合并：将 2 段合并回 1 段 4 秒完整 MP4
    const std::wstring mergedLosslessPath = dir + L"\\merged_lossless.mp4";
    {
        MergeRequest req;
        req.inputPaths = splitOutputs;
        req.outputPath = mergedLosslessPath;
        ASSERT_TRUE(MediaEditorEngine::merge(req, nullptr, cancel, &err)) << err;
        EXPECT_TRUE(checkMoovBeforeMdat(mergedLosslessPath));
        const DemuxSummary info = inspectOutputMedia(mergedLosslessPath);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_TRUE(info.firstVideoKeyframe);
        EXPECT_NEAR(info.durationSec, 4.0, 0.5);
        EXPECT_LT(std::fabs(info.videoSpanSec - info.audioSpanSec), 0.25);
    }

    // 3b. Merge 异参自适应重编码合并：320x180 MP4 + 480x270 MOV 混拼
    const std::wstring otherResMov = dir + L"\\other_480x270.mov";
    ASSERT_TRUE(generateSyntheticMedia(otherResMov, ContainerFormat::Mov, 480, 270, 2, true, true));
    const std::wstring mergedTranscodePath = dir + L"\\merged_transcode.mp4";
    {
        MergeRequest req;
        req.inputPaths = {splitOutputs[0], otherResMov};
        req.outputPath = mergedTranscodePath;
        ASSERT_TRUE(MediaEditorEngine::merge(req, nullptr, cancel, &err)) << err;
        const DemuxSummary info = inspectOutputMedia(mergedTranscodePath);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_EQ(info.width, 320);
        EXPECT_EQ(info.height, 180);
        EXPECT_NEAR(info.durationSec, 4.0, 0.6);
    }

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TPly003：多线程异步 Seek (< 15ms 瞬时返回)、动态分辨率降采样与胶片轨缩略图抽取
TEST(TPly003AsyncSeekAndFilmstripThumbnails, SeeksNonBlockingDownscalesAndExtractsThumbnails) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_ply003");
    ASSERT_FALSE(dir.empty());

    const std::wstring srcPath = dir + L"\\hd_3s.mp4";
    ASSERT_TRUE(generateSyntheticMedia(srcPath, ContainerFormat::Mp4, 640, 360, 3, true, true));

    FFmpegPlayerEngine player;
    player.setMaxVideoOutputSize(320, 180);

    std::atomic<int> frameCount{0};
    std::atomic<int> maxSeenW{0};
    std::atomic<int> maxSeenH{0};
    player.setVideoFrameCallback([&](const std::uint8_t* bgra, int w, int h, int stride, std::int64_t) {
        if (bgra != nullptr && w > 0 && h > 0 && stride >= w * 4) {
            ++frameCount;
            if (w > maxSeenW.load()) {
                maxSeenW.store(w);
            }
            if (h > maxSeenH.load()) {
                maxSeenH.store(h);
            }
        }
    });

    std::string err;
    ASSERT_TRUE(player.open(srcPath, &err)) << err;
    const MediaInfo info = player.mediaInfo();
    EXPECT_EQ(info.width, 640);
    EXPECT_EQ(info.height, 360);
    EXPECT_GE(frameCount.load(), 1);
    EXPECT_LE(maxSeenW.load(), 320) << "动态降采样上限应约束输出宽度 <= 320";
    EXPECT_LE(maxSeenH.load(), 180) << "动态降采样上限应约束输出高度 <= 180";

    player.setVolume(0.0f);
    ASSERT_TRUE(player.play());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    // 播放中连续 10 次高频异步 seekMs()，每次必须 < 15ms 立即返回
    const std::int64_t seekTargets[] = {200, 1800, 500, 2400, 900, 2100, 100, 1500, 2600, 1200};
    long long maxSeekCallMs = 0;
    for (std::int64_t target : seekTargets) {
        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(player.seekMs(target));
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        maxSeekCallMs = std::max(maxSeekCallMs, static_cast<long long>(elapsedMs));
        EXPECT_LT(elapsedMs, 15) << "异步 seekMs() 调用线程耗时过高: " << elapsedMs << "ms";
    }
    const int framesBefore = frameCount.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(220));
    EXPECT_GT(frameCount.load(), framesBefore) << "连续异步 Seek 后解码管线应持续产出视频帧";

    // 暂停态高频 Seek 同样走非阻塞预览线程
    player.pause();
    for (std::int64_t target : {400, 1600, 2500}) {
        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(player.seekMs(target));
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_LT(elapsedMs, 15);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    player.close();

    // 胶片轨缩略图抽取测试
    std::vector<FilmstripThumbnail> thumbs;
    std::atomic<bool> cancel{false};
    ASSERT_TRUE(FFmpegPlayerEngine::extractFilmstripThumbnails(srcPath, 6, 160, 90, thumbs, cancel));
    ASSERT_EQ(thumbs.size(), 6u);
    std::int64_t prevPts = -1;
    for (const FilmstripThumbnail& th : thumbs) {
        EXPECT_GT(th.width, 0);
        EXPECT_LE(th.width, 160);
        EXPECT_GT(th.height, 0);
        EXPECT_LE(th.height, 90);
        EXPECT_EQ(th.bgra.size(), static_cast<std::size_t>(th.width) * static_cast<std::size_t>(th.height) * 4u);
        EXPECT_GE(th.ptsMs, prevPts);
        prevPts = th.ptsMs;
    }
    std::printf("[TPly003] maxSeekCallMs=%lldms thumbs=%zu (%dx%d)\n", maxSeekCallMs, thumbs.size(),
                thumbs[0].width, thumbs[0].height);

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TEdt002：时间轴多片段导出（去中段拼接 + 跨文件异分辨率多片段时间轴导出）
TEST(TEdt002TimelineDeleteMiddleAndMultiClipExport, ExportsMiddleRemovedAndCrossFileTimelines) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_edt002");
    ASSERT_FALSE(dir.empty());

    const std::wstring src4s = dir + L"\\clip_a_4s.mp4";
    const std::wstring srcMov = dir + L"\\clip_b_2s.mov";
    ASSERT_TRUE(generateSyntheticMedia(src4s, ContainerFormat::Mp4, 320, 180, 4, true, true));
    ASSERT_TRUE(generateSyntheticMedia(srcMov, ContainerFormat::Mov, 480, 270, 2, true, true));

    std::atomic<bool> cancel{false};
    std::string err;

    // 场景 1：单文件去中段（保留 [0, 1200ms] 与 [2600ms, 4000ms]，总预计约 2.6s）
    const std::wstring noMiddleOut = dir + L"\\timeline_no_middle.mp4";
    {
        TimelineExportRequest req;
        req.outputPath = noMiddleOut;
        req.losslessPreferred = false;
        req.clips = {
            TimelineClipSpec{src4s, 0, 1200},
            TimelineClipSpec{src4s, 2600, 4000},
        };
        int lastPct = 0;
        ASSERT_TRUE(MediaEditorEngine::exportTimeline(req, [&](int p) { lastPct = p; }, cancel, &err)) << err;
        EXPECT_EQ(lastPct, 100);
        EXPECT_TRUE(checkMoovBeforeMdat(noMiddleOut));
        const DemuxSummary info = inspectOutputMedia(noMiddleOut);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_TRUE(info.firstVideoKeyframe);
        EXPECT_NEAR(info.durationSec, 2.6, 0.5);
        EXPECT_LT(std::fabs(info.videoSpanSec - info.audioSpanSec), 0.3);
        std::printf("[TEdt002] middle-removed duration=%.2fs vSpan=%.2fs aSpan=%.2fs\n", info.durationSec,
                    info.videoSpanSec, info.audioSpanSec);
    }

    // 场景 2：跨文件异分辨率时间轴混拼（320x180 MP4 [0, 1500] + 480x270 MOV [500, 2000]，总预计约 3.0s）
    const std::wstring crossFileOut = dir + L"\\timeline_cross_file.mp4";
    {
        TimelineExportRequest req;
        req.outputPath = crossFileOut;
        req.losslessPreferred = false;
        req.clips = {
            TimelineClipSpec{src4s, 0, 1500},
            TimelineClipSpec{srcMov, 500, 2000},
        };
        err.clear();
        ASSERT_TRUE(MediaEditorEngine::exportTimeline(req, nullptr, cancel, &err)) << err;
        EXPECT_TRUE(checkMoovBeforeMdat(crossFileOut));
        const DemuxSummary info = inspectOutputMedia(crossFileOut);
        ASSERT_TRUE(info.ok);
        EXPECT_EQ(info.videoStreams, 1);
        EXPECT_EQ(info.audioStreams, 1);
        EXPECT_TRUE(info.firstVideoKeyframe);
        EXPECT_NEAR(info.durationSec, 3.0, 0.6);
        std::printf("[TEdt002] cross-file duration=%.2fs res=%dx%d\n", info.durationSec, info.width, info.height);
    }

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TPly004：播放态多次 Seek 后音频与视频双跳过目标对齐，首帧音画差 < 60ms 且不回退到旧关键帧
TEST(TPly004SeekAvSync, PostSeekAudioAndVideoPtsStayTightlyAligned) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_ply004");
    ASSERT_FALSE(dir.empty());

    const std::wstring srcPath = dir + L"\\avsync_4s.mp4";
    ASSERT_TRUE(generateSyntheticMedia(srcPath, ContainerFormat::Mp4, 320, 180, 4, true, true));

    FFmpegPlayerEngine player;
    player.setVolume(0.0f);  // 静音测试不打扰宿主机

    std::atomic<std::uint64_t> minSerial{UINT64_MAX};
    std::atomic<std::int64_t> firstVideoPts{-1};
    std::atomic<std::int64_t> firstAudioPts{-1};

    player.setVideoFrameCallback([&](const std::uint8_t*, int, int, int, std::int64_t ptsMs) {
        if (player.lastVideoFrameSerial() > minSerial.load(std::memory_order_acquire)) {
            std::int64_t expected = -1;
            firstVideoPts.compare_exchange_strong(expected, ptsMs, std::memory_order_acq_rel);
        }
    });
    player.setAudioFramePtsCallback([&](std::int64_t ptsMs) {
        if (player.lastAudioFrameSerial() > minSerial.load(std::memory_order_acquire)) {
            std::int64_t expected = -1;
            firstAudioPts.compare_exchange_strong(expected, ptsMs, std::memory_order_acq_rel);
        }
    });

    std::string err;
    ASSERT_TRUE(player.open(srcPath, &err)) << err;
    ASSERT_TRUE(player.play());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    for (std::int64_t target : {1350LL, 2750LL, 650LL}) {
        firstVideoPts.store(-1, std::memory_order_release);
        firstAudioPts.store(-1, std::memory_order_release);
        minSerial.store(player.playbackSerial(), std::memory_order_release);
        ASSERT_TRUE(player.seekMs(target));

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(900);
        while (std::chrono::steady_clock::now() < deadline) {
            if (firstVideoPts.load(std::memory_order_acquire) >= 0 &&
                firstAudioPts.load(std::memory_order_acquire) >= 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const std::int64_t vPts = firstVideoPts.load(std::memory_order_acquire);
        const std::int64_t aPts = firstAudioPts.load(std::memory_order_acquire);
        ASSERT_GE(vPts, 0) << "Seek target=" << target << "ms 后未收到视频帧";
        ASSERT_GE(aPts, 0) << "Seek target=" << target << "ms 后未收到音频帧";
        const std::int64_t avDelta = std::llabs(vPts - aPts);
        std::printf("[TPly004] target=%lldms vPts=%lldms aPts=%lldms delta=%lldms\n",
                    static_cast<long long>(target), static_cast<long long>(vPts), static_cast<long long>(aPts),
                    static_cast<long long>(avDelta));
        EXPECT_GE(vPts, target - 120) << "视频不应回退到远早于目标点的旧关键帧";
        EXPECT_GE(aPts, target - 120) << "音频不应回退到远早于目标点的旧关键帧";
        EXPECT_LT(avDelta, 60) << "Seek 后首帧音画差值必须 < 60ms";
    }

    player.close();
    wpsrecorder::test::removeFlatDirectory(dir);
}

// TSub001：SRT 内存编辑/序列化/落盘回环 + 含空格单引号路径的硬字幕烧录与像素级亮度验证
TEST(TSub001EditSerializeAndBurnHardSubtitles, EditsSavesAndBurnsReadableHardSubtitles) {
    const std::wstring rootDir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_sub001");
    ASSERT_FALSE(rootDir.empty());
    const std::wstring specialDir = rootDir + L"\\sub 'burn' test";
    ASSERT_NE(::CreateDirectoryW(specialDir.c_str(), nullptr), FALSE);

    // 生成 2 秒深蓝黑底 640x360 视频 + 音频，确保未烧录前底部区域零高亮像素
    const std::wstring srcVideo = specialDir + L"\\dark_src.mp4";
    {
        EncoderConfig cfg;
        cfg.container = ContainerFormat::Mp4;
        cfg.outputPath = srcVideo;
        cfg.width = 640;
        cfg.height = 360;
        cfg.fps = 25;
        cfg.hasVideo = true;
        cfg.hasAudio = true;
        cfg.audioSampleRate = 48000;
        cfg.audioChannels = 2;
        cfg.encoderPreference = VideoEncoderPreference::SoftwareX264;
        MediaEncoderMuxer muxer;
        ASSERT_TRUE(muxer.open(cfg));
        std::vector<std::uint8_t> yPlane(640u * 360u, 24);
        std::vector<std::uint8_t> uPlane(320u * 180u, 128);
        std::vector<std::uint8_t> vPlane(320u * 180u, 128);
        std::vector<float> pcm(480u * 2u, 0.0f);
        for (int f = 0; f < 50; ++f) {
            VideoFrame vf;
            vf.width = 640;
            vf.height = 360;
            vf.format = PixelFormat::Yuv420p;
            vf.ptsMs = static_cast<std::int64_t>(f) * 40;
            vf.data[0] = yPlane.data();
            vf.data[1] = uPlane.data();
            vf.data[2] = vPlane.data();
            vf.linesize[0] = 640;
            vf.linesize[1] = 320;
            vf.linesize[2] = 320;
            ASSERT_TRUE(muxer.writeVideoFrame(vf));
            for (int a = 0; a < 4; ++a) {
                AudioChunk ac;
                ac.ptsMs = vf.ptsMs + static_cast<std::int64_t>(a) * 10;
                ac.sampleRate = 48000;
                ac.channels = 2;
                ac.numFrames = 480;
                ac.interleavedPcm = pcm.data();
                ASSERT_TRUE(muxer.writeAudioChunk(ac));
            }
        }
        ASSERT_TRUE(muxer.finalize());
    }

    // 1. 验证 setCues / serializeToSrt / saveToFile 往返一致性与标签清洗
    SrtSubtitleParser editor;
    editor.setCues({
        SrtCue{100, 1900, "<b>WPSRecorder</b> 硬字幕测试 Subtitle 2026"},
        SrtCue{0, 80, "{\\an8}开头校验"},
    });
    const std::string serialized = editor.serializeToSrt();
    EXPECT_NE(serialized.find("00:00:00,100 --> 00:00:01,900"), std::string::npos);
    EXPECT_EQ(serialized.find("<b>"), std::string::npos);
    EXPECT_EQ(serialized.find("\\an8"), std::string::npos);

    const std::wstring srtPath = specialDir + L"\\my 'sub' file.srt";
    std::string err;
    ASSERT_TRUE(editor.saveToFile(srtPath, &err)) << err;

    SrtSubtitleParser reloaded;
    ASSERT_TRUE(reloaded.loadFromFile(srtPath, &err)) << err;
    ASSERT_EQ(reloaded.cues().size(), 2u);
    EXPECT_EQ(reloaded.subtitleAtMs(1000), "WPSRecorder 硬字幕测试 Subtitle 2026");

    // 2. 通过含空格与单引号的 srtPath 烧录硬字幕并校验 +faststart / 音画轨 / 像素烧录结果
    const std::wstring burnedOut = specialDir + L"\\burned_out.mp4";
    HardSubtitleRequest req;
    req.inputVideoPath = srcVideo;
    req.srtPath = srtPath;
    req.outputPath = burnedOut;
    std::atomic<bool> cancel{false};
    int lastPct = 0;
    ASSERT_TRUE(MediaEditorEngine::burnHardSubtitles(
        req, [&](int pct) { lastPct = pct; }, cancel, &err))
        << err;
    EXPECT_EQ(lastPct, 100);
    EXPECT_TRUE(checkMoovBeforeMdat(burnedOut));

    const DemuxSummary info = inspectOutputMedia(burnedOut);
    ASSERT_TRUE(info.ok);
    EXPECT_EQ(info.videoStreams, 1);
    EXPECT_EQ(info.audioStreams, 1);
    EXPECT_EQ(info.width, 640);
    EXPECT_EQ(info.height, 360);
    EXPECT_NEAR(info.durationSec, 2.0, 0.35);

    // 3. 解码第 1 秒附近帧，验证底部字幕带出现清晰纯白高亮字形像素，而顶部背景保持深暗
    std::vector<FilmstripThumbnail> thumbs;
    ASSERT_TRUE(FFmpegPlayerEngine::extractFilmstripThumbnails(burnedOut, 3, 640, 360, thumbs, cancel));
    ASSERT_GE(thumbs.size(), 2u);
    const FilmstripThumbnail& mid = thumbs[1];
    ASSERT_EQ(mid.width, 640);
    ASSERT_EQ(mid.height, 360);

    int topBrightPixels = 0;
    int bottomBrightPixels = 0;
    for (int y = 0; y < mid.height; ++y) {
        const std::uint8_t* row = mid.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(mid.width) * 4u;
        for (int x = 0; x < mid.width; ++x) {
            const int b = row[static_cast<std::size_t>(x) * 4u + 0u];
            const int g = row[static_cast<std::size_t>(x) * 4u + 1u];
            const int r = row[static_cast<std::size_t>(x) * 4u + 2u];
            if (r > 190 && g > 190 && b > 190) {
                if (y < mid.height / 2) {
                    ++topBrightPixels;
                } else if (y >= (mid.height * 65) / 100) {
                    ++bottomBrightPixels;
                }
            }
        }
    }
    std::printf("[TSub001] topBright=%d bottomBright=%d dur=%.2fs\n", topBrightPixels, bottomBrightPixels,
                info.durationSec);
    EXPECT_EQ(topBrightPixels, 0) << "上半区背景应保持纯净无高亮噪点";
    EXPECT_GT(bottomBrightPixels, 150) << "底部字幕区必须烧录出清晰的亮白硬字幕像素";

    ::DeleteFileW(burnedOut.c_str());
    ::DeleteFileW(srtPath.c_str());
    ::DeleteFileW(srcVideo.c_str());
    ::RemoveDirectoryW(specialDir.c_str());
    wpsrecorder::test::removeFlatDirectory(rootDir);
}

// TTts001：本机 Windows SAPI 5 离线语音合成 WAV + FFmpeg amix 原声与旁白混音导出（视频无损 Stream Copy + faststart）
TEST(TTts001SynthesizeAndMixNarration, SynthesizesLocalVoiceAndMixesIntoMp4) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_tts001");
    ASSERT_FALSE(dir.empty());

    const std::wstring srcVideo = dir + L"\\orig_3s.mp4";
    ASSERT_TRUE(generateSyntheticMedia(srcVideo, ContainerFormat::Mp4, 320, 180, 3, true, true));

    std::string err;
    const std::vector<TtsVoiceInfo> voices = TtsNarrationEngine::enumerateVoices(&err);
    std::printf("[TTts001] enumerated local SAPI voices=%zu\n", voices.size());
    for (const TtsVoiceInfo& v : voices) {
        std::printf("[TTts001]   voice: %s (lang=%s)\n", v.name.c_str(), v.language.c_str());
    }

    const auto isLowIntegrityProcess = []() -> bool {
        HANDLE hTok = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &hTok) == FALSE) {
            return false;
        }
        DWORD needed = 0;
        ::GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &needed);
        std::vector<std::uint8_t> buf(needed);
        bool low = false;
        if (needed > 0 && ::GetTokenInformation(hTok, TokenIntegrityLevel, buf.data(), needed, &needed) != FALSE) {
            const auto* lbl = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
            if (lbl->Label.Sid != nullptr) {
                const PUCHAR cnt = ::GetSidSubAuthorityCount(lbl->Label.Sid);
                if (cnt != nullptr && *cnt > 0) {
                    const DWORD rid = *::GetSidSubAuthority(lbl->Label.Sid, static_cast<DWORD>(*cnt - 1));
                    low = (rid < SECURITY_MANDATORY_MEDIUM_RID);
                }
            }
        }
        ::CloseHandle(hTok);
        return low;
    };

    const std::wstring narrWav = dir + L"\\narration.wav";
    bool synthesizedBySapi = false;
    if (!voices.empty()) {
        TtsSynthesizeRequest ttsReq;
        ttsReq.textUtf8 = "你好，这是 WPSRecorder 本地离线 AI 旁白配音测试。";
        ttsReq.voiceId = voices[0].id;
        ttsReq.rateDelta = 0;
        ttsReq.volumePct = 95;
        ttsReq.outputWavPath = narrWav;
        synthesizedBySapi = TtsNarrationEngine::synthesizeToWav(ttsReq, &err);
        if (!synthesizedBySapi && isLowIntegrityProcess() && err.find("0x80045040") != std::string::npos) {
            std::printf("[TTts001] Low-IL workspace note: %s (continuing amix verification with synthetic WAV)\n",
                        err.c_str());
        } else {
            ASSERT_TRUE(synthesizedBySapi) << err;
        }
    }
    if (synthesizedBySapi) {
        // 校验 RIFF / WAVE 头部与有效音频负载
        std::ifstream wavIn(narrWav, std::ios::binary | std::ios::ate);
        ASSERT_TRUE(wavIn.is_open());
        const auto wavBytes = wavIn.tellg();
        EXPECT_GT(static_cast<std::int64_t>(wavBytes), 1000LL);
        wavIn.seekg(0, std::ios::beg);
        char hdr[12] = {};
        wavIn.read(hdr, 12);
        EXPECT_EQ(std::string(hdr, 4), "RIFF");
        EXPECT_EQ(std::string(hdr + 8, 4), "WAVE");
        std::printf("[TTts001] synthesized WAV bytes=%lld\n", static_cast<long long>(wavBytes));
    } else {
        // Low-IL 或无语音包容器回退：生成合成 WAV 以确保 amix 混音链路 100% 实测覆盖
        ASSERT_TRUE(generateSyntheticMedia(narrWav, ContainerFormat::Wav, 0, 0, 2, false, true));
    }

    const std::wstring mixedOut = dir + L"\\mixed_out.mp4";
    MixNarrationRequest mixReq;
    mixReq.inputVideoPath = srcVideo;
    mixReq.narrationWavPath = narrWav;
    mixReq.outputPath = mixedOut;
    mixReq.insertOffsetMs = 500;
    mixReq.originalVolume = 0.55f;
    mixReq.narrationVolume = 1.0f;

    std::atomic<bool> cancel{false};
    int lastPct = 0;
    ASSERT_TRUE(MediaEditorEngine::mixNarrationAudio(
        mixReq, [&](int pct) { lastPct = pct; }, cancel, &err))
        << err;
    EXPECT_EQ(lastPct, 100);
    EXPECT_TRUE(checkMoovBeforeMdat(mixedOut));

    const DemuxSummary info = inspectOutputMedia(mixedOut);
    ASSERT_TRUE(info.ok);
    EXPECT_EQ(info.videoStreams, 1);
    EXPECT_EQ(info.audioStreams, 1);
    EXPECT_EQ(info.width, 320);
    EXPECT_EQ(info.height, 180);
    EXPECT_TRUE(info.firstVideoKeyframe);
    EXPECT_NEAR(info.durationSec, 3.0, 0.5);
    std::printf("[TTts001] mixed MP4 dur=%.2fs streams(v=%d,a=%d) res=%dx%d\n", info.durationSec, info.videoStreams,
                info.audioStreams, info.width, info.height);

    wpsrecorder::test::removeFlatDirectory(dir);
}

// TTts002：AI 旁白异常路径/空文本/非法设备路径健壮性 + 完整性分级提示 + 常规完整性合规合成清理校验
TEST(TTts002LowIntegrityAndErrorHandling, RejectsBadInputsAndSynthesizesCleanlyAtMediumIL) {
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_tts002");
    ASSERT_FALSE(dir.empty());

    std::string err;
    TtsSynthesizeRequest badEmpty;
    badEmpty.textUtf8.clear();
    badEmpty.outputWavPath = dir + L"\\empty.wav";
    EXPECT_FALSE(TtsNarrationEngine::synthesizeToWav(badEmpty, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(::GetFileAttributesW(badEmpty.outputWavPath.c_str()), INVALID_FILE_ATTRIBUTES);

    err.clear();
    TtsSynthesizeRequest badDevice;
    badDevice.textUtf8 = "测试非法设备路径";
    badDevice.outputWavPath = L"\\\\.\\CON";
    EXPECT_FALSE(TtsNarrationEngine::synthesizeToWav(badDevice, &err));
    EXPECT_NE(err.find("安全门禁"), std::string::npos);

    err.clear();
    TtsSynthesizeRequest badParent;
    badParent.textUtf8 = "测试不存在的父目录";
    badParent.outputWavPath = dir + L"\\non_existent_subdir\\out.wav";
    EXPECT_FALSE(TtsNarrationEngine::synthesizeToWav(badParent, &err));
    EXPECT_FALSE(err.empty());

    const auto isLowIl = []() -> bool {
        HANDLE hTok = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &hTok) == FALSE) {
            return false;
        }
        DWORD needed = 0;
        ::GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &needed);
        std::vector<std::uint8_t> buf(needed);
        bool low = false;
        if (needed > 0 && ::GetTokenInformation(hTok, TokenIntegrityLevel, buf.data(), needed, &needed) != FALSE) {
            const auto* lbl = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
            if (lbl->Label.Sid != nullptr) {
                const PUCHAR cnt = ::GetSidSubAuthorityCount(lbl->Label.Sid);
                if (cnt != nullptr && *cnt > 0) {
                    low = (*::GetSidSubAuthority(lbl->Label.Sid, static_cast<DWORD>(*cnt - 1)) <
                           SECURITY_MANDATORY_MEDIUM_RID);
                }
            }
        }
        ::CloseHandle(hTok);
        return low;
    };

    const std::vector<TtsVoiceInfo> voices = TtsNarrationEngine::enumerateVoices();
    const std::wstring validWav = dir + L"\\tts002_ok.wav";
    TtsSynthesizeRequest okReq;
    okReq.textUtf8 = "WPSRecorder M3-S4 旁白路径与完整性安全校验通过。";
    if (!voices.empty()) {
        okReq.voiceId = voices[0].id;
    }
    okReq.outputWavPath = validWav;
    err.clear();
    const bool ok = TtsNarrationEngine::synthesizeToWav(okReq, &err);
    if (isLowIl()) {
        if (!ok) {
            EXPECT_NE(err.find("Low Integrity"), std::string::npos) << err;
            EXPECT_EQ(::GetFileAttributesW(validWav.c_str()), INVALID_FILE_ATTRIBUTES);
        }
    } else if (!voices.empty()) {
        ASSERT_TRUE(ok) << err;
        std::ifstream wavIn(validWav, std::ios::binary | std::ios::ate);
        ASSERT_TRUE(wavIn.is_open());
        const auto bytes = static_cast<std::int64_t>(wavIn.tellg());
        EXPECT_GT(bytes, 44LL);
        wavIn.seekg(0, std::ios::beg);
        char hdr[12] = {};
        wavIn.read(hdr, 12);
        EXPECT_EQ(std::string(hdr, 4), "RIFF");
        EXPECT_EQ(std::string(hdr + 8, 4), "WAVE");
        wavIn.close();
        EXPECT_NE(::DeleteFileW(validWav.c_str()), FALSE);
    }

    wpsrecorder::test::removeFlatDirectory(dir);
}
