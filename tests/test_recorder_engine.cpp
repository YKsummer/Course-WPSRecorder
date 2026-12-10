// M1-S2 Step 6 单元测试：无头 RecorderEngine 端到端录制与 pause/resume 计时冻结。

#include <gtest/gtest.h>
#include <windows.h>

// FFmpeg 定制头内部 inline 辅助函数在 MSVC /W4 下会触发 C4244；仅在包含期间抑制，不影响本项目代码告警
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "RecorderEngine.h"
#include "codec/MediaEncoderMuxer.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::core::AudioCaptureMode;
using wpsrecorder::core::ContainerFormat;
using wpsrecorder::core::RecorderEngine;
using wpsrecorder::core::RecorderState;
using wpsrecorder::core::RecordingConfig;
using wpsrecorder::core::Size2i;
using wpsrecorder::core::VideoEncoderPreference;

std::int64_t fileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        return -1;
    }
    return (static_cast<std::int64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
}

// 设置 WPSRECORDER_KEEP_TEST_MEDIA=1 时保留产物，供 Win7 实机取回做 ffprobe 校验
bool keepMediaArtifacts() {
    wchar_t flag[8] = {};
    return GetEnvironmentVariableW(L"WPSRECORDER_KEEP_TEST_MEDIA", flag, 8) > 0;
}

// 显式指定产物目录时（Win7 摆渡盘），引擎用例产物直接落到该目录便于取回
std::wstring mediaDirectoryOverride() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"WPSRECORDER_TEST_MEDIA_DIR", buffer, MAX_PATH * 2);
    if (length == 0 || length >= MAX_PATH * 2) {
        return std::wstring();
    }
    const std::wstring directory(buffer, length);
    CreateDirectoryW(directory.c_str(), nullptr);
    return directory;
}

bool moovPrecedesMdat(const std::wstring& path) {    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || file == nullptr) {
        return false;
    }
    _fseeki64(file, 0, SEEK_END);
    const std::int64_t totalSize = _ftelli64(file);
    std::int64_t moov = -1;
    std::int64_t mdat = -1;
    std::int64_t position = 0;
    while (position + 8 <= totalSize) {
        _fseeki64(file, position, SEEK_SET);
        unsigned char header[8] = {};
        if (std::fread(header, 1, 8, file) != 8) {
            break;
        }
        std::uint64_t boxSize = (static_cast<std::uint64_t>(header[0]) << 24) |
                                (static_cast<std::uint64_t>(header[1]) << 16) |
                                (static_cast<std::uint64_t>(header[2]) << 8) |
                                static_cast<std::uint64_t>(header[3]);
        char type[5] = {static_cast<char>(header[4]), static_cast<char>(header[5]), static_cast<char>(header[6]),
                        static_cast<char>(header[7]), '\0'};
        if (boxSize == 1) {
            unsigned char extended[8] = {};
            if (std::fread(extended, 1, 8, file) != 8) {
                break;
            }
            boxSize = 0;
            for (int index = 0; index < 8; ++index) {
                boxSize = (boxSize << 8) | extended[index];
            }
        } else if (boxSize == 0) {
            boxSize = static_cast<std::uint64_t>(totalSize - position);
        }
        if (boxSize < 8) {
            break;
        }
        if (std::strcmp(type, "moov") == 0 && moov < 0) {
            moov = position;
        } else if (std::strcmp(type, "mdat") == 0 && mdat < 0) {
            mdat = position;
        }
        position += static_cast<std::int64_t>(boxSize);
    }
    std::fclose(file);
    return moov >= 0 && mdat >= 0 && moov < mdat;
}

std::string wideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string result(static_cast<std::size_t>(std::max(0, bytes)), '\0');
    if (bytes > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                            nullptr);
    }
    return result;
}

double frameLumaMean(const AVFrame* frame) {
    if (frame == nullptr || frame->width <= 0 || frame->height <= 0 || frame->data[0] == nullptr) {
        return -1.0;
    }
    double sum = 0.0;
    for (int row = 0; row < frame->height; ++row) {
        const std::uint8_t* line = frame->data[0] + static_cast<std::ptrdiff_t>(row) * frame->linesize[0];
        for (int column = 0; column < frame->width; ++column) {
            sum += line[column];
        }
    }
    return sum / (static_cast<double>(frame->width) * static_cast<double>(frame->height));
}

