#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "common/CoreJson.h"

namespace wpsrecorder::common {

// 4 字节大端长度前缀帧协议：单帧上限 1 MB，超限在 resize 之前直接拒绝（T-SEC-016）
class IpcFraming {
public:
    static constexpr std::uint32_t kMaxFrameBytes = 1024u * 1024u;

    static bool writeFrame(HANDLE pipe, const std::string& payloadUtf8);
    static bool writeJson(HANDLE pipe, const core::CoreJson& json);
    static bool readFrame(HANDLE pipe, std::string& payloadUtf8);
    static bool readJson(HANDLE pipe, core::CoreJson& json);

    static bool encodeFrameHeader(std::uint32_t length, std::uint8_t outHeader[4]);
    static bool parseFrameLength(const std::uint8_t header[4], std::uint32_t& length);

    // 内存帧编码：仅用于单元测试与日志自检
    static std::vector<std::uint8_t> encodeFrame(const std::string& payloadUtf8, bool& ok);

private:
    static bool writeAll(HANDLE pipe, const void* data, std::size_t size);
    static bool readAll(HANDLE pipe, void* data, std::size_t size);
};

}  // namespace wpsrecorder::common
