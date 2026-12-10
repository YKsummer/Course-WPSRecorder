#pragma once

#include <cstdint>

// RecorderCore 的零 Qt 基础值类型：仅依赖 C++17 标准库与基础整型，
// 严禁在此文件（以及整个 src/core 目录）引入任何 Qt 头文件。
namespace wpsrecorder::core {

struct Size2i {
    int width = 0;
    int height = 0;
};

struct RectI {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// 归一化矩形：取值 [0.0, 1.0]，跨分辨率序列化与渲染均以此为准
struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float width = 1.0f;
    float height = 1.0f;
};

struct ColorRgba {
    std::uint8_t r = 255;
    std::uint8_t g = 255;
    std::uint8_t b = 255;
    std::uint8_t a = 255;
};

enum class PixelFormat : std::uint8_t {
    Bgra32 = 0,
    Yuv420p = 1,
    D3d11Texture2D = 2,
};

enum class ContainerFormat : std::uint8_t {
    Mp4 = 0,
    Mov = 1,
    Avi = 2,
    Flv = 3,
    Wav = 4,
};

// 视频帧视图：本身不持有内存，data[] 一律指向预分配帧池的固定槽位；
// gpuTexture 仅作只读标记（D3D11 通道 A 预留），CPU 通道 B 不引用。
struct VideoFrame {
    int width = 0;
    int height = 0;
    PixelFormat format = PixelFormat::Bgra32;
    std::int64_t ptsMs = 0;
    std::uint8_t* data[4] = {nullptr, nullptr, nullptr, nullptr};
    int linesize[4] = {0, 0, 0, 0};
    void* gpuTexture = nullptr;
    std::uint32_t poolSlotIndex = 0;
};

// 音频块视图：指向调用方持有的交错 Float32 PCM，不做拷贝
struct AudioChunk {
    const float* interleavedPcm = nullptr;
    int numFrames = 480;  // 10 ms @ 48 kHz
    int sampleRate = 48000;
    int channels = 2;
    std::int64_t ptsMs = 0;
};

}  // namespace wpsrecorder::core