struct MediaFrameStats {
    double firstLuma = -1.0;
    double lastLuma = -1.0;
    int decodedFrames = 0;
    double videoSpanMs = -1.0;
    double audioSpanMs = -1.0;
    int audioStreamCount = 0;
    bool firstVideoPacketKeyframe = false;
};

// 解码整段视频，统计首帧/末帧 Y 平面亮度均值与音视频流时长跨度（等价 verify_media_output.py 的 A/V span drift）
bool inspectFirstLastFrame(const std::wstring& path, MediaFrameStats& stats) {
    AVFormatContext* format = nullptr;
    const std::string utf8Path = wideToUtf8(path);
    if (avformat_open_input(&format, utf8Path.c_str(), nullptr, nullptr) < 0 || format == nullptr) {
        return false;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return false;
    }

    const AVCodec* decoder = nullptr;
    const int videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (videoIndex < 0 || decoder == nullptr) {
        avformat_close_input(&format);
        return false;
    }
    AVCodecContext* context = avcodec_alloc_context3(decoder);
    if (context == nullptr || avcodec_parameters_to_context(context, format->streams[videoIndex]->codecpar) < 0 ||
        avcodec_open2(context, decoder, nullptr) < 0) {
        avcodec_free_context(&context);
        avformat_close_input(&format);
        return false;
    }

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    auto drain = [&]() {
        while (avcodec_receive_frame(context, frame) == 0) {
            const double luma = frameLumaMean(frame);
            if (luma >= 0.0) {
                if (stats.firstLuma < 0.0) {
                    stats.firstLuma = luma;
                }
                stats.lastLuma = luma;
                ++stats.decodedFrames;
            }
        }
    };
    while (packet != nullptr && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == videoIndex) {
            if (stats.decodedFrames == 0 && !stats.firstVideoPacketKeyframe) {
                stats.firstVideoPacketKeyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
            }
            avcodec_send_packet(context, packet);
            drain();
        }
        av_packet_unref(packet);
    }
    avcodec_send_packet(context, nullptr);
    drain();

    const AVRational videoBase = format->streams[videoIndex]->time_base;
    stats.videoSpanMs = static_cast<double>(format->streams[videoIndex]->duration) * av_q2d(videoBase) * 1000.0;
    const int audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (audioIndex >= 0) {
        const AVRational audioBase = format->streams[audioIndex]->time_base;
        stats.audioSpanMs = static_cast<double>(format->streams[audioIndex]->duration) * av_q2d(audioBase) * 1000.0;
    }
    for (unsigned int index = 0; index < format->nb_streams; ++index) {
        if (format->streams[index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            ++stats.audioStreamCount;
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    avformat_close_input(&format);
    return stats.decodedFrames > 0;
}

TEST(TEng001Engine, EndToEndMp4WithPauseFreezeAndResume) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_engine") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\engine_e2e.mp4";

    RecordingConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = outputPath;
    config.fps = 30;
    config.outputSize = Size2i{640, 360};
    config.source.forceGdiFallback = true;
    config.source.region = wpsrecorder::core::RectI{0, 0, 640, 360};  // 区域采集，避免全屏 BitBlt 拖慢节拍
    config.enableAudio = true;
    config.useTestToneAudio = true;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    EXPECT_TRUE(engine.isRunning());
    EXPECT_EQ(engine.stats().state, RecorderState::Recording);

    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    ASSERT_TRUE(engine.pause());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const auto pausedBefore = engine.stats();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const auto pausedAfter = engine.stats();
    EXPECT_EQ(pausedAfter.state, RecorderState::Paused);
    EXPECT_LE(std::fabs(pausedAfter.durationSec - pausedBefore.durationSec), 0.05)
        << "暂停期间 QPC 计时必须严格冻结";
    EXPECT_LE(std::llabs(pausedAfter.framesWritten - pausedBefore.framesWritten), 1)
        << "暂停期间不得继续写入视频帧";

    ASSERT_TRUE(engine.resume());
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    const auto finalStats = engine.stats();
    EXPECT_EQ(finalStats.state, RecorderState::Stopped);
    EXPECT_NEAR(finalStats.durationSec, 2.0, 0.2) << "总时长应为 1.2s + 0.8s（暂停区间不计入）";
    EXPECT_NEAR(static_cast<double>(finalStats.framesWritten), finalStats.durationSec * 30.0, 8.0);
    EXPECT_NEAR(finalStats.avgFps, 30.0, 4.0);

    EXPECT_GT(fileSize(outputPath), 0);
    EXPECT_TRUE(moovPrecedesMdat(outputPath)) << "正常停止后必须产出 moov 前置的可播放 MP4";

    if (!keepMediaArtifacts()) {
        DeleteFileW(outputPath.c_str());
        if (useTempDirectory) {
            RemoveDirectoryW(directory.c_str());
        }
    }
}

TEST(TEng002Engine, RecordsAudioOnlyWavThroughNullVideoSource) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_engine_audio") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\engine_audio.wav";

    RecordingConfig config;
    config.container = ContainerFormat::Wav;
    config.outputPath = outputPath;
    config.audioOnly = true;
    config.enableAudio = true;
    config.useTestToneAudio = true;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    const auto finalStats = engine.stats();
    EXPECT_EQ(finalStats.state, RecorderState::Stopped);
    EXPECT_EQ(finalStats.framesWritten, 0) << "纯音频模式不得产生视频帧";
    EXPECT_NEAR(finalStats.durationSec, 1.0, 0.2);
    EXPECT_GT(fileSize(outputPath), 0);

    if (!keepMediaArtifacts()) {
        DeleteFileW(outputPath.c_str());
        if (useTempDirectory) {
            RemoveDirectoryW(directory.c_str());
        }
    }
}

