// M1-S2 Step 5 单元测试：最小音频源 + 多格式编码封装（硬编降级/断电恢复/路径安全）。

#include <gtest/gtest.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "audio/TestAudioSources.h"
#include "codec/MediaEncoderMuxer.h"
#include "common/FramePool.h"

namespace {

using wpsrecorder::core::AudioChunk;
using wpsrecorder::core::ContainerFormat;
using wpsrecorder::core::EncoderConfig;
using wpsrecorder::core::FramePool;
using wpsrecorder::core::MediaEncoderMuxer;
using wpsrecorder::core::PixelFormat;
using wpsrecorder::core::TestToneAudioSource;
using wpsrecorder::core::VideoEncoderPreference;
using wpsrecorder::core::VideoFrame;

std::wstring currentExecutablePath() {
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return std::wstring();
    }
    return std::wstring(path);
}

std::wstring executableDirectory() {
    const std::wstring full = currentExecutablePath();
    const std::wstring::size_type slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : full.substr(0, slash);
}

// 媒体产物目录：优先环境变量，回退到测试产物目录下的 m1s2_media（不入库）
std::wstring mediaDirectory() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"WPSRECORDER_TEST_MEDIA_DIR", buffer, MAX_PATH * 2);
    std::wstring directory = (length > 0 && length < MAX_PATH * 2) ? std::wstring(buffer, length)
                                                                    : executableDirectory() + L"\\m1s2_media";
    CreateDirectoryW(directory.c_str(), nullptr);
    return directory;
}

std::wstring findFfprobe() {
    wchar_t buffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"WPSRECORDER_FFPROBE_EXE", buffer, MAX_PATH * 2);
    if (length > 0 && length < MAX_PATH * 2) {
        return std::wstring(buffer, length);
    }
    std::wstring directory = executableDirectory();
    for (int level = 0; level < 5; ++level) {
        const std::wstring candidate = directory + L"\\ffprobe.exe";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
        const std::wstring::size_type slash = directory.find_last_of(L"\\/");
        if (slash == std::wstring::npos) {
            break;
        }
        directory = directory.substr(0, slash);
    }
    return std::wstring(L"ffprobe.exe");
}

bool runFfprobe(const std::wstring& arguments, std::string& output) {
    // 直接 CreateProcessW + 管道重定向（不依赖 cmd.exe，避免受限环境拦截）
    output.clear();
    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) {
        return false;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    HANDLE nulInput = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes,
                                  OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.hStdOutput = writePipe;
    startupInfo.hStdError = writePipe;
    startupInfo.hStdInput = (nulInput != nullptr && nulInput != INVALID_HANDLE_VALUE) ? nulInput : nullptr;

    const std::wstring commandLine = L"\"" + findFfprobe() + L"\" " + arguments;
    std::vector<wchar_t> commandBuffer(commandLine.begin(), commandLine.end());
    commandBuffer.push_back(L'\0');

    PROCESS_INFORMATION processInfo = {};
    const BOOL created = CreateProcessW(nullptr, commandBuffer.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        nullptr, &startupInfo, &processInfo);
    CloseHandle(writePipe);
    if (nulInput != nullptr && nulInput != INVALID_HANDLE_VALUE) {
        CloseHandle(nulInput);
    }
    if (!created) {
        CloseHandle(readPipe);
        return false;
    }

    char chunk[512] = {};
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, chunk, sizeof(chunk), &bytesRead, nullptr) && bytesRead > 0) {
        output.append(chunk, bytesRead);
    }
    WaitForSingleObject(processInfo.hProcess, 60000);
    DWORD exitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    CloseHandle(readPipe);
    return exitCode == 0;
}

std::int64_t fileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        return -1;
    }
    LARGE_INTEGER size = {};
    size.HighPart = static_cast<LONG>(attributes.nFileSizeHigh);
    size.LowPart = attributes.nFileSizeLow;
    return size.QuadPart;
}

struct BoxOffsets {
    std::int64_t moov = -1;
    std::int64_t mdat = -1;
};

