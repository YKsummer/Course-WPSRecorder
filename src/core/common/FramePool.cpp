#include "common/FramePool.h"

#include <cstdlib>
#include <cstring>

namespace wpsrecorder::core {
namespace {

constexpr int kAlignBytes = 32;

int alignUp(int value, int alignment) {
    if (value <= 0) {
        return 0;
    }
    return (value + alignment - 1) / alignment * alignment;
}

}  // namespace

FramePool::~FramePool() {
    release();
}

int FramePool::alignedStride(int width, PixelFormat format) {
    if (width <= 0) {
        return 0;
    }
    const int bytesPerPixel = (format == PixelFormat::Bgra32) ? 4 : 1;
    return alignUp(width * bytesPerPixel, kAlignBytes);
}

bool FramePool::initialize(int slotCount, int width, int height, PixelFormat format) {
    release();
    if (slotCount <= 0 || width <= 0 || height <= 0) {
        return false;
    }
    if (format != PixelFormat::Bgra32 && format != PixelFormat::Yuv420p) {
        return false;
    }

    std::unique_ptr<Slot[]> slots(new Slot[static_cast<std::size_t>(slotCount)]);
    for (int i = 0; i < slotCount; ++i) {
        if (!allocateSlot(slots[static_cast<std::size_t>(i)], width, height, format)) {
            for (int j = 0; j < slotCount; ++j) {
                if (slots[static_cast<std::size_t>(j)].buffer != nullptr) {
                    _aligned_free(slots[static_cast<std::size_t>(j)].buffer);
                    slots[static_cast<std::size_t>(j)].buffer = nullptr;
                }
            }
            return false;
        }
    }

    m_slots = std::move(slots);
    m_slotCount = slotCount;
    m_size.width = width;
    m_size.height = height;
    m_format = format;
    m_nextHint.store(0);
    return true;
}

void FramePool::release() {
    if (m_slots != nullptr) {
        for (int i = 0; i < m_slotCount; ++i) {
            Slot& slot = m_slots[static_cast<std::size_t>(i)];
            if (slot.buffer != nullptr) {
                _aligned_free(slot.buffer);
                slot.buffer = nullptr;
            }
            slot.frame = VideoFrame{};
            slot.inUse.store(false);
        }
    }
    m_slots.reset();
    m_slotCount = 0;
    m_size = Size2i{};
    m_nextHint.store(0);
}

bool FramePool::allocateSlot(Slot& slot, int width, int height, PixelFormat format) {
    if (format == PixelFormat::Bgra32) {
        const int stride = alignedStride(width, PixelFormat::Bgra32);
        const std::size_t planeSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
        auto* buffer = static_cast<std::uint8_t*>(_aligned_malloc(planeSize, kAlignBytes));
        if (buffer == nullptr) {
            return false;
        }
        std::memset(buffer, 0, planeSize);
        slot.buffer = buffer;
        slot.frame.width = width;
        slot.frame.height = height;
        slot.frame.format = PixelFormat::Bgra32;
        slot.frame.data[0] = buffer;
        slot.frame.linesize[0] = stride;
        return true;
    }

    const int lumaStride = alignedStride(width, PixelFormat::Yuv420p);
    const int chromaWidth = (width + 1) / 2;
    const int chromaStride = alignUp(chromaWidth, kAlignBytes);
    const int chromaHeight = (height + 1) / 2;
    const std::size_t lumaSize = static_cast<std::size_t>(lumaStride) * static_cast<std::size_t>(height);
    const std::size_t chromaSize = static_cast<std::size_t>(chromaStride) * static_cast<std::size_t>(chromaHeight);
    const std::size_t totalSize = lumaSize + chromaSize * 2;
    auto* buffer = static_cast<std::uint8_t*>(_aligned_malloc(totalSize, kAlignBytes));
    if (buffer == nullptr) {
        return false;
    }
    std::memset(buffer, 0, totalSize);
    slot.buffer = buffer;
    slot.frame.width = width;
    slot.frame.height = height;
    slot.frame.format = PixelFormat::Yuv420p;
    slot.frame.data[0] = buffer;
    slot.frame.data[1] = buffer + lumaSize;
    slot.frame.data[2] = buffer + lumaSize + chromaSize;
    slot.frame.linesize[0] = lumaStride;
    slot.frame.linesize[1] = chromaStride;
    slot.frame.linesize[2] = chromaStride;
    return true;
}

VideoFrame* FramePool::acquireSlot() {
    if (m_slots == nullptr || m_slotCount <= 0) {
        return nullptr;
    }
    const int start = m_nextHint.load(std::memory_order_relaxed);
    for (int offset = 0; offset < m_slotCount; ++offset) {
        const int index = (start + offset) % m_slotCount;
        Slot& slot = m_slots[static_cast<std::size_t>(index)];
        bool expected = false;
        if (slot.inUse.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            m_nextHint.store((index + 1) % m_slotCount, std::memory_order_relaxed);
            slot.frame.poolSlotIndex = static_cast<std::uint32_t>(index);
            return &slot.frame;
        }
    }
    return nullptr;
}

void FramePool::releaseSlot(int slotIndex) {
    if (m_slots == nullptr || slotIndex < 0 || slotIndex >= m_slotCount) {
        return;
    }
    m_slots[static_cast<std::size_t>(slotIndex)].inUse.store(false, std::memory_order_release);
}

VideoFrame& FramePool::frameAt(int slotIndex) {
    return m_slots[static_cast<std::size_t>(slotIndex)].frame;
}

const VideoFrame& FramePool::frameAt(int slotIndex) const {
    return m_slots[static_cast<std::size_t>(slotIndex)].frame;
}

}  // namespace wpsrecorder::core
