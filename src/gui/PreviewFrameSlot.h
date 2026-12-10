#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

// 预览画布的纯逻辑部分（零 Qt 依赖，便于无头单测）：
// 1. 等比居中目标矩形（黑边填充）；
// 2. 录制线程 → UI 线程的单槽“丢旧保新”帧缓冲，绝不做无界排队。
namespace wpsrecorder::gui {

struct PreviewRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

inline PreviewRect computeAspectFitRect(int srcWidth, int srcHeight, int dstWidth, int dstHeight) {
    if (srcWidth <= 0 || srcHeight <= 0 || dstWidth <= 0 || dstHeight <= 0) {
        return PreviewRect{};
    }
    const double sourceRatio = static_cast<double>(srcWidth) / static_cast<double>(srcHeight);
    const double destRatio = static_cast<double>(dstWidth) / static_cast<double>(dstHeight);
    int width = dstWidth;
    int height = dstHeight;
    if (sourceRatio > destRatio) {
        height = static_cast<int>(static_cast<double>(dstWidth) / sourceRatio);
    } else {
        width = static_cast<int>(static_cast<double>(dstHeight) * sourceRatio);
    }
    if (width < 1) {
        width = 1;
    }
    if (height < 1) {
        height = 1;
    }
    return PreviewRect{(dstWidth - width) / 2, (dstHeight - height) / 2, width, height};
}

class PreviewFrameSlot {
public:
    // 录制线程调用：短锁覆盖旧帧，仅分辨率变化时重新分配
    void submit(const std::uint8_t* bgra, int width, int height, int stride) {
        if (bgra == nullptr || width <= 0 || height <= 0 || stride < width * 4) {
            return;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(width) * 4u;
        const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(height);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_bytes.size() != totalBytes) {
            m_bytes.resize(totalBytes);
        }
        for (int row = 0; row < height; ++row) {
            std::memcpy(m_bytes.data() + static_cast<std::size_t>(row) * rowBytes,
                        bgra + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride), rowBytes);
        }
        m_width = width;
        m_height = height;
        m_hasFrame = true;
    }

    // UI 线程调用：取走最新帧；输出缓冲复用，稳态零分配
    bool take(std::vector<std::uint8_t>& out, int& width, int& height) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_hasFrame) {
            return false;
        }
        out = m_bytes;
        width = m_width;
        height = m_height;
        m_hasFrame = false;
        return true;
    }

    // 预览停止时彻底归还内存
    void clearAndShrink() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bytes.clear();
        m_bytes.shrink_to_fit();
        m_width = 0;
        m_height = 0;
        m_hasFrame = false;
    }

    bool hasFrame() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_hasFrame;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::uint8_t> m_bytes;
    int m_width = 0;
    int m_height = 0;
    bool m_hasFrame = false;
};

}  // namespace wpsrecorder::gui