TEST(TEng003Engine, RejectsInvalidConfiguration) {
    RecorderEngine engine;
    RecordingConfig config;
    config.outputPath = L"unused.mp4";
    config.fps = 0;
    EXPECT_FALSE(engine.start(config));
    EXPECT_EQ(engine.stats().state, RecorderState::Failed);
    EXPECT_FALSE(engine.lastError().empty());
}

TEST(TEng003TailFreeze, LastFrameIsNotBlankAfterStop) {
    // 回归：停止录制后补尾必须复用最后一张真实画面，首帧与末帧都不得是纯黑空帧
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_tailfreeze") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\engine_tail_freeze.mp4";

    RecordingConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = outputPath;
    config.fps = 30;
    config.outputSize = Size2i{640, 360};
    config.source.forceGdiFallback = true;
    config.source.region = wpsrecorder::core::RectI{0, 0, 640, 360};
    config.enableAudio = true;
    config.useTestToneAudio = true;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    Sleep(2000);
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    EXPECT_GT(fileSize(outputPath), 0);
    EXPECT_TRUE(moovPrecedesMdat(outputPath)) << "正常停止后必须产出 moov 前置的可播放 MP4";

    MediaFrameStats stats;
    const bool decoded = inspectFirstLastFrame(outputPath, stats);
    if (!decoded) {
        if (!keepMediaArtifacts()) {
            DeleteFileW(outputPath.c_str());
            if (useTempDirectory) {
                RemoveDirectoryW(directory.c_str());
            }
        }
        FAIL() << "产物解码失败，无法统计首/末帧亮度";
    }

    EXPECT_GE(stats.decodedFrames, 40) << "2 秒 30fps 至少应解码出 40 帧";
    const double driftMs =
        (stats.videoSpanMs > 0.0 && stats.audioSpanMs > 0.0) ? std::fabs(stats.videoSpanMs - stats.audioSpanMs) : -1.0;
    std::printf("[tailfreeze] frames=%d firstLuma=%.2f lastLuma=%.2f videoSpan=%.3fms audioSpan=%.3fms drift=%.3fms\n",
                stats.decodedFrames, stats.firstLuma, stats.lastLuma, stats.videoSpanMs, stats.audioSpanMs, driftMs);
    EXPECT_EQ(stats.audioStreamCount, 1) << "MP4 必须包含且仅包含 1 路音频流";
    EXPECT_TRUE(stats.firstVideoPacketKeyframe) << "首个视频包必须为 IDR 关键帧（+faststart 可播放）";
    EXPECT_GT(stats.firstLuma, 5.0) << "首帧亮度均值过低（疑似第 0 帧纯黑）：" << stats.firstLuma;
    EXPECT_GT(stats.lastLuma, 5.0) << "末帧亮度均值过低（疑似停止时补尾黑帧）：" << stats.lastLuma;
    if (driftMs >= 0.0) {
        EXPECT_LE(driftMs, 10.0) << "音视频流时长跨度漂移超限：" << driftMs << "ms";
    }

    if (!keepMediaArtifacts()) {
        DeleteFileW(outputPath.c_str());
        if (useTempDirectory) {
            RemoveDirectoryW(directory.c_str());
        }
    }
}