bool scanTopLevelBoxes(const std::wstring& path, BoxOffsets& offsets) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || file == nullptr) {
        return false;
    }
    _fseeki64(file, 0, SEEK_END);
    const std::int64_t totalSize = _ftelli64(file);
    std::int64_t position = 0;
    bool success = false;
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
        if (std::strcmp(type, "moov") == 0 && offsets.moov < 0) {
            offsets.moov = position;
        } else if (std::strcmp(type, "mdat") == 0 && offsets.mdat < 0) {
            offsets.mdat = position;
        }
        position += static_cast<std::int64_t>(boxSize);
    }
    if (offsets.moov >= 0 && offsets.mdat >= 0) {
        success = true;
    }
    std::fclose(file);
    return success;
}

// 复用预分配帧池生成 YUV420P 测试帧
class YuvFrameSource {
public:
    YuvFrameSource(int width, int height) {
        m_pool.initialize(1, width, height, PixelFormat::Yuv420p);
        m_frame = m_pool.acquireSlot();
    }

    VideoFrame& frame() { return *m_frame; }

    void fill(int frameIndex) {
        const int width = m_frame->width;
        const int height = m_frame->height;
        for (int row = 0; row < height; ++row) {
            std::uint8_t* line = m_frame->data[0] + static_cast<std::size_t>(row) *
                                                       static_cast<std::size_t>(m_frame->linesize[0]);
            for (int column = 0; column < width; ++column) {
                line[column] = static_cast<std::uint8_t>((column * 255 / width + frameIndex * 5) & 0xFF);
            }
        }
        const int chromaHeight = (height + 1) / 2;
        std::memset(m_frame->data[1], 128, static_cast<std::size_t>(m_frame->linesize[1]) * chromaHeight);
        std::memset(m_frame->data[2], 128, static_cast<std::size_t>(m_frame->linesize[2]) * chromaHeight);
        m_frame->ptsMs = static_cast<std::int64_t>(frameIndex) * 1000 / 30;
    }

private:
    FramePool m_pool;
    VideoFrame* m_frame = nullptr;
};

EncoderConfig makeConfig(ContainerFormat container, const std::wstring& path, int width, int height, int fps,
                         bool hasVideo, bool hasAudio) {
    EncoderConfig config;
    config.container = container;
    config.outputPath = path;
    config.width = width;
    config.height = height;
    config.fps = fps;
    config.hasVideo = hasVideo;
    config.hasAudio = hasAudio;
    config.encoderPreference = VideoEncoderPreference::SoftwareX264;
    return config;
}

TEST(TCdc001Encoder, FallsBackToLibx264WithoutHardwareEncoder) {
    const std::wstring path = mediaDirectory() + L"\\m1s2_encoder_fallback.mp4";
    DeleteFileW(path.c_str());

    MediaEncoderMuxer muxer;
    const EncoderConfig config = makeConfig(ContainerFormat::Mp4, path, 320, 240, 30, true, false);
    ASSERT_TRUE(muxer.open(config)) << muxer.lastError();
    EXPECT_EQ(muxer.activeVideoEncoderName(), "libx264") << "无硬编环境必须平滑降级 libx264";

    YuvFrameSource source(320, 240);
    for (int index = 0; index < 30; ++index) {
        source.fill(index);
        ASSERT_TRUE(muxer.writeVideoFrame(source.frame())) << muxer.lastError();
    }
    ASSERT_TRUE(muxer.finalize()) << muxer.lastError();
    EXPECT_GT(fileSize(path), 0);
}

