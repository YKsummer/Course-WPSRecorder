// M2-S1 Step 1 单元测试：SPSC 环形缓冲、入口重采样、双路混音与防削波限幅。

#include <gtest/gtest.h>
#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "audio/AudioMixer.h"
#include "audio/AudioResampler.h"
#include "audio/JitterBufferReader.h"
#include "audio/PcmRingBuffer.h"
#include "audio/WasapiAudioSource.h"

namespace {

using wpsrecorder::core::AudioMixer;
using wpsrecorder::core::AudioResampler;
using wpsrecorder::core::JitterBufferReader;
using wpsrecorder::core::PcmRingBuffer;
using wpsrecorder::core::WasapiAudioSource;

constexpr double kTwoPi = 6.283185307179586476925286766559;

TEST(TPcm001Ring, CapacityRoundsUpToPowerOfTwo) {
    PcmRingBuffer ring(1000);
    EXPECT_EQ(ring.capacity(), 1024u);
    EXPECT_EQ(ring.availableRead(), 0u);
    EXPECT_EQ(ring.availableWrite(), 1024u);
}

TEST(TPcm002Ring, WriteReadRoundTripKeepsOrder) {
    PcmRingBuffer ring(16);
    const float input[4] = {0.1f, -0.2f, 0.3f, -0.4f};
    EXPECT_EQ(ring.write(input, 4), 4u);
    EXPECT_EQ(ring.availableRead(), 4u);

    float output[4] = {};
    EXPECT_EQ(ring.readOrPadSilence(output, 4), 4u);
    for (int index = 0; index < 4; ++index) {
        EXPECT_FLOAT_EQ(output[index], input[index]);
    }
    EXPECT_EQ(ring.availableRead(), 0u);
}

TEST(TPcm003Ring, WrapAroundAcrossBufferBoundary) {
    PcmRingBuffer ring(1024);
    std::vector<float> first(1000);
    for (std::size_t index = 0; index < first.size(); ++index) {
        first[index] = static_cast<float>(index);
    }
    ASSERT_EQ(ring.write(first.data(), first.size()), first.size());

    std::vector<float> sink(first.size());
    ASSERT_EQ(ring.readOrPadSilence(sink.data(), sink.size()), sink.size());
    EXPECT_FLOAT_EQ(sink.back(), 999.0f);

    // 写指针已到 1000，再写 1000 个样本必然跨越缓冲区尾部
    std::vector<float> second(1000);
    for (std::size_t index = 0; index < second.size(); ++index) {
        second[index] = static_cast<float>(index) + 1000.0f;
    }
    ASSERT_EQ(ring.write(second.data(), second.size()), second.size());
    ASSERT_EQ(ring.readOrPadSilence(sink.data(), sink.size()), sink.size());
    EXPECT_FLOAT_EQ(sink.front(), 1000.0f);
    EXPECT_FLOAT_EQ(sink.back(), 1999.0f);
}

TEST(TPcm004Ring, EmptyReadPadsSilenceWithoutConsuming) {
    PcmRingBuffer ring(16);
    std::vector<float> output(8, 1.0f);
    EXPECT_EQ(ring.readOrPadSilence(output.data(), output.size()), 0u);
    for (const float sample : output) {
        EXPECT_FLOAT_EQ(sample, 0.0f);
    }
    EXPECT_EQ(ring.availableRead(), 0u);
}

TEST(TPcm005Ring, OverflowTruncatesWriteAndKeepsUnreadData) {
    PcmRingBuffer ring(1024);
    std::vector<float> fill(1024, 0.5f);
    ASSERT_EQ(ring.write(fill.data(), fill.size()), 1024u);
    const float extra = 1.0f;
    EXPECT_EQ(ring.write(&extra, 1), 0u);
    EXPECT_EQ(ring.availableRead(), 1024u);
    EXPECT_EQ(ring.availableWrite(), 0u);
}

TEST(TPcm006Ring, DiscardPendingDropsUnreadData) {
    PcmRingBuffer ring(16);
    const float input[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    ASSERT_EQ(ring.write(input, 4), 4u);
    ring.discardPending();
    EXPECT_EQ(ring.availableRead(), 0u);
    EXPECT_EQ(ring.availableWrite(), ring.capacity());
}

TEST(TRes001Resampler, ConvertsFloatMono44100ToOneSecondOf48kStereo) {
    constexpr int inputRate = 44100;
    constexpr int inputFrames = inputRate;
    std::vector<float> input(inputFrames);
    for (int frame = 0; frame < inputFrames; ++frame) {
        input[static_cast<std::size_t>(frame)] =
            static_cast<float>(0.4 * std::sin(kTwoPi * 440.0 * static_cast<double>(frame) / inputRate));
    }

    AudioResampler resampler;
    ASSERT_TRUE(resampler.init(inputRate, 1, 32, 0, true, 48000, 2)) << resampler.lastError();
    std::vector<float> output;
    const std::size_t outFrames = resampler.convert(reinterpret_cast<const std::uint8_t*>(input.data()),
                                                     input.size(), output);

    EXPECT_NEAR(static_cast<double>(outFrames), 48000.0, 24.0);
    ASSERT_GE(output.size(), outFrames * 2);
    double energy = 0.0;
    double channelDelta = 0.0;
    for (std::size_t frame = 0; frame < outFrames; ++frame) {
        const float left = output[frame * 2];
        const float right = output[frame * 2 + 1];
        energy += std::fabs(static_cast<double>(left));
        channelDelta += std::fabs(static_cast<double>(left - right));
    }
    EXPECT_GT(energy, 1.0);
    EXPECT_LT(channelDelta, 1e-3);
}

TEST(TRes002Resampler, ConvertsInt16SixChannel96kTo48kStereo) {
    constexpr int inputRate = 96000;
    constexpr int inputChannels = 6;
    constexpr int inputFrames = inputRate / 2;
    std::vector<std::int16_t> input(static_cast<std::size_t>(inputFrames) * inputChannels);
    for (int frame = 0; frame < inputFrames; ++frame) {
        for (int channel = 0; channel < inputChannels; ++channel) {
            const double phase = kTwoPi * 220.0 * static_cast<double>(frame) / inputRate;
            input[static_cast<std::size_t>(frame) * inputChannels + static_cast<std::size_t>(channel)] =
                static_cast<std::int16_t>(8000.0 * std::sin(phase + 0.1 * channel));
        }
    }

    AudioResampler resampler;
    ASSERT_TRUE(resampler.init(inputRate, inputChannels, 16, 0x3F, false, 48000, 2)) << resampler.lastError();
    std::vector<float> output;
    const std::size_t outFrames = resampler.convert(reinterpret_cast<const std::uint8_t*>(input.data()),
                                                     static_cast<std::size_t>(inputFrames), output);

    EXPECT_NEAR(static_cast<double>(outFrames), 24000.0, 32.0);
    ASSERT_GE(output.size(), outFrames * 2);
    bool hasSignal = false;
    for (std::size_t index = 0; index < outFrames * 2; ++index) {
        if (std::fabs(output[index]) > 0.01f) {
            hasSignal = true;
            break;
        }
    }
    EXPECT_TRUE(hasSignal);
}

TEST(TRes003Resampler, RejectsPacked24BitPcm) {
    AudioResampler resampler;
    EXPECT_FALSE(resampler.init(48000, 2, 24, 0, false, 48000, 2));
    EXPECT_FALSE(resampler.lastError().empty());
}

// 44.1kHz 输出防降调：48k 立体声 440Hz 输入分块重采样后，总帧数与过零率必须仍对应 440Hz
TEST(TResamp004Downsample48kTo44100, DownsampleKeepsPitchAndDuration) {
    AudioResampler resampler;
    ASSERT_TRUE(resampler.init(48000, 2, 32, 0, true, 44100, 2)) << resampler.lastError();

    constexpr int kInputRate = 48000;
    constexpr int kChunkFrames = 480;
    constexpr int kChunkCount = kInputRate / kChunkFrames;  // 100 块 = 1.0 秒
    std::vector<float> input(static_cast<std::size_t>(kChunkFrames) * 2);
    std::vector<float> output;
    std::vector<float> mono;
    mono.reserve(44100);
    std::size_t outputFrames = 0;
    double phase = 0.0;
    const double phaseStep = kTwoPi * 440.0 / kInputRate;

    for (int chunk = 0; chunk < kChunkCount; ++chunk) {
        for (int frame = 0; frame < kChunkFrames; ++frame) {
            const auto sample = static_cast<float>(0.5 * std::sin(phase));
            input[static_cast<std::size_t>(frame) * 2] = sample;
            input[static_cast<std::size_t>(frame) * 2 + 1] = sample;
            phase += phaseStep;
        }
        const std::size_t converted = resampler.convert(reinterpret_cast<const std::uint8_t*>(input.data()),
                                                        kChunkFrames, output);
        outputFrames += converted;
        for (std::size_t frame = 0; frame < converted; ++frame) {
            mono.push_back(output[frame * 2]);
        }
    }

    EXPECT_NEAR(static_cast<double>(outputFrames), 44100.0, 64.0);

    const std::size_t skip = static_cast<std::size_t>(44100 / 1000);  // 忽略首尾 1ms 滤波器边界
    ASSERT_GT(mono.size(), skip * 2 + 2);
    int crossings = 0;
    for (std::size_t index = skip + 1; index < mono.size() - skip; ++index) {
        if ((mono[index - 1] <= 0.0f && mono[index] > 0.0f) || (mono[index - 1] >= 0.0f && mono[index] < 0.0f)) {
            ++crossings;
        }
    }
    const double seconds = static_cast<double>(mono.size() - skip * 2) / 44100.0;
    const double frequency = (static_cast<double>(crossings) / 2.0) / seconds;
    EXPECT_NEAR(frequency, 440.0, 5.0);
}

TEST(TMix001Mixer, UnityGainSumsBothBranches) {
    AudioMixer mixer;
    const float system[4] = {0.5f, -0.5f, 0.1f, 0.0f};
    const float mic[4] = {0.25f, 0.25f, -0.1f, 0.0f};
    float output[4] = {};
    mixer.mix(system, mic, output, 4);
    EXPECT_FLOAT_EQ(output[0], 0.75f);
    EXPECT_FLOAT_EQ(output[1], -0.25f);
    EXPECT_NEAR(output[2], 0.0f, 1e-6f);
}

TEST(TMix002Mixer, SoftClipKeepsFullScaleSumInsideUnity) {
    AudioMixer mixer;
    const float system[3] = {1.0f, -1.0f, 0.95f};
    const float mic[3] = {1.0f, -1.0f, 0.95f};
    float output[3] = {};
    mixer.mix(system, mic, output, 3);
    for (const float sample : output) {
        EXPECT_LE(sample, 1.0f);
        EXPECT_GE(sample, -1.0f);
    }
    EXPECT_GT(output[0], 0.9f);
    EXPECT_GT(output[2], 0.9f);
}

TEST(TMix003Mixer, GainAndMuteAreAtomicAndRespected) {
    AudioMixer mixer;
    mixer.setSystemGain(0.5f);
    mixer.setMicGain(0.25f);
    mixer.resetSmoothing();
    const float system[2] = {0.8f, 0.8f};
    const float mic[2] = {0.8f, 0.8f};
    float output[2] = {};
    mixer.mix(system, mic, output, 2);
    EXPECT_NEAR(output[0], 0.6f, 1e-6f);

    mixer.setSystemMuted(true);
    mixer.resetSmoothing();
    mixer.mix(system, mic, output, 2);
    EXPECT_NEAR(output[0], 0.2f, 1e-6f);

    mixer.setSystemMuted(false);
    mixer.setMicMuted(true);
    mixer.resetSmoothing();
    mixer.mix(system, mic, output, 2);
    EXPECT_NEAR(output[0], 0.4f, 1e-6f);
}

TEST(TMix004Mixer, NullBranchTreatedAsSilence) {
    AudioMixer mixer;
    const float mic[3] = {0.3f, 0.0f, -0.3f};
    float output[3] = {};
    mixer.mix(nullptr, mic, output, 3);
    EXPECT_FLOAT_EQ(output[0], 0.3f);
    EXPECT_FLOAT_EQ(output[2], -0.3f);
}

TEST(TMix005Mixer, GainChangeRampsSmoothlyWithinFiveMilliseconds) {
    AudioMixer mixer;
    mixer.setSystemGain(0.0f);  // 从当前 1.0 斜坡下降到 0

    std::vector<float> block(960, 1.0f);  // 480 帧立体声 = 10ms
    std::vector<float> output(960, -1.0f);
    mixer.mix(block.data(), nullptr, output.data(), block.size());

    EXPECT_GT(output.front(), 0.0f) << "斜坡起点不应出现阶跃";
    EXPECT_LT(output.front(), 1.0f);
    EXPECT_LT(output[2], output[0]) << "增益必须逐帧下降";
    EXPECT_LT(output[956], 0.01f) << "5ms（480 个交错样本）内应逼近目标 0";
    EXPECT_GE(output.front(), 0.0f);
    EXPECT_LE(output.front(), 1.0f);

    // 第二块应完全静音且无残留毛刺
    mixer.mix(block.data(), nullptr, output.data(), block.size());
    EXPECT_FLOAT_EQ(output.front(), 0.0f);
    EXPECT_FLOAT_EQ(output.back(), 0.0f);
}

TEST(TMix006Mixer, SoftClipKneeKeepsLinearRangeAndBoundedOutput) {
    EXPECT_FLOAT_EQ(AudioMixer::softClip(0.5f), 0.5f);
    EXPECT_FLOAT_EQ(AudioMixer::softClip(-0.84f), -0.84f);
    EXPECT_LT(AudioMixer::softClip(0.9f), 0.9f);
    EXPECT_LE(AudioMixer::softClip(2.0f), 1.0f);
    EXPECT_GE(AudioMixer::softClip(-2.0f), -1.0f);
    EXPECT_GT(AudioMixer::softClip(2.0f), 0.98f);
}

TEST(TWasapi001Source, MissingDeviceDegradesToContinuousSilence) {
    WasapiAudioSource source(WasapiAudioSource::Mode::Microphone);
    // 全零 GUID 必然不存在，用于稳定触发 E_NOTFOUND 降级路径
    source.setDeviceId(L"{00000000-0000-0000-0000-000000000000}");
    ASSERT_TRUE(source.initialize(48000, 2));
    ASSERT_TRUE(source.start());

    for (int wait = 0; wait < 100 && !source.degraded(); ++wait) {
        Sleep(10);
    }
    EXPECT_TRUE(source.degraded());
    EXPECT_FALSE(source.degradedReason().empty());

    for (int chunkIndex = 0; chunkIndex < 3; ++chunkIndex) {
        wpsrecorder::core::AudioChunk chunk;
        ASSERT_TRUE(source.readChunk(chunk, 0));
        EXPECT_EQ(chunk.numFrames, 480);
        EXPECT_EQ(chunk.sampleRate, 48000);
        EXPECT_EQ(chunk.channels, 2);
        ASSERT_NE(chunk.interleavedPcm, nullptr);
        for (int index = 0; index < chunk.numFrames * chunk.channels; ++index) {
            EXPECT_FLOAT_EQ(chunk.interleavedPcm[index], 0.0f);
        }
    }

    const auto started = std::chrono::steady_clock::now();
    source.stop();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
    // 无设备时采集线程处于退避重试循环，stop 必须立即唤醒而不是等满 1000ms 退避
    EXPECT_LT(elapsedMs, 1000);
}

TEST(TWasapi003Source, ReconnectRequestRebuildsStreamAndKeepsFixedChunks) {
    WasapiAudioSource source(WasapiAudioSource::Mode::Loopback);
    ASSERT_TRUE(source.initialize(48000, 2));
    ASSERT_TRUE(source.start());

    for (int wait = 0; wait < 100 && source.sessionOpenCount() == 0; ++wait) {
        Sleep(10);
    }
    ASSERT_GE(source.sessionOpenCount(), 1u);

    const std::uint64_t beforeReconnect = source.sessionOpenCount();
    source.requestReconnect();
    for (int wait = 0; wait < 150 && source.sessionOpenCount() <= beforeReconnect; ++wait) {
        Sleep(10);
    }
    EXPECT_GE(source.sessionOpenCount(), beforeReconnect + 1) << "主动重连请求必须触发采集流重建";
    EXPECT_FALSE(source.degraded()) << "本地存在默认播放设备时重建后应恢复正常态";

    for (int chunkIndex = 0; chunkIndex < 3; ++chunkIndex) {
        wpsrecorder::core::AudioChunk chunk;
        ASSERT_TRUE(source.readChunk(chunk, 0));
        EXPECT_EQ(chunk.numFrames, 480);
        EXPECT_EQ(chunk.channels, 2);
    }

    const auto reconnectStopStarted = std::chrono::steady_clock::now();
    source.stop();
    const auto reconnectStopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - reconnectStopStarted)
                                     .count();
    EXPECT_LT(reconnectStopMs, 1000);
}

TEST(TWasapi002Source, DefaultLoopbackYieldsFixedTenMillisecondChunks) {
    WasapiAudioSource source(WasapiAudioSource::Mode::Loopback);
    ASSERT_TRUE(source.initialize(48000, 2));
    ASSERT_TRUE(source.start());
    Sleep(150);

    for (int chunkIndex = 0; chunkIndex < 5; ++chunkIndex) {
        wpsrecorder::core::AudioChunk chunk;
        ASSERT_TRUE(source.readChunk(chunk, 0));
        EXPECT_EQ(chunk.numFrames, 480);
        EXPECT_EQ(chunk.channels, 2);
        ASSERT_NE(chunk.interleavedPcm, nullptr);
    }

    const auto started = std::chrono::steady_clock::now();
    source.stop();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
    EXPECT_LT(elapsedMs, 1500);
}

TEST(TJit001Jitter, PrimesThirtyMillisecondsBeforeConsuming) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);
    std::vector<float> tenMs(480 * 2, 0.5f);

    ASSERT_EQ(ring.write(tenMs.data(), tenMs.size()), tenMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_TRUE(reader.priming());
    for (const float sample : chunk) {
        EXPECT_FLOAT_EQ(sample, 0.0f);
    }

    // 凑满 30ms 水位后进入稳态消费；预缓冲退出瞬间首块做 240 帧淡入
    std::vector<float> twentyMs(48000 * 2 * 20 / 1000, 0.5f);
    ASSERT_EQ(ring.write(twentyMs.data(), twentyMs.size()), twentyMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_FALSE(reader.priming());
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 0.5f);
}