TEST(TEng004Engine, RealWasapiSystemAudioProducesAacTrackWithAvSpanWithin150ms) {
    // M2-S1：真实 WASAPI 系统声接入 RecorderEngine，音轨与视频共用 QpcClock 时间轴
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_engine_wasapi") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\engine_wasapi_system.mp4";

    RecordingConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = outputPath;
    config.fps = 30;
    config.outputSize = Size2i{640, 360};
    config.source.forceGdiFallback = true;
    config.source.region = wpsrecorder::core::RectI{0, 0, 640, 360};
    config.enableAudio = true;
    config.audioCaptureMode = AudioCaptureMode::SystemOnly;
    config.audioSampleRate = 48000;
    config.audioChannels = 2;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    EXPECT_GT(fileSize(outputPath), 0);
    EXPECT_TRUE(moovPrecedesMdat(outputPath)) << "正常停止后必须产出 moov 前置的可播放 MP4";

    MediaFrameStats stats;
    ASSERT_TRUE(inspectFirstLastFrame(outputPath, stats)) << "产物解码失败";
    EXPECT_GE(stats.decodedFrames, 20) << "1.3 秒 30fps 至少应解码出 20 帧";
    EXPECT_EQ(stats.audioStreamCount, 1) << "MP4 必须包含且仅包含 1 路音频流";
    const double driftMs =
        (stats.videoSpanMs > 0.0 && stats.audioSpanMs > 0.0) ? std::fabs(stats.videoSpanMs - stats.audioSpanMs) : -1.0;
    std::printf("[wasapi-system] frames=%d videoSpan=%.3fms audioSpan=%.3fms drift=%.3fms\n", stats.decodedFrames,
                stats.videoSpanMs, stats.audioSpanMs, driftMs);
    if (driftMs >= 0.0) {
        EXPECT_LE(driftMs, 150.0) << "真实采集音轨与视频时长偏差超限：" << driftMs << "ms";
    }
    EXPECT_GT(stats.lastLuma, 5.0) << "末帧亮度均值过低（疑似停止时补尾黑帧）";

    if (!keepMediaArtifacts()) {
        DeleteFileW(outputPath.c_str());
        if (useTempDirectory) {
            RemoveDirectoryW(directory.c_str());
        }
    }
}

// 用纯色 YUV420P 帧写出一段可解码 MP4（TDR 分段续录拼接用）
bool writeTestSegment(const std::wstring& path, int width, int height, int frames, std::uint8_t luma) {
    wpsrecorder::core::EncoderConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = path;
    config.width = width;
    config.height = height;
    config.fps = 30;
    config.hasVideo = true;
    config.hasAudio = false;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    wpsrecorder::core::MediaEncoderMuxer muxer;
    if (!muxer.open(config)) {
        std::printf("[tdr] 打开分段失败: %s\n", muxer.lastError().c_str());
        return false;
    }
    const std::size_t lumaBytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<std::uint8_t> yPlane(lumaBytes, luma);
    std::vector<std::uint8_t> uPlane(lumaBytes / 4u, 128);
    std::vector<std::uint8_t> vPlane(lumaBytes / 4u, 128);
    for (int index = 0; index < frames; ++index) {
        wpsrecorder::core::VideoFrame frame;
        frame.width = width;
        frame.height = height;
        frame.format = wpsrecorder::core::PixelFormat::Yuv420p;
        frame.ptsMs = static_cast<std::int64_t>(index) * 1000 / config.fps;
        frame.data[0] = yPlane.data();
        frame.data[1] = uPlane.data();
        frame.data[2] = vPlane.data();
        frame.linesize[0] = width;
        frame.linesize[1] = width / 2;
        frame.linesize[2] = width / 2;
        if (!muxer.writeVideoFrame(frame)) {
            std::printf("[tdr] 写入分段帧失败: %s\n", muxer.lastError().c_str());
            return false;
        }
    }
    return muxer.finalize();
}

