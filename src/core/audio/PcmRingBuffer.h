#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace wpsrecorder::core {

// 固定容量单生产者-单消费者（SPSC）浮点 PCM 环形缓冲（M2-S1）。
// 采集线程只推进写指针，混音/编码线程只推进读指针；容量向上取整到 2 的幂，用位掩码取模。
// 写入满时截断本次写入（不覆盖未读数据），读取不足时由 readOrPadSilence 自动补 0.0f 静音，
// 保证消费端每次拿到的样本数严格恒定（AAC 1024 帧栅格与音画同步的前提）。
class PcmRingBuffer {
public:
    explicit PcmRingBuffer(std::size_t capacityFloats = 262144) {
        std::size_t capacity = 1024;
        while (capacity < capacityFloats) {
            capacity <<= 1;
        }
        m_buffer.assign(capacity, 0.0f);
        m_mask = capacity - 1;
    }

    PcmRingBuffer(const PcmRingBuffer&) = delete;
    PcmRingBuffer& operator=(const PcmRingBuffer&) = delete;

    // 仅允许消费者线程调用：丢弃尚未读取的数据（暂停/恢复时清旧音），不触碰写指针
    void discardPending() {
        const std::size_t write = m_writePos.load(std::memory_order_acquire);
        m_readPos.store(write, std::memory_order_release);
    }

    // 仅允许消费者线程调用：从最旧数据丢弃 count 个样本（高水位防积压），保留最新数据
    void discardFront(std::size_t count) {
        const std::size_t available = availableRead();
        const std::size_t toDrop = std::min(count, available);
        if (toDrop == 0) {
            return;
        }
        const std::size_t read = m_readPos.load(std::memory_order_relaxed);
        m_readPos.store(read + toDrop, std::memory_order_release);
    }

    // 仅允许消费者线程调用：丢弃更早的旧样本，保留最新 keepFloats 个样本作为防抖垫层
    void keepLatest(std::size_t keepFloats) {
        const std::size_t available = availableRead();
        if (available > keepFloats) {
            discardFront(available - keepFloats);
        }
    }

    std::size_t availableRead() const {
        const std::size_t write = m_writePos.load(std::memory_order_acquire);
        const std::size_t read = m_readPos.load(std::memory_order_relaxed);
        return write - read;
    }

    std::size_t availableWrite() const { return m_buffer.size() - availableRead(); }

    std::size_t capacity() const { return m_buffer.size(); }

    // 生产者（采集线程）调用：写入 count 个 float 样本，返回实际写入数量
    std::size_t write(const float* data, std::size_t count) {
        if (data == nullptr || count == 0) {
            return 0;
        }
        const std::size_t toWrite = std::min(count, availableWrite());
        if (toWrite == 0) {
            return 0;
        }
        const std::size_t write = m_writePos.load(std::memory_order_relaxed);
        const std::size_t offset = write & m_mask;
        const std::size_t firstPart = std::min(toWrite, m_buffer.size() - offset);
        std::memcpy(m_buffer.data() + offset, data, firstPart * sizeof(float));
        if (toWrite > firstPart) {
            std::memcpy(m_buffer.data(), data + firstPart, (toWrite - firstPart) * sizeof(float));
        }
        m_writePos.store(write + toWrite, std::memory_order_release);
        return toWrite;
    }

    // 生产者（采集线程）调用：写入 count 个 0.0f 静音样本（WASAPI SILENT 包保活水位）
    std::size_t writeSilence(std::size_t count) {
        if (count == 0) {
            return 0;
        }
        const std::size_t toWrite = std::min(count, availableWrite());
        if (toWrite == 0) {
            return 0;
        }
        const std::size_t write = m_writePos.load(std::memory_order_relaxed);
        const std::size_t offset = write & m_mask;
        const std::size_t firstPart = std::min(toWrite, m_buffer.size() - offset);
        std::memset(m_buffer.data() + offset, 0, firstPart * sizeof(float));
        if (toWrite > firstPart) {
            std::memset(m_buffer.data(), 0, (toWrite - firstPart) * sizeof(float));
        }
        m_writePos.store(write + toWrite, std::memory_order_release);
        return toWrite;
    }

    // 消费者（混音/编码线程）调用：读取 count 个样本，不足部分补 0.0f 静音
    std::size_t readOrPadSilence(float* out, std::size_t count) {
        if (out == nullptr || count == 0) {
            return 0;
        }
        const std::size_t available = availableRead();
        const std::size_t toRead = std::min(count, available);
        if (toRead > 0) {
            const std::size_t read = m_readPos.load(std::memory_order_relaxed);
            const std::size_t offset = read & m_mask;
            const std::size_t firstPart = std::min(toRead, m_buffer.size() - offset);
            std::memcpy(out, m_buffer.data() + offset, firstPart * sizeof(float));
            if (toRead > firstPart) {
                std::memcpy(out + firstPart, m_buffer.data(), (toRead - firstPart) * sizeof(float));
            }
            m_readPos.store(read + toRead, std::memory_order_release);
        }
        if (toRead < count) {
            std::memset(out + toRead, 0, (count - toRead) * sizeof(float));
        }
        return toRead;
    }

private:
    std::vector<float> m_buffer;
    std::size_t m_mask = 0;
    std::atomic<std::size_t> m_readPos{0};
    std::atomic<std::size_t> m_writePos{0};
};

}  // namespace wpsrecorder::core