TEST(TJit002Jitter, PrimingTimesOutAfterSixtyMilliseconds) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);

    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_TRUE(reader.priming());
    Sleep(65);
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_FALSE(reader.priming()) << "预缓冲等待超过 60ms 必须放行，避免静音设备永久卡住";

    std::vector<float> twentyMs(1920, 1.0f);
    ASSERT_EQ(ring.write(twentyMs.data(), twentyMs.size()), twentyMs.size());
    ASSERT_EQ(reader.read(chunk.data(), 480), 960u);
    // 刚从欠载恢复：前 240 帧淡入，之后恢复满幅
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 1.0f);
}

TEST(TJit003Jitter, HighWatermarkTrimsToEightyMilliseconds) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);

    std::vector<float> fiftyMs(4800, 0.5f);
    ASSERT_EQ(ring.write(fiftyMs.data(), fiftyMs.size()), fiftyMs.size());
    ASSERT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_FALSE(reader.priming());

    // 再灌 400ms 数据，超过 350ms 高水位后显式裁剪到 80ms
    std::vector<float> bulk(38400, 1.0f);
    ASSERT_EQ(ring.write(bulk.data(), bulk.size()), bulk.size());
    reader.trimExcessIfNeeded();
    EXPECT_GT(reader.lastTrimmedFloats(), 0u);
    EXPECT_LE(ring.availableRead(), 7680u) << "裁剪后水位应回落到约 80ms";

    // 裁剪后的下一次读取必须带 240 帧淡入，避免电平跳变
    ASSERT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 1.0f);
}