// 读取容器级总时长（毫秒），-1 表示无法解析
double probeMediaDurationMs(const std::wstring& path) {
    AVFormatContext* format = nullptr;
    const std::string utf8Path = wideToUtf8(path);
    if (utf8Path.empty() || avformat_open_input(&format, utf8Path.c_str(), nullptr, nullptr) < 0 ||
        format == nullptr) {
        return -1.0;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        return -1.0;
    }
    double durationMs = -1.0;
    if (format->duration != AV_NOPTS_VALUE) {
        durationMs = static_cast<double>(format->duration) * 1000.0 / static_cast<double>(AV_TIME_BASE);
    }
    avformat_close_input(&format);
    return durationMs;
}

// TEng005：TDR/设备丢失分段续录的停录无损拼接（流拷贝零重编码，总时长 = 两段之和）
TEST(TEng005TdrSegmentConcat, LosslessMergeKeepsTotalDurationAndConsumesParts) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_tdr") : overrideDirectory;
    ASSERT_FALSE(directory.empty());

    const std::wstring part1 = directory + L"\\tdr_part001.mp4";
    const std::wstring part2 = directory + L"\\tdr_part002.mp4";
    const std::wstring merged = directory + L"\\tdr_merged.mp4";
    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    constexpr int kFramesPerSegment = 15;

    ASSERT_TRUE(writeTestSegment(part1, kWidth, kHeight, kFramesPerSegment, 80)) << "第一段写入失败";
    ASSERT_TRUE(writeTestSegment(part2, kWidth, kHeight, kFramesPerSegment, 160)) << "第二段写入失败";
    const double firstDuration = probeMediaDurationMs(part1);
    const double secondDuration = probeMediaDurationMs(part2);
    ASSERT_GT(firstDuration, 0.0);
    ASSERT_GT(secondDuration, 0.0);

    std::string error;
    ASSERT_TRUE(wpsrecorder::core::MediaEncoderMuxer::concatSegmentsLossless({part1, part2}, merged, &error))
        << error;
    const double mergedDuration = probeMediaDurationMs(merged);
    ASSERT_GT(mergedDuration, 0.0) << "拼接产物不可解析";
    EXPECT_NEAR(mergedDuration, firstDuration + secondDuration, 60.0) << "拼接总时长必须等于两段之和";
    EXPECT_GT(fileSize(merged), 0);
    EXPECT_TRUE(moovPrecedesMdat(merged)) << "拼接产物必须 moov 前置";
    // 拼接产物必须真正包含两段画面（后半段亮度更高），确认不是只拷贝了首段
    MediaFrameStats stats;
    ASSERT_TRUE(inspectFirstLastFrame(merged, stats)) << "拼接产物解码失败";
    EXPECT_GE(stats.decodedFrames, kFramesPerSegment * 2 - 6) << "拼接后帧数应接近两段之和";
    EXPECT_GT(stats.lastLuma, stats.firstLuma + 20.0) << "末段画面必须来自第二段";

    DeleteFileW(part1.c_str());
    DeleteFileW(part2.c_str());
    DeleteFileW(merged.c_str());
    if (useTempDirectory) {
        RemoveDirectoryW(directory.c_str());
    }
}