TEST(TCdc002Recording, TenSecondMp4GetsFaststartLayout) {
    const std::wstring path = mediaDirectory() + L"\\m1s2_10s.mp4";
    DeleteFileW(path.c_str());

    constexpr int kWidth = 1920;
    constexpr int kHeight = 1080;
    constexpr int kFps = 30;
    constexpr int kVideoFrames = kFps * 10;
    constexpr int kAudioChunks = 1000;  // 1000 x 480 samples = 10.0 s

    MediaEncoderMuxer muxer;
    const EncoderConfig config = makeConfig(ContainerFormat::Mp4, path, kWidth, kHeight, kFps, true, true);
    ASSERT_TRUE(muxer.open(config)) << muxer.lastError();

    TestToneAudioSource audioSource;
    ASSERT_TRUE(audioSource.initialize(48000, 2));
    ASSERT_TRUE(audioSource.start());

    YuvFrameSource videoSource(kWidth, kHeight);
    int audioChunksWritten = 0;
    for (int index = 0; index < kVideoFrames; ++index) {
        videoSource.fill(index);
        ASSERT_TRUE(muxer.writeVideoFrame(videoSource.frame())) << muxer.lastError();
        for (int slot = 0; slot < 3 && audioChunksWritten < kAudioChunks; ++slot) {
            AudioChunk chunk;
            ASSERT_TRUE(audioSource.readChunk(chunk, 0));
            ASSERT_TRUE(muxer.writeAudioChunk(chunk)) << muxer.lastError();
            ++audioChunksWritten;
        }
    }
    while (audioChunksWritten < kAudioChunks) {
        AudioChunk chunk;
        ASSERT_TRUE(audioSource.readChunk(chunk, 0));
        ASSERT_TRUE(muxer.writeAudioChunk(chunk)) << muxer.lastError();
        ++audioChunksWritten;
    }
    audioSource.stop();

    ASSERT_TRUE(muxer.finalize()) << muxer.lastError();
    EXPECT_GT(fileSize(path), 0);

    BoxOffsets offsets;
    ASSERT_TRUE(scanTopLevelBoxes(path, offsets)) << "无法解析 MP4 顶层 Box";
    EXPECT_LT(offsets.moov, offsets.mdat) << "+faststart 要求 moov 位于 mdat 之前";
}

