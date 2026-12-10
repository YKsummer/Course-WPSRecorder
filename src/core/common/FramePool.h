#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "common/CoreTypes.h"

namespace wpsrecorder::core {

// 预分配对齐帧池：初始化时一次性分配全部槽位，录制期间槽位物理地址恒定不变，
// 热路径零堆分配（满足 T-CMP-003 地址复用断言）。
class FramePool {
public:
    FramePool() = default;
    ~FramePool();

    FramePool(const FramePool&) = delete;
    FramePool& operator=(const FramePool&) = delete;

    bool initialize(int slotCount, int width, int height, PixelFormat format);
    void release();

    bool isReady() const { return m_slotCount > 0; }
    int slotCount() const { return m_slotCount; }
    Size2i size() const { return m_size; }
    PixelFormat format() const { return m_format; }

    // 轮转获取空闲槽位；全部占用时返回 nullptr
    VideoFrame* acquireSlot();
    void releaseSlot(int slotIndex);

    VideoFrame& frameAt(int slotIndex);
    const VideoFrame& frameAt(int slotIndex) const;

    // BGRA32 为 width*4；YUV420P 为亮度平面行宽，均按 32 字节向上对齐
    static int alignedStride(int width, PixelFormat format);

private:
    struct Slot {
        VideoFrame frame;
        std::uint8_t* buffer = nullptr;
        std::atomic<bool> inUse{false};
    };

    bool allocateSlot(Slot& slot, int width, int height, PixelFormat format);

    std::unique_ptr<Slot[]> m_slots;
    int m_slotCount = 0;
    std::atomic<int> m_nextHint{0};
    Size2i m_size;
    PixelFormat m_format = PixelFormat::Bgra32;
};

}  // namespace wpsrecorder::core
