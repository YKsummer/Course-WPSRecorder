#include "compositor/SceneCompositor.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace wpsrecorder::core {
namespace {

constexpr int kCanvasSlotCount = 4;
constexpr int kOutputSlotCount = 4;

AVPixelFormat toAvPixelFormat(PixelFormat format) {
    switch (format) {
        case PixelFormat::Bgra32:
            return AV_PIX_FMT_BGRA;
        case PixelFormat::Yuv420p:
            return AV_PIX_FMT_YUV420P;
        case PixelFormat::D3d11Texture2D:
            return AV_PIX_FMT_NONE;
    }
    return AV_PIX_FMT_NONE;
}

}  // namespace

SceneCompositor::~SceneCompositor() {
    stop();
}

bool SceneCompositor::initialize(Size2i outputSize) {
    stop();
    if (outputSize.width <= 0 || outputSize.height <= 0) {
        return false;
    }
    // YUV420P 要求偶数宽高：合成画布统一向下对齐
    m_outputSize.width = outputSize.width & ~1;
    m_outputSize.height = outputSize.height & ~1;
    if (m_outputSize.width <= 0 || m_outputSize.height <= 0) {
        return false;
    }

    if (!m_canvasPool.initialize(kCanvasSlotCount, m_outputSize.width, m_outputSize.height, PixelFormat::Bgra32)) {
        stop();
        return false;
    }
    if (!m_outputPool.initialize(kOutputSlotCount, m_outputSize.width, m_outputSize.height, PixelFormat::Yuv420p)) {
        stop();
        return false;
    }

    m_bgraToYuv = sws_getContext(m_outputSize.width, m_outputSize.height, AV_PIX_FMT_BGRA, m_outputSize.width,
                                 m_outputSize.height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (m_bgraToYuv == nullptr) {
        stop();
        return false;
    }
    const int* bt709 = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(m_bgraToYuv, bt709, 1, bt709, 0, 0, 1 << 16, 1 << 16);

    m_workerThreadCount = 0;  // 通道 B 在调用线程同步合成，不创建后台工作线程
    m_active = true;
    return true;
}

void SceneCompositor::stop() {
    m_active = false;
    m_retainedCanvasSlot = -1;
    if (m_bgraToYuv != nullptr) {
        sws_freeContext(m_bgraToYuv);
        m_bgraToYuv = nullptr;
    }
    if (m_baseScaler != nullptr) {
        sws_freeContext(m_baseScaler);
        m_baseScaler = nullptr;
    }
    m_baseSourceSize = Size2i{};
    m_canvasPool.release();
    m_outputPool.release();
    m_outputSize = Size2i{};
    m_workerThreadCount = 0;
}

void SceneCompositor::setLayers(std::vector<std::shared_ptr<ICompositorLayer>> layers) {
    std::stable_sort(layers.begin(), layers.end(),
                     [](const std::shared_ptr<ICompositorLayer>& left,
                        const std::shared_ptr<ICompositorLayer>& right) {
                         return left->zOrder() < right->zOrder();
                     });
    m_layersSnapshot.store(std::make_shared<const std::vector<std::shared_ptr<ICompositorLayer>>>(std::move(layers)));
}

std::vector<std::shared_ptr<ICompositorLayer>> SceneCompositor::layers() const {
    const auto snapshot = m_layersSnapshot.loadShared();
    if (!snapshot) {
        return {};
    }
    return *snapshot;
}

bool SceneCompositor::ensureBaseScaler(const VideoFrame& baseVideo) {
    if (baseVideo.width == m_outputSize.width && baseVideo.height == m_outputSize.height &&
        baseVideo.format == PixelFormat::Bgra32) {
        return true;  // 同尺寸 BGRA 直接逐行拷贝，无需 SwsContext
    }
    const AVPixelFormat sourceFormat = toAvPixelFormat(baseVideo.format);
    if (sourceFormat == AV_PIX_FMT_NONE) {
        return false;
    }
    if (m_baseScaler != nullptr && m_baseSourceSize.width == baseVideo.width &&
        m_baseSourceSize.height == baseVideo.height && m_baseSourceFormat == baseVideo.format) {
        return true;
    }
    if (m_baseScaler != nullptr) {
        sws_freeContext(m_baseScaler);
        m_baseScaler = nullptr;
    }
    m_baseScaler = sws_getContext(baseVideo.width, baseVideo.height, sourceFormat, m_outputSize.width,
                                  m_outputSize.height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (m_baseScaler == nullptr) {
        return false;
    }
    m_baseSourceSize.width = baseVideo.width;
    m_baseSourceSize.height = baseVideo.height;
    m_baseSourceFormat = baseVideo.format;
    return true;
}

bool SceneCompositor::composeFrame(const VideoFrame* baseVideo, std::int64_t ptsMs, VideoFrame& outYuvFrame,
                                   CpuSurface* composedBgra) {
    if (!m_active || m_bgraToYuv == nullptr) {
        return false;
    }
    if (m_retainedCanvasSlot >= 0) {
        m_canvasPool.releaseSlot(m_retainedCanvasSlot);
        m_retainedCanvasSlot = -1;
    }
    VideoFrame* canvasFrame = m_canvasPool.acquireSlot();
    if (canvasFrame == nullptr) {
        return false;
    }

    CpuSurface canvas;
    canvas.bgraData = canvasFrame->data[0];
    canvas.width = m_outputSize.width;
    canvas.height = m_outputSize.height;
    canvas.stride = canvasFrame->linesize[0];
    canvas.clear(ColorRgba{0, 0, 0, 255});

    if (baseVideo != nullptr && baseVideo->data[0] != nullptr && baseVideo->width > 0 && baseVideo->height > 0) {
        if (baseVideo->width == m_outputSize.width && baseVideo->height == m_outputSize.height &&
            baseVideo->format == PixelFormat::Bgra32) {
            const std::size_t copyBytes = static_cast<std::size_t>(m_outputSize.width) * 4u;
            for (int row = 0; row < m_outputSize.height; ++row) {
                std::memcpy(canvasFrame->data[0] + static_cast<std::size_t>(row) *
                                                      static_cast<std::size_t>(canvasFrame->linesize[0]),
                            baseVideo->data[0] + static_cast<std::size_t>(row) *
                                                     static_cast<std::size_t>(baseVideo->linesize[0]),
                            copyBytes);
            }
        } else if (ensureBaseScaler(*baseVideo)) {
            const std::uint8_t* sourceSlice[4] = {baseVideo->data[0], baseVideo->data[1], baseVideo->data[2],
                                                   baseVideo->data[3]};
            int sourceStride[4] = {baseVideo->linesize[0], baseVideo->linesize[1], baseVideo->linesize[2],
                                   baseVideo->linesize[3]};
            std::uint8_t* destinationSlice[4] = {canvasFrame->data[0], nullptr, nullptr, nullptr};
            int destinationStride[4] = {canvasFrame->linesize[0], 0, 0, 0};
            sws_scale(m_baseScaler, sourceSlice, sourceStride, 0, baseVideo->height, destinationSlice,
                      destinationStride);
        }
    }

    const auto snapshot = m_layersSnapshot.loadShared();
    if (snapshot) {
        for (const std::shared_ptr<ICompositorLayer>& layer : *snapshot) {
            if (layer && layer->isVisible()) {
                layer->renderCpu(canvas, ptsMs);
            }
        }
    }

    VideoFrame* yuvFrame = m_outputPool.acquireSlot();
    if (yuvFrame == nullptr) {
        m_canvasPool.releaseSlot(static_cast<int>(canvasFrame->poolSlotIndex));
        return false;
    }
    const std::uint8_t* canvasSlice[4] = {canvasFrame->data[0], nullptr, nullptr, nullptr};
    int canvasStride[4] = {canvasFrame->linesize[0], 0, 0, 0};
    std::uint8_t* yuvSlice[4] = {yuvFrame->data[0], yuvFrame->data[1], yuvFrame->data[2], nullptr};
    int yuvStride[4] = {yuvFrame->linesize[0], yuvFrame->linesize[1], yuvFrame->linesize[2], 0};
    sws_scale(m_bgraToYuv, canvasSlice, canvasStride, 0, m_outputSize.height, yuvSlice, yuvStride);

    yuvFrame->ptsMs = ptsMs;
    outYuvFrame = *yuvFrame;
    if (composedBgra != nullptr) {
        // 画布槽位延迟到 releaseOutputFrame 归还，预览可在本次录制帧生命周期内直接读取
        *composedBgra = canvas;
        m_retainedCanvasSlot = static_cast<int>(canvasFrame->poolSlotIndex);
    } else {
        m_canvasPool.releaseSlot(static_cast<int>(canvasFrame->poolSlotIndex));
    }
    return true;
}

void SceneCompositor::releaseOutputFrame(const VideoFrame& frame) {
    if (m_retainedCanvasSlot >= 0) {
        m_canvasPool.releaseSlot(m_retainedCanvasSlot);
        m_retainedCanvasSlot = -1;
    }
    m_outputPool.releaseSlot(static_cast<int>(frame.poolSlotIndex));
}

}  // namespace wpsrecorder::core