// TCdc008：双 AAC 音轨独立封装（a:0 系统声 440Hz / a:1 麦克风 880Hz）
TEST(TCdc008DualAudioTrackMp4, WritesTwoIndependentAacTracks) {
    const std::wstring path = mediaDirectory() + L"\\m2s3d_dualtrack.mp4";
    DeleteFileW(path.c_str());

    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    constexpr int kFps = 30;
    constexpr int kSeconds = 2;
    constexpr int kFrames = kFps * kSeconds;
    constexpr int kRate = 48000;
    constexpr int kChannels = 2;
    constexpr int kChunkFrames = 480;
    constexpr int kChunks = kSeconds * kRate / kChunkFrames;

    MediaEncoderMuxer muxer;
    EncoderConfig config = makeConfig(ContainerFormat::Mp4, path, kWidth, kHeight, kFps, true, true);
    config.audioTrackCount = 2;
    ASSERT_TRUE(muxer.open(config)) << muxer.lastError();

    YuvFrameSource videoSource(kWidth, kHeight);
    std::vector<float> systemPcm(static_cast<std::size_t>(kChunkFrames) * kChannels, 0.0f);
    std::vector<float> micPcm(static_cast<std::size_t>(kChunkFrames) * kChannels, 0.0f);
    double systemPhase = 0.0;
    double micPhase = 0.0;
    const auto fillSine = [](std::vector<float>& pcm, double frequency, int frames, int channels,
                             double& phase) {
        constexpr double kTwoPi = 6.28318530717958647692;
        const double step = kTwoPi * frequency / 48000.0;
        for (int index = 0; index < frames; ++index) {
            const float sample = static_cast<float>(std::sin(phase)) * 0.2f;
            for (int channel = 0; channel < channels; ++channel) {
                pcm[static_cast<std::size_t>(index) * channels + channel] = sample;
            }
            phase += step;
            if (phase > kTwoPi) {
                phase -= kTwoPi;
            }
        }
    };
    int chunksWritten = 0;
    for (int index = 0; index < kFrames; ++index) {
        videoSource.fill(index);
        ASSERT_TRUE(muxer.writeVideoFrame(videoSource.frame())) << muxer.lastError();
        for (int slot = 0; slot < 3 && chunksWritten < kChunks; ++slot) {
            fillSine(systemPcm, 440.0, kChunkFrames, kChannels, systemPhase);
            fillSine(micPcm, 880.0, kChunkFrames, kChannels, micPhase);
            AudioChunk systemChunk;
            systemChunk.interleavedPcm = systemPcm.data();
            systemChunk.numFrames = kChunkFrames;
            systemChunk.sampleRate = kRate;
            systemChunk.channels = kChannels;
            ASSERT_TRUE(muxer.writeAudioChunk(systemChunk, 0)) << muxer.lastError();
            AudioChunk micChunk = systemChunk;
            micChunk.interleavedPcm = micPcm.data();
            ASSERT_TRUE(muxer.writeAudioChunk(micChunk, 1)) << muxer.lastError();
            ++chunksWritten;
        }
    }
    while (chunksWritten < kChunks) {
        fillSine(systemPcm, 440.0, kChunkFrames, kChannels, systemPhase);
        fillSine(micPcm, 880.0, kChunkFrames, kChannels, micPhase);
        AudioChunk systemChunk;
        systemChunk.interleavedPcm = systemPcm.data();
        systemChunk.numFrames = kChunkFrames;
        systemChunk.sampleRate = kRate;
        systemChunk.channels = kChannels;
        ASSERT_TRUE(muxer.writeAudioChunk(systemChunk, 0)) << muxer.lastError();
        AudioChunk micChunk = systemChunk;
        micChunk.interleavedPcm = micPcm.data();
        ASSERT_TRUE(muxer.writeAudioChunk(micChunk, 1)) << muxer.lastError();
        ++chunksWritten;
    }
    ASSERT_TRUE(muxer.finalize()) << muxer.lastError();
    EXPECT_GT(fileSize(path), 0);

    std::string output;
    const std::wstring arguments =
        L"-v error -show_entries stream=codec_type,duration -of csv=p=0 \"" + path + L"\"";
    if (!runFfprobe(arguments, output)) {
        GTEST_SKIP() << "ffprobe 不可用，跳过双轨流清单校验";
    }
    int videoCount = 0;
    int audioCount = 0;
    double videoDuration = 0.0;
    double minAudioDuration = 1.0e9;
    double maxAudioDuration = 0.0;
    std::size_t position = 0;
    while (position < output.size()) {
        const std::size_t end = output.find('\n', position);
        std::string line = output.substr(position, end == std::string::npos ? std::string::npos : end - position);
        position = (end == std::string::npos) ? output.size() : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        const std::size_t comma = line.find(',');
        if (comma == std::string::npos) {
            continue;
        }
        const std::string type = line.substr(0, comma);
        const double duration = std::atof(line.c_str() + comma + 1);
        if (type == "video") {
            ++videoCount;
            videoDuration = duration;
        } else if (type == "audio") {
            ++audioCount;
            minAudioDuration = std::min(minAudioDuration, duration);
            maxAudioDuration = std::max(maxAudioDuration, duration);
        }
    }
    std::printf("[dual-track] video=%d audio=%d videoDur=%.3f audioDur=[%.3f, %.3f]\n%s\n", videoCount, audioCount,
                videoDuration, minAudioDuration, maxAudioDuration, output.c_str());
    EXPECT_EQ(videoCount, 1) << "必须且仅有 1 路视频";
    EXPECT_EQ(audioCount, 2) << "双轨模式必须产出 2 路独立 AAC 音轨";
    EXPECT_LE(std::fabs(minAudioDuration - videoDuration), 0.05)
        << "a:0 与视频时长差必须 <= 50ms";
    EXPECT_LE(std::fabs(maxAudioDuration - videoDuration), 0.05)
        << "a:1 与视频时长差必须 <= 50ms";

    if (GetEnvironmentVariableW(L"WPSRECORDER_KEEP_TEST_MEDIA", nullptr, 0) == 0) {
        DeleteFileW(path.c_str());
    }
}