// TEng006：双音轨 MP4 两段 TDR 拼接后仍完整保留 1 视频 + 2 AAC 三流，总时长等于两段之和
TEST(TEng006DualTrackTdrConcat, LosslessMergeKeepsThreeStreams) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_tdr_dual") : overrideDirectory;
    ASSERT_FALSE(directory.empty());

    const std::wstring part1 = directory + L"\\dual_part001.mp4";
    const std::wstring part2 = directory + L"\\dual_part002.mp4";
    const std::wstring merged = directory + L"\\dual_merged.mp4";
    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    constexpr int kFrames = 15;
    constexpr int kRate = 48000;
    constexpr int kChannels = 2;
    constexpr int kChunkFrames = 480;

    const auto writeDualSegment = [&](const std::wstring& path) {
        wpsrecorder::core::EncoderConfig config;
        config.container = ContainerFormat::Mp4;
        config.outputPath = path;
        config.width = kWidth;
        config.height = kHeight;
        config.fps = 30;
        config.hasVideo = true;
        config.hasAudio = true;
        config.audioTrackCount = 2;
        config.encoderPreference = VideoEncoderPreference::SoftwareX264;
        wpsrecorder::core::MediaEncoderMuxer muxer;
        if (!muxer.open(config)) {
            return false;
        }
        const std::size_t lumaBytes = static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight);
        std::vector<std::uint8_t> yPlane(lumaBytes, 96);
        std::vector<std::uint8_t> uPlane(lumaBytes / 4u, 128);
        std::vector<std::uint8_t> vPlane(lumaBytes / 4u, 128);
        std::vector<float> systemPcm(static_cast<std::size_t>(kChunkFrames) * kChannels, 0.05f);
        std::vector<float> micPcm(static_cast<std::size_t>(kChunkFrames) * kChannels, -0.05f);
        int chunksWritten = 0;
        const int chunksNeeded = kFrames * 1000 / 30 * kRate / 1000 / kChunkFrames;
        for (int index = 0; index < kFrames; ++index) {
            wpsrecorder::core::VideoFrame frame;
            frame.width = kWidth;
            frame.height = kHeight;
            frame.format = wpsrecorder::core::PixelFormat::Yuv420p;
            frame.ptsMs = static_cast<std::int64_t>(index) * 1000 / 30;
            frame.data[0] = yPlane.data();
            frame.data[1] = uPlane.data();
            frame.data[2] = vPlane.data();
            frame.linesize[0] = kWidth;
            frame.linesize[1] = kWidth / 2;
            frame.linesize[2] = kWidth / 2;
            if (!muxer.writeVideoFrame(frame)) {
                return false;
            }
            for (int slot = 0; slot < 3 && chunksWritten < chunksNeeded; ++slot) {
                wpsrecorder::core::AudioChunk systemChunk;
                systemChunk.interleavedPcm = systemPcm.data();
                systemChunk.numFrames = kChunkFrames;
                systemChunk.sampleRate = kRate;
                systemChunk.channels = kChannels;
                if (!muxer.writeAudioChunk(systemChunk, 0)) {
                    return false;
                }
                wpsrecorder::core::AudioChunk micChunk = systemChunk;
                micChunk.interleavedPcm = micPcm.data();
                if (!muxer.writeAudioChunk(micChunk, 1)) {
                    return false;
                }
                ++chunksWritten;
            }
        }
        return muxer.finalize();
    };

    ASSERT_TRUE(writeDualSegment(part1)) << "第一段双轨写入失败";
    ASSERT_TRUE(writeDualSegment(part2)) << "第二段双轨写入失败";
    const double firstDuration = probeMediaDurationMs(part1);
    const double secondDuration = probeMediaDurationMs(part2);
    ASSERT_GT(firstDuration, 0.0);
    ASSERT_GT(secondDuration, 0.0);

    std::string error;
    ASSERT_TRUE(wpsrecorder::core::MediaEncoderMuxer::concatSegmentsLossless({part1, part2}, merged, &error))
        << error;
    const double mergedDuration = probeMediaDurationMs(merged);
    ASSERT_GT(mergedDuration, 0.0) << "双轨拼接产物不可解析";
    EXPECT_NEAR(mergedDuration, firstDuration + secondDuration, 80.0) << "拼接总时长必须等于两段之和";

    AVFormatContext* format = nullptr;
    const std::string mergedUtf8 = wideToUtf8(merged);
    ASSERT_GE(avformat_open_input(&format, mergedUtf8.c_str(), nullptr, nullptr), 0);
    ASSERT_NE(format, nullptr);
    ASSERT_GE(avformat_find_stream_info(format, nullptr), 0);
    int videoStreams = 0;
    int audioStreams = 0;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const AVMediaType type = format->streams[index]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO) {
            ++videoStreams;
        } else if (type == AVMEDIA_TYPE_AUDIO) {
            ++audioStreams;
        }
    }
    avformat_close_input(&format);
    EXPECT_EQ(videoStreams, 1) << "双轨拼接必须保留 1 路视频";
    EXPECT_EQ(audioStreams, 2) << "双轨拼接必须保留 2 路独立 AAC 音轨";

    DeleteFileW(part1.c_str());
    DeleteFileW(part2.c_str());
    DeleteFileW(merged.c_str());
    if (useTempDirectory) {
        RemoveDirectoryW(directory.c_str());
    }
}

