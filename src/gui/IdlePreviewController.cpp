#include "IdlePreviewController.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "source/VideoSourceFactory.h"

namespace wpsrecorder::gui {

bool IdlePreviewController::start(const core::SourceConfig& sourceConfig,
                                  std::vector<std::shared_ptr<core::ICompositorLayer>> layers,
                                  FrameCallback onFrame, StatusCallback onStatus) {
    stop();
    if (!onFrame) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_layersMutex);
        m_layers = std::move(layers);
        m_layersDirty = false;
    }
    m_onFrame = std::move(onFrame);
    m_onStatus = std::move(onStatus);
    m_running.store(true, std::memory_order_release);
    m_worker = std::thread(&IdlePreviewController::workerLoop, this, sourceConfig);
    return true;
}

void IdlePreviewController::updateLayers(std::vector<std::shared_ptr<core::ICompositorLayer>> layers) {
    {
        std::lock_guard<std::mutex> lock(m_layersMutex);
        m_layers = std::move(layers);
        m_layersDirty = true;
    }
    m_wakeCv.notify_one();
}

void IdlePreviewController::stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        m_wakeCv.notify_all();
        if (m_worker.joinable()) {
            m_worker.join();
        }
        return;
    }
    m_wakeCv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_lastSourceBgra.clear();
    m_lastSourceBgra.shrink_to_fit();
    m_lastSourceW = 0;
    m_lastSourceH = 0;
    m_lastSourceStride = 0;
    m_canvasBgra.clear();
    m_canvasBgra.shrink_to_fit();
}

void IdlePreviewController::storeDownsampledSource(const std::uint8_t* srcData, int srcW, int srcH, int srcStride) {
    constexpr int kMaxPreviewEdge = 1280;
    int dstW = srcW;
    int dstH = srcH;
    if (srcW > kMaxPreviewEdge || srcH > kMaxPreviewEdge) {
        if (srcW >= srcH) {
            dstW = kMaxPreviewEdge;
            dstH = std::max(2, (srcH * kMaxPreviewEdge / srcW) & ~1);
        } else {
            dstH = kMaxPreviewEdge;
            dstW = std::max(2, (srcW * kMaxPreviewEdge / srcH) & ~1);
        }
    }
    const std::size_t dstRowBytes = static_cast<std::size_t>(dstW) * 4u;
    const std::size_t totalBytes = dstRowBytes * static_cast<std::size_t>(dstH);
    if (m_lastSourceBgra.size() != totalBytes) {
        m_lastSourceBgra.resize(totalBytes);
    }
    m_lastSourceW = dstW;
    m_lastSourceH = dstH;
    m_lastSourceStride = static_cast<int>(dstRowBytes);
    m_lastPreviewW.store(dstW, std::memory_order_relaxed);
    m_lastPreviewH.store(dstH, std::memory_order_relaxed);

    if (dstW == srcW && dstH == srcH) {
        for (int row = 0; row < dstH; ++row) {
            std::memcpy(m_lastSourceBgra.data() + static_cast<std::size_t>(row) * dstRowBytes,
                        srcData + static_cast<std::size_t>(row) * static_cast<std::size_t>(srcStride), dstRowBytes);
        }
        return;
    }

    // 快速 2x2 整数箱式降采样（常见 2560x1440 -> 1280x720 恰好 2:1，画面平滑且 < 1ms）
    if (srcW == dstW * 2 && srcH == dstH * 2) {
        for (int y = 0; y < dstH; ++y) {
            const std::uint8_t* row0 =
                srcData + static_cast<std::size_t>(y * 2) * static_cast<std::size_t>(srcStride);
            const std::uint8_t* row1 =
                srcData + static_cast<std::size_t>(y * 2 + 1) * static_cast<std::size_t>(srcStride);
            std::uint8_t* dst = m_lastSourceBgra.data() + static_cast<std::size_t>(y) * dstRowBytes;
            for (int x = 0; x < dstW; ++x) {
                const int sx = x * 8;
                const int dx = x * 4;
                dst[dx + 0] = static_cast<std::uint8_t>(
                    (row0[sx + 0] + row0[sx + 4] + row1[sx + 0] + row1[sx + 4] + 2) >> 2);
                dst[dx + 1] = static_cast<std::uint8_t>(
                    (row0[sx + 1] + row0[sx + 5] + row1[sx + 1] + row1[sx + 5] + 2) >> 2);
                dst[dx + 2] = static_cast<std::uint8_t>(
                    (row0[sx + 2] + row0[sx + 6] + row1[sx + 2] + row1[sx + 6] + 2) >> 2);
                dst[dx + 3] = 255;
            }
        }
        return;
    }

    // 通用定点数最近邻降采样（任意超大分辨率安全兜底）
    for (int y = 0; y < dstH; ++y) {
        const int srcY = std::min(srcH - 1, (y * srcH) / dstH);
        const std::uint8_t* srcRow = srcData + static_cast<std::size_t>(srcY) * static_cast<std::size_t>(srcStride);
        std::uint8_t* dstRow = m_lastSourceBgra.data() + static_cast<std::size_t>(y) * dstRowBytes;
        for (int x = 0; x < dstW; ++x) {
            const int srcX = std::min(srcW - 1, (x * srcW) / dstW);
            std::memcpy(dstRow + static_cast<std::size_t>(x) * 4u, srcRow + static_cast<std::size_t>(srcX) * 4u, 4u);
        }
    }
}

