#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "common/CoreTypes.h"
#include "common/FramePool.h"
#include "common/SrwImmutableSnapshot.h"
#include "layers/ICompositorLayer.h"

struct SwsContext;

namespace wpsrecorder::core {

// 通道 B 纯 CPU 合成器：预分配帧池 + 复用 SwsContext + 无锁图层快照；
// 默认休眠（不分配任何帧池与转换上下文），initialize 后激活，stop 后彻底销毁。
class SceneCompositor {
public:
    SceneCompositor() = default;
    ~SceneCompositor();

    SceneCompositor(const SceneCompositor&) = delete;
    SceneCompositor& operator=(const SceneCompositor&) = delete;

    // outputSize 自动对齐到偶数（YUV420P 要求）
    bool initialize(Size2i outputSize);
    void stop();

    bool isActive() const { return m_active; }
    Size2i outputSize() const { return m_outputSize; }
    int workerThreadCount() const { return m_active ? m_workerThreadCount : 0; }

    // 按 zOrder 升序固化图层快照（写路径仅做一次指针交接）
    void setLayers(std::vector<std::shared_ptr<ICompositorLayer>> layers);
    std::vector<std::shared_ptr<ICompositorLayer>> layers() const;

    // baseVideo 可为 nullptr（纯图层合成）；输出帧来自预分配 YUV420P 池，
    // 调用方使用完毕后必须调用 releaseOutputFrame() 归还槽位。
    // composedBgra 非空时回传“已烘焙水印”的 BGRA 画布视图，有效期到本次 releaseOutputFrame()：
    // 录制态预览直接消费该画布，彻底绕开 YUV420P→BGRA 的颜色矩阵往返。
    bool composeFrame(const VideoFrame* baseVideo, std::int64_t ptsMs, VideoFrame& outYuvFrame,
                      CpuSurface* composedBgra = nullptr);
    void releaseOutputFrame(const VideoFrame& frame);

    const FramePool& canvasPool() const { return m_canvasPool; }
    const FramePool& outputPool() const { return m_outputPool; }

private:
    bool ensureBaseScaler(const VideoFrame& baseVideo);

    common::SrwImmutableSnapshot<std::vector<std::shared_ptr<ICompositorLayer>>> m_layersSnapshot;
    FramePool m_canvasPool;
    FramePool m_outputPool;
    SwsContext* m_bgraToYuv = nullptr;
    SwsContext* m_baseScaler = nullptr;
    Size2i m_baseSourceSize;
    PixelFormat m_baseSourceFormat = PixelFormat::Bgra32;
    Size2i m_outputSize;
    int m_workerThreadCount = 0;
    bool m_active = false;
    int m_retainedCanvasSlot = -1;  // 供录制态预览消费的 BGRA 画布槽位，releaseOutputFrame 时归还
};

}  // namespace wpsrecorder::core