// Goertzel 单频点能量：无需 FFT，直接量化某个频率上的能量占比
double computeGoertzelEnergy(const std::vector<float>& monoSamples, double sampleRate, double targetFreqHz) {
    if (monoSamples.empty() || sampleRate <= 0.0) {
        return 0.0;
    }
    const double omega = 2.0 * 3.14159265358979323846 * targetFreqHz / sampleRate;
    const double coeff = 2.0 * std::cos(omega);
    double sPrev = 0.0;
    double sPrev2 = 0.0;
    for (float sample : monoSamples) {
        const double s = static_cast<double>(sample) + coeff * sPrev - sPrev2;
        sPrev2 = sPrev;
        sPrev = s;
    }
    return sPrev2 * sPrev2 + sPrev * sPrev - coeff * sPrev * sPrev2;
}

// 解码指定序号的音频轨（0 = a:0），提取左声道浮点样本
bool decodeAudioStreamChannel0(const std::wstring& path, int audioOrdinal, std::vector<float>& outSamples,
                               std::string& error) {
    outSamples.clear();
    AVFormatContext* format = nullptr;
    const std::string utf8Path = wideToUtf8(path);
    if (avformat_open_input(&format, utf8Path.c_str(), nullptr, nullptr) < 0 || format == nullptr) {
        error = "无法打开产物文件";
        return false;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        error = "无法解析流信息";
        return false;
    }
    int targetIndex = -1;
    int ordinal = 0;
    for (unsigned int index = 0; index < format->nb_streams; ++index) {
        if (format->streams[index]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }
        if (ordinal == audioOrdinal) {
            targetIndex = static_cast<int>(index);
            break;
        }
        ++ordinal;
    }
    if (targetIndex < 0) {
        avformat_close_input(&format);
        error = "缺少目标音频轨";
        return false;
    }
    const AVCodec* decoder = avcodec_find_decoder(format->streams[targetIndex]->codecpar->codec_id);
    AVCodecContext* context = decoder != nullptr ? avcodec_alloc_context3(decoder) : nullptr;
    if (context == nullptr ||
        avcodec_parameters_to_context(context, format->streams[targetIndex]->codecpar) < 0 ||
        avcodec_open2(context, decoder, nullptr) < 0) {
        avcodec_free_context(&context);
        avformat_close_input(&format);
        error = "音频解码器初始化失败";
        return false;
    }
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    const auto drain = [&]() {
        while (avcodec_receive_frame(context, frame) == 0) {
            if (frame->data[0] == nullptr || frame->nb_samples <= 0) {
                continue;
            }
            const auto* samples = reinterpret_cast<const float*>(frame->data[0]);
            outSamples.insert(outSamples.end(), samples, samples + frame->nb_samples);
        }
    };
    while (packet != nullptr && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == targetIndex) {
            avcodec_send_packet(context, packet);
            drain();
        }
        av_packet_unref(packet);
    }
    avcodec_send_packet(context, nullptr);
    drain();
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    avformat_close_input(&format);
    if (outSamples.empty()) {
        error = "解码后无音频样本";
        return false;
    }
    return true;
}