void IdlePreviewController::compositeAndSubmit(const std::vector<std::shared_ptr<core::ICompositorLayer>>& layers) {
    if (m_lastSourceBgra.empty() || m_lastSourceW <= 0 || m_lastSourceH <= 0 || !m_onFrame) {
        return;
    }
    bool hasVisibleLayer = false;
    for (const auto& layer : layers) {
        if (layer && layer->isVisible()) {
            hasVisibleLayer = true;
            break;
        }
    }
    if (!hasVisibleLayer) {
        m_onFrame(m_lastSourceBgra.data(), m_lastSourceW, m_lastSourceH, m_lastSourceStride);
        return;
    }
    if (m_canvasBgra.size() != m_lastSourceBgra.size()) {
        m_canvasBgra.resize(m_lastSourceBgra.size());
    }
    std::memcpy(m_canvasBgra.data(), m_lastSourceBgra.data(), m_lastSourceBgra.size());

    core::CpuSurface canvas;
    canvas.bgraData = m_canvasBgra.data();
    canvas.width = m_lastSourceW;
    canvas.height = m_lastSourceH;
    canvas.stride = m_lastSourceStride;
    const std::int64_t ptsMs = static_cast<std::int64_t>(GetTickCount64());
    for (const auto& layer : layers) {
        if (layer && layer->isVisible()) {
            layer->renderCpu(canvas, ptsMs);
        }
    }
    m_onFrame(canvas.bgraData, canvas.width, canvas.height, canvas.stride);
}

void IdlePreviewController::workerLoop(core::SourceConfig sourceConfig) {
    // 采集源的创建/启动/取帧/停止全部在本线程内完成，禁止跨线程释放 GDI DC
    std::unique_ptr<core::IVideoSource> source = core::VideoSourceFactory::create(sourceConfig, false);
    if (!source) {
        if (m_onStatus) {
            m_onStatus(QStringLiteral("无法创建预览采集源"));
        }
        m_running.store(false, std::memory_order_release);
        return;
    }
    if (!source->start()) {
        if (m_onStatus) {
            m_onStatus(QStringLiteral("预览采集源启动失败"));
        }
        source->stop();
        m_running.store(false, std::memory_order_release);
        return;
    }

    const auto frameInterval = std::chrono::milliseconds(33);  // ~30fps 桌面底帧刷新
    auto nextTick = std::chrono::steady_clock::now();
    while (m_running.load(std::memory_order_acquire)) {
        if (sourceConfig.targetWindow != nullptr &&
            !::IsWindow(static_cast<HWND>(sourceConfig.targetWindow))) {
            if (m_onStatus) {
                m_onStatus(QStringLiteral("目标窗口已关闭，请重新选择窗口"));
            }
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        bool needCapture = m_lastSourceBgra.empty() || now >= nextTick;
        if (needCapture) {
            core::VideoFrame frame;
            if (source->acquireFrame(frame, 20) && frame.format == core::PixelFormat::Bgra32 &&
                frame.data[0] != nullptr && frame.width > 0 && frame.height > 0) {
                storeDownsampledSource(frame.data[0], frame.width, frame.height, frame.linesize[0]);
            }
            nextTick = std::chrono::steady_clock::now() + frameInterval;
        }

        std::vector<std::shared_ptr<core::ICompositorLayer>> layers;
        bool wasDirtyWake = false;
        {
            std::lock_guard<std::mutex> lock(m_layersMutex);
            layers = m_layers;
            wasDirtyWake = m_layersDirty;
            m_layersDirty = false;
        }
        if (!m_lastSourceBgra.empty()) {
            const auto t0 = std::chrono::steady_clock::now();
            compositeAndSubmit(layers);
            if (wasDirtyWake && !needCapture) {
                const auto elapsedUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                        .count();
                m_lastRecompositeUs.store(elapsedUs, std::memory_order_relaxed);
            }
        }

        std::unique_lock<std::mutex> waitLock(m_layersMutex);
        m_wakeCv.wait_until(waitLock, nextTick, [this]() {
            return !m_running.load(std::memory_order_acquire) || m_layersDirty;
        });
    }

    source->stop();
    source.reset();
}

}  // namespace wpsrecorder::gui
