#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <QString>

#include "layers/ICompositorLayer.h"
#include "source/IVideoSource.h"

namespace wpsrecorder::gui {

// 未录制（Idle 态）实时取景控制器：
// - 零 FFmpeg 依赖：仅 VideoSourceFactory + 图层 renderCpu + 画布递交；
// - 采集源的全部创建/启动/取帧/停止都在工作线程内完成（GDI DC 线程归属闭环）；
// - ~20fps 节流，窗口模式目标失效时自动停止并回调提示。
class IdlePreviewController {
public:
    using FrameCallback = std::function<void(const std::uint8_t* bgra, int width, int height, int stride)>;
    using StatusCallback = std::function<void(const QString& hint)>;

    ~IdlePreviewController() { stop(); }

    bool start(const core::SourceConfig& sourceConfig,
               std::vector<std::shared_ptr<core::ICompositorLayer>> layers, FrameCallback onFrame,
               StatusCallback onStatus);
    void updateLayers(std::vector<std::shared_ptr<core::ICompositorLayer>> layers);
    void stop();
    bool isRunning() const { return m_running.load(std::memory_order_acquire); }
    // 最近一次图层脏唤醒重合成耗时（微秒）与预览底帧分辨率（供运行期性能自证）
    std::int64_t lastRecompositeMicros() const { return m_lastRecompositeUs.load(std::memory_order_relaxed); }
    int lastPreviewWidth() const { return m_lastPreviewW.load(std::memory_order_relaxed); }
    int lastPreviewHeight() const { return m_lastPreviewH.load(std::memory_order_relaxed); }

private:
    void workerLoop(core::SourceConfig sourceConfig);
    void storeDownsampledSource(const std::uint8_t* srcData, int srcW, int srcH, int srcStride);
    void compositeAndSubmit(const std::vector<std::shared_ptr<core::ICompositorLayer>>& layers);

    std::atomic<bool> m_running{false};
    std::thread m_worker;
    std::mutex m_layersMutex;
    std::condition_variable m_wakeCv;
    bool m_layersDirty = false;
    std::vector<std::shared_ptr<core::ICompositorLayer>> m_layers;
    FrameCallback m_onFrame;
    StatusCallback m_onStatus;
    std::vector<std::uint8_t> m_lastSourceBgra;
    int m_lastSourceW = 0;
    int m_lastSourceH = 0;
    int m_lastSourceStride = 0;
    std::vector<std::uint8_t> m_canvasBgra;
    std::atomic<std::int64_t> m_lastRecompositeUs{0};
    std::atomic<int> m_lastPreviewW{0};
    std::atomic<int> m_lastPreviewH{0};
};

}  // namespace wpsrecorder::gui