// TEng007：双轨 AAC 隔离自证——轨 0 只有系统声 1000Hz，轨 1 只有麦克风 440Hz，零串音
TEST(TEng007DualTrackAudioIsolation, TracksKeepIndependentSpectrum) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_dual_iso") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\dual_isolation.mp4";

    RecordingConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = outputPath;
    config.fps = 30;
    config.outputSize = Size2i{320, 240};
    config.source.forceGdiFallback = true;
    config.source.region = wpsrecorder::core::RectI{0, 0, 320, 240};
    config.enableAudio = true;
    config.audioCaptureMode = AudioCaptureMode::Mixed;
    config.separateAudioTracks = true;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    engine.setDualTrackTestTones(1000.0, 440.0);  // 轨 0 = 1000Hz 系统声，轨 1 = 440Hz 麦克风
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    std::string error;
    std::vector<float> track0;
    std::vector<float> track1;
    ASSERT_TRUE(decodeAudioStreamChannel0(outputPath, 0, track0, error)) << "轨 0 解码失败: " << error;
    ASSERT_TRUE(decodeAudioStreamChannel0(outputPath, 1, track1, error)) << "轨 1 解码失败: " << error;

    const double sampleRate = static_cast<double>(config.audioSampleRate);
    const double a0_1000 = computeGoertzelEnergy(track0, sampleRate, 1000.0);
    const double a0_440 = computeGoertzelEnergy(track0, sampleRate, 440.0);
    const double a1_1000 = computeGoertzelEnergy(track1, sampleRate, 1000.0);
    const double a1_440 = computeGoertzelEnergy(track1, sampleRate, 440.0);
    const double ratioTrack0 = a0_440 > 0.0 ? a0_1000 / a0_440 : a0_1000;
    const double ratioTrack1 = a1_1000 > 0.0 ? a1_440 / a1_1000 : a1_440;
    std::printf("[TEng007] a:0 1000Hz/440Hz=%.1f  a:1 440Hz/1000Hz=%.1f\n", ratioTrack0, ratioTrack1);
    EXPECT_GT(ratioTrack0, 25.0) << "系统声轨必须纯净为 1000Hz，零麦克风 440Hz 串音";
    EXPECT_GT(ratioTrack1, 25.0) << "麦克风轨必须纯净为 440Hz，零系统声 1000Hz 串音";

    if (!keepMediaArtifacts() && useTempDirectory) {
        DeleteFileW(outputPath.c_str());
        RemoveDirectoryW(directory.c_str());
    }
}

// TBit001：显式指定视频码率（如 2500 kbps）正确透传至编码器上下文并正常封装落盘
TEST(TBit001BitratePassThrough, ExplicitVideoBitrateReachesEncoderAndMuxes) {
    const std::wstring overrideDirectory = mediaDirectoryOverride();
    const bool useTempDirectory = overrideDirectory.empty();
    const std::wstring directory =
        useTempDirectory ? wpsrecorder::test::makeUniqueTempDir(L"wpsrec_bitrate") : overrideDirectory;
    ASSERT_FALSE(directory.empty());
    const std::wstring outputPath = directory + L"\\bitrate_2500k.mp4";

    RecordingConfig config;
    config.container = ContainerFormat::Mp4;
    config.outputPath = outputPath;
    config.fps = 30;
    config.outputSize = Size2i{640, 360};
    config.source.forceGdiFallback = true;
    config.source.region = wpsrecorder::core::RectI{0, 0, 640, 360};
    config.enableAudio = false;
    config.videoBitrate = 2500000;  // 2500 kbps
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;

    RecorderEngine engine;
    ASSERT_TRUE(engine.start(config)) << engine.lastError();
    EXPECT_EQ(engine.activeVideoBitrate(), 2500000) << "显式码率必须透传到编码器上下文";
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    ASSERT_TRUE(engine.stop()) << engine.lastError();

    EXPECT_GT(fileSize(outputPath), 0);
    EXPECT_TRUE(moovPrecedesMdat(outputPath));

    if (!keepMediaArtifacts() && useTempDirectory) {
        DeleteFileW(outputPath.c_str());
        RemoveDirectoryW(directory.c_str());
    }
}

}  // namespace
