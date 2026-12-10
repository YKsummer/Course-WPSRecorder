#include "common/IpcFraming.h"

#include <cstring>

namespace wpsrecorder::common {

bool IpcFraming::encodeFrameHeader(std::uint32_t length, std::uint8_t outHeader[4]) {
    if (outHeader == nullptr || length == 0 || length > kMaxFrameBytes) {
        return false;
    }
    outHeader[0] = static_cast<std::uint8_t>((length >> 24) & 0xFFu);
    outHeader[1] = static_cast<std::uint8_t>((length >> 16) & 0xFFu);
    outHeader[2] = static_cast<std::uint8_t>((length >> 8) & 0xFFu);
    outHeader[3] = static_cast<std::uint8_t>(length & 0xFFu);
    return true;
}

bool IpcFraming::parseFrameLength(const std::uint8_t header[4], std::uint32_t& length) {
    if (header == nullptr) {
        return false;
    }
    const std::uint32_t parsed = (static_cast<std::uint32_t>(header[0]) << 24) |
                                 (static_cast<std::uint32_t>(header[1]) << 16) |
                                 (static_cast<std::uint32_t>(header[2]) << 8) |
                                 static_cast<std::uint32_t>(header[3]);
    // 先做上限判断，严禁据此直接分配内存
    if (parsed == 0 || parsed > kMaxFrameBytes) {
        return false;
    }
    length = parsed;
    return true;
}

bool IpcFraming::writeAll(HANDLE pipe, const void* data, std::size_t size) {
    const auto* cursor = static_cast<const std::uint8_t*>(data);
    std::size_t written = 0;
    while (written < size) {
        DWORD chunk = 0;
        const DWORD request = static_cast<DWORD>(size - written);
        if (!WriteFile(pipe, cursor + written, request, &chunk, nullptr) || chunk == 0) {
            return false;
        }
        written += chunk;
    }
    return true;
}

bool IpcFraming::readAll(HANDLE pipe, void* data, std::size_t size) {
    auto* cursor = static_cast<std::uint8_t*>(data);
    std::size_t received = 0;
    while (received < size) {
        DWORD chunk = 0;
        const DWORD request = static_cast<DWORD>(size - received);
        if (!ReadFile(pipe, cursor + received, request, &chunk, nullptr) || chunk == 0) {
            return false;
        }
        received += chunk;
    }
    return true;
}

bool IpcFraming::writeFrame(HANDLE pipe, const std::string& payloadUtf8) {
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE || payloadUtf8.empty() ||
        payloadUtf8.size() > kMaxFrameBytes) {
        return false;
    }
    std::uint8_t header[4] = {};
    if (!encodeFrameHeader(static_cast<std::uint32_t>(payloadUtf8.size()), header)) {
        return false;
    }
    if (!writeAll(pipe, header, sizeof(header))) {
        return false;
    }
    return writeAll(pipe, payloadUtf8.data(), payloadUtf8.size());
}

bool IpcFraming::writeJson(HANDLE pipe, const core::CoreJson& json) {
    const std::string payload = json.stringify();
    return writeFrame(pipe, payload);
}

bool IpcFraming::readFrame(HANDLE pipe, std::string& payloadUtf8) {
    payloadUtf8.clear();
    if (pipe == nullptr || pipe == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::uint8_t header[4] = {};
    if (!readAll(pipe, header, sizeof(header))) {
        return false;
    }
    std::uint32_t length = 0;
    if (!parseFrameLength(header, length)) {
        return false;
    }
    payloadUtf8.resize(length);
    if (!readAll(pipe, payloadUtf8.data(), length)) {
        payloadUtf8.clear();
        return false;
    }
    return true;
}

bool IpcFraming::readJson(HANDLE pipe, core::CoreJson& json) {
    std::string payload;
    if (!readFrame(pipe, payload)) {
        return false;
    }
    return core::CoreJson::parse(payload, json);
}

std::vector<std::uint8_t> IpcFraming::encodeFrame(const std::string& payloadUtf8, bool& ok) {
    ok = false;
    if (payloadUtf8.empty() || payloadUtf8.size() > kMaxFrameBytes) {
        return {};
    }
    std::vector<std::uint8_t> frame(4 + payloadUtf8.size());
    if (!encodeFrameHeader(static_cast<std::uint32_t>(payloadUtf8.size()), frame.data())) {
        return {};
    }
    std::memcpy(frame.data() + 4, payloadUtf8.data(), payloadUtf8.size());
    ok = true;
    return frame;
}

}  // namespace wpsrecorder::common