TEST(TCdc003Formats, WritesAllFiveContainersReadableByFfprobe) {
    struct FormatCase {
        ContainerFormat container;
        const wchar_t* fileName;
        const char* expectedVideoCodec;  // nullptr 表示纯音频
        const char* expectedAudioCodec;
    };
    const FormatCase cases[] = {
        {ContainerFormat::Mp4, L"m1s2_fmt.mp4", "h264", "aac"},
        {ContainerFormat::Mov, L"m1s2_fmt.mov", "h264", "aac"},
        {ContainerFormat::Avi, L"m1s2_fmt.avi", "mpeg4", "pcm_s16le"},
        {ContainerFormat::Flv, L"m1s2_fmt.flv", "h264", "aac"},
        {ContainerFormat::Wav, L"m1s2_fmt.wav", nullptr, "pcm_s16le"},
    };

    for (const FormatCase& testCase : cases) {
        const std::wstring path = mediaDirectory() + L"\\" + testCase.fileName;
        DeleteFileW(path.c_str());

        const bool hasVideo = testCase.expectedVideoCodec != nullptr;
        MediaEncoderMuxer muxer;
        const EncoderConfig config =
            makeConfig(testCase.container, path, 640, 360, 30, hasVideo, true);
        ASSERT_TRUE(muxer.open(config)) << muxer.lastError();

        TestToneAudioSource audioSource;
        ASSERT_TRUE(audioSource.initialize(48000, 2));
        ASSERT_TRUE(audioSource.start());
        YuvFrameSource videoSource(640, 360);

        int audioChunksWritten = 0;
        for (int index = 0; index < 150; ++index) {  // 5 秒
            if (hasVideo) {
                videoSource.fill(index);
                ASSERT_TRUE(muxer.writeVideoFrame(videoSource.frame())) << muxer.lastError();
            }
            for (int slot = 0; slot < 3; ++slot) {
                AudioChunk chunk;
                ASSERT_TRUE(audioSource.readChunk(chunk, 0));
                ASSERT_TRUE(muxer.writeAudioChunk(chunk)) << muxer.lastError();
                ++audioChunksWritten;
            }
        }
        while (audioChunksWritten < 500) {  // 500 x 480 = 5.0 s
            AudioChunk chunk;
            ASSERT_TRUE(audioSource.readChunk(chunk, 0));
            ASSERT_TRUE(muxer.writeAudioChunk(chunk)) << muxer.lastError();
            ++audioChunksWritten;
        }
        audioSource.stop();
        ASSERT_TRUE(muxer.finalize()) << muxer.lastError();
        EXPECT_GT(fileSize(path), 0);

        std::string probeOutput;
        const std::wstring arguments = L"-v error -show_entries stream=codec_type,codec_name -of "
                                       L"default=noprint_wrappers=1 \"" +
                                       path + L"\"";
        ASSERT_TRUE(runFfprobe(arguments, probeOutput)) << "ffprobe 解析失败: " << probeOutput;
        if (testCase.expectedVideoCodec != nullptr) {
            EXPECT_NE(probeOutput.find("codec_type=video"), std::string::npos) << probeOutput;
            EXPECT_NE(probeOutput.find(std::string("codec_name=") + testCase.expectedVideoCodec),
                      std::string::npos)
                << probeOutput;
        } else {
            EXPECT_EQ(probeOutput.find("codec_type=video"), std::string::npos) << "WAV 不应包含视频流";
        }
        EXPECT_NE(probeOutput.find(std::string("codec_name=") + testCase.expectedAudioCodec), std::string::npos)
            << probeOutput;
    }
}