TEST(TJit005Jitter, BurstDrainHasNoHollowThenTrimOnlyAfterBurst) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);

    // 退出 50ms 预缓冲
    std::vector<float> fiftyMs(4800, 1.0f);
    ASSERT_EQ(ring.write(fiftyMs.data(), fiftyMs.size()), fiftyMs.size());
    ASSERT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_FALSE(reader.priming());

    // 模拟视频单帧软编卡顿：先积压 160ms，再一次突发消费 140ms
    std::vector<float> burst(48000 * 2 * 160 / 1000, 1.0f);
    ASSERT_EQ(ring.write(burst.data(), burst.size()), burst.size());
    for (int chunkIndex = 0; chunkIndex < 14; ++chunkIndex) {
        ASSERT_EQ(reader.read(chunk.data(), 480), 960u) << "第 " << chunkIndex << " 块不应欠载";
        for (const float sample : chunk) {
            EXPECT_GT(sample, 0.0f) << "突发消费全程不得出现静音洞";
        }
    }
    EXPECT_EQ(reader.lastTrimmedFloats(), 0u);

    // 突发结束后才裁剪：20ms 残余未到 350ms，不应误裁
    reader.trimExcessIfNeeded();
    EXPECT_EQ(reader.lastTrimmedFloats(), 0u);

    // 再积压 400ms 后显式裁剪，回落 80ms 并淡入
    std::vector<float> bulk(38400, 1.0f);
    ASSERT_EQ(ring.write(bulk.data(), bulk.size()), bulk.size());
    reader.trimExcessIfNeeded();
    EXPECT_GT(reader.lastTrimmedFloats(), 0u);
    EXPECT_LE(ring.availableRead(), 7680u);
    ASSERT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 1.0f);
}