// 子进程用例：仅在父测试设置环境变量时执行，录制数秒后强杀自身模拟断电
TEST(TCdc005CrashChild, RecordsThenTerminates) {
    wchar_t pathBuffer[MAX_PATH * 2] = {};
    const DWORD length = GetEnvironmentVariableW(L"WPSRECORDER_CRASH_CHILD_PATH", pathBuffer, MAX_PATH * 2);
    if (length == 0) {
        GTEST_SKIP() << "仅在父测试派生的子进程中执行";
    }

    MediaEncoderMuxer muxer;
    const EncoderConfig config =
        makeConfig(ContainerFormat::Mp4, std::wstring(pathBuffer, length), 640, 360, 30, true, false);
    ASSERT_TRUE(muxer.open(config)) << muxer.lastError();

    YuvFrameSource source(640, 360);
    for (int index = 0; index < 90; ++index) {  // 3 秒，含至少一个 IDR
        source.fill(index);
        ASSERT_TRUE(muxer.writeVideoFrame(source.frame())) << muxer.lastError();
    }
    // 强杀进程：不执行 finalize，磁盘上应留下可播放的 fragmented MP4
    TerminateProcess(GetCurrentProcess(), 0xDEADu);
}

TEST(TCdc005CrashRecovery, PartialFragmentedMp4RemainsReadable) {
    const std::wstring executable = currentExecutablePath();
    ASSERT_FALSE(executable.empty());
    const std::wstring path = mediaDirectory() + L"\\m1s2_crash_partial.mp4";
    DeleteFileW(path.c_str());

    ASSERT_TRUE(SetEnvironmentVariableW(L"WPSRECORDER_CRASH_CHILD_PATH", path.c_str()));
    const std::wstring commandLine = L"\"" + executable +
                                     L"\" --gtest_filter=TCdc005CrashChild.RecordsThenTerminates --gtest_color=no";
    std::vector<wchar_t> commandBuffer(commandLine.begin(), commandLine.end());
    commandBuffer.push_back(L'\0');

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo = {};
    const BOOL created = CreateProcessW(nullptr, commandBuffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                        &startupInfo, &processInfo);
    SetEnvironmentVariableW(L"WPSRECORDER_CRASH_CHILD_PATH", nullptr);
    ASSERT_TRUE(created) << "无法启动崩溃录制子进程";

    WaitForSingleObject(processInfo.hProcess, 120000);
    DWORD exitCode = 0;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    EXPECT_EQ(exitCode, 0xDEADu) << "子进程应被 TerminateProcess 强杀";

    ASSERT_GT(fileSize(path), 0) << "强杀后磁盘上必须留有媒体文件";
    std::string probeOutput;
    const std::wstring arguments =
        L"-v error -count_packets -show_entries stream=codec_type,nb_read_packets -of "
        L"default=noprint_wrappers=1 \"" +
        path + L"\"";
    ASSERT_TRUE(runFfprobe(arguments, probeOutput)) << "残余分段 MP4 无法被 ffprobe 读取: " << probeOutput;
    EXPECT_NE(probeOutput.find("codec_type=video"), std::string::npos) << probeOutput;

    const std::string marker = "nb_read_packets=";
    const std::string::size_type position = probeOutput.find(marker);
    ASSERT_NE(position, std::string::npos) << probeOutput;
    const int packets = std::atoi(probeOutput.c_str() + position + marker.size());
    EXPECT_GT(packets, 0) << "强杀后已落盘帧数必须大于 0: " << probeOutput;
}

TEST(TCdc005PathGuard, RejectsUnsafeOutputPathsBeforeAvioOpen) {
    {
        MediaEncoderMuxer muxer;
        EncoderConfig config = makeConfig(ContainerFormat::Mp4, L"\\\\server\\share\\evil.mp4", 320, 240, 30, true,
                                          false);
        EXPECT_FALSE(muxer.open(config));
        EXPECT_FALSE(muxer.lastError().empty());
    }
    {
        wchar_t systemRoot[MAX_PATH] = {};
        ASSERT_GT(GetEnvironmentVariableW(L"SystemRoot", systemRoot, MAX_PATH), 0);
        MediaEncoderMuxer muxer;
        EncoderConfig config = makeConfig(ContainerFormat::Mp4, std::wstring(systemRoot) + L"\\evil.mp4", 320, 240, 30,
                                          true, false);
        EXPECT_FALSE(muxer.open(config)) << "系统目录树必须在 avio_open 之前被拦截";
        EXPECT_FALSE(muxer.lastError().empty());
    }
}

// 60fps 与 44.1kHz 各覆盖一次：指定硬件偏好/Auto 时，无论本机有无独显都必须成功出片并回退合法编码器
TEST(TCdc007EncoderFallback, AutoPreferenceAlwaysProducesPlayableMp4) {
    struct Case {
        int fps;
        int sampleRate;
        const wchar_t* fileName;
    };
    const Case cases[] = {
        {60, 48000, L"m2s3a1_60fps_48k.mp4"},
        {30, 44100, L"m2s3a1_30fps_44k1.mp4"},
    };

    for (const Case& testCase : cases) {
        const std::wstring path = mediaDirectory() + L"\\" + testCase.fileName;
        DeleteFileW(path.c_str());

        MediaEncoderMuxer muxer;
        EncoderConfig config = makeConfig(ContainerFormat::Mp4, path, 320, 240, testCase.fps, true, true);
        config.encoderPreference = VideoEncoderPreference::Auto;
        config.audioSampleRate = testCase.sampleRate;
        ASSERT_TRUE(muxer.open(config)) << muxer.lastError();
        EXPECT_FALSE(muxer.activeVideoEncoderName().empty());

        TestToneAudioSource audioSource;
        ASSERT_TRUE(audioSource.initialize(testCase.sampleRate, 2));
        ASSERT_TRUE(audioSource.start());

        YuvFrameSource videoSource(320, 240);
        int audioChunksWritten = 0;
        for (int index = 0; index < testCase.fps * 2; ++index) {  // 2 秒
            videoSource.fill(index);
            videoSource.frame().ptsMs = static_cast<std::int64_t>(index) * 1000 / testCase.fps;
            ASSERT_TRUE(muxer.writeVideoFrame(videoSource.frame())) << muxer.lastError();
            for (int slot = 0; slot < 5 && audioChunksWritten < 200; ++slot) {
                AudioChunk chunk;
                ASSERT_TRUE(audioSource.readChunk(chunk, 0));
                ASSERT_TRUE(muxer.writeAudioChunk(chunk)) << muxer.lastError();
                ++audioChunksWritten;
            }
        }
        audioSource.stop();
        ASSERT_TRUE(muxer.finalize()) << muxer.lastError();
        EXPECT_GT(fileSize(path), 0);

        std::string videoProbe;
        ASSERT_TRUE(runFfprobe(L"-v error -select_streams v:0 -show_entries stream=codec_name,avg_frame_rate -of "
                               L"default=noprint_wrappers=1 \"" + path + L"\"",
                               videoProbe))
            << videoProbe;
        EXPECT_NE(videoProbe.find("codec_name=h264"), std::string::npos) << videoProbe;
        // 毫秒时间基下 avg_frame_rate 为分数（如 120000/2021），按容差校验目标帧率
        const std::string rateMarker = "avg_frame_rate=";
        const std::string::size_type ratePosition = videoProbe.find(rateMarker);
        ASSERT_NE(ratePosition, std::string::npos) << videoProbe;
        const std::string rateText = videoProbe.substr(ratePosition + rateMarker.size());
        const std::string::size_type slashPosition = rateText.find('/');
        ASSERT_NE(slashPosition, std::string::npos) << videoProbe;
        const double numerator = std::atof(rateText.c_str());
        const double denominator = std::atof(rateText.c_str() + slashPosition + 1);
        ASSERT_GT(denominator, 0.0) << videoProbe;
        EXPECT_NEAR(numerator / denominator, static_cast<double>(testCase.fps), 1.0) << videoProbe;

        std::string audioProbe;
        ASSERT_TRUE(runFfprobe(L"-v error -select_streams a:0 -show_entries stream=codec_name,sample_rate -of "
                               L"default=noprint_wrappers=1 \"" + path + L"\"",
                               audioProbe))
            << audioProbe;
        EXPECT_NE(audioProbe.find("codec_name=aac"), std::string::npos) << audioProbe;
        EXPECT_NE(audioProbe.find("sample_rate=" + std::to_string(testCase.sampleRate)), std::string::npos)
            << audioProbe;
    }
}

}  // namespace