TEST(TJit004Jitter, UnderrunFadesOutTailAndFadesInOnRecovery) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);

    // 先让 100ms 预缓冲超时生效
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    Sleep(105);
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);

    // 仅 5ms 数据：读取 10ms 块时欠载，有效末尾必须淡出到 0
    std::vector<float> fiveMs(240 * 2, 1.0f);
    ASSERT_EQ(ring.write(fiveMs.data(), fiveMs.size()), fiveMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 480u);
    EXPECT_LT(std::fabs(chunk[(240 - 1) * 2]), 1e-6f);
    EXPECT_FLOAT_EQ(chunk[240 * 2], 0.0f);

    // 恢复供数：前 240 帧淡入，随后满幅
    std::vector<float> twentyMs(1920, 1.0f);
    ASSERT_EQ(ring.write(twentyMs.data(), twentyMs.size()), twentyMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 1.0f);
}

TEST(TJit006Jitter, ReprimesAfterThreeConsecutiveUnderruns) {
    PcmRingBuffer ring(48000 * 2);
    JitterBufferReader reader(ring, 48000, 2);
    std::vector<float> chunk(480 * 2, -1.0f);

    // 先让预缓冲超时退出
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    Sleep(65);
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_FALSE(reader.priming());

    // 连续 3 次空读欠载后应自动重进 30ms 预缓冲
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_TRUE(reader.priming()) << "连续欠载 3 次必须重新攒垫层，杜绝贴底反复切丝";

    // 只补 20ms 不足以放行
    std::vector<float> twentyMs(1920, 1.0f);
    ASSERT_EQ(ring.write(twentyMs.data(), twentyMs.size()), twentyMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 0u);
    EXPECT_TRUE(reader.priming());

    // 补足 30ms 后平滑放行
    std::vector<float> thirtyMs(2880, 1.0f);
    ASSERT_EQ(ring.write(thirtyMs.data(), thirtyMs.size()), thirtyMs.size());
    EXPECT_EQ(reader.read(chunk.data(), 480), 960u);
    EXPECT_FALSE(reader.priming());
    EXPECT_LT(chunk.front(), 0.05f);
    EXPECT_FLOAT_EQ(chunk[300 * 2], 1.0f);
}

TEST(TRing007Ring, KeepLatestDiscardsHeadAndPreservesTail) {
    PcmRingBuffer ring(48000 * 2);
    std::vector<float> input(10000);
    for (std::size_t index = 0; index < input.size(); ++index) {
        input[index] = static_cast<float>(index);
    }
    ASSERT_EQ(ring.write(input.data(), input.size()), input.size());
    EXPECT_EQ(ring.availableRead(), input.size());

    ring.keepLatest(4800);
    EXPECT_EQ(ring.availableRead(), 4800u);

    std::vector<float> output(4800);
    ASSERT_EQ(ring.readOrPadSilence(output.data(), output.size()), 4800u);
    EXPECT_FLOAT_EQ(output.front(), 5200.0f);
    EXPECT_FLOAT_EQ(output.back(), 9999.0f);
}

}  // namespace
