// T-SEC-015 对抗探针：以“不同安装目录的第三方进程”身份直连守护管道并携带正确 auth_token。
// 该探针故意跳过客户端侧四重核验，用于验证服务端必须自行拦截。

#include <windows.h>

#include <cstdio>
#include <string>

#include "common/CoreJson.h"
#include "common/IpcFraming.h"

namespace {

std::string wideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc < 3) {
        std::printf("USAGE: probe <pipe_name> <auth_token>\n");
        return 2;
    }
    HANDLE pipe = CreateFileW(argv[1], GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        std::printf("CONNECT=0 ERROR=%lu\n", GetLastError());
        return 3;
    }

    wpsrecorder::core::CoreJson request = wpsrecorder::core::CoreJson::makeObject();
    request.set("protocol_version", wpsrecorder::core::CoreJson(1));
    request.set("auth_token", wpsrecorder::core::CoreJson(wideToUtf8(argv[2])));
    request.set("command", wpsrecorder::core::CoreJson("status"));
    const bool wrote = wpsrecorder::common::IpcFraming::writeJson(pipe, request);

    wpsrecorder::core::CoreJson response;
    const bool read = wpsrecorder::common::IpcFraming::readJson(pipe, response);
    std::printf("CONNECT=1 WRITE=%d READ=%d\n", wrote ? 1 : 0, read ? 1 : 0);
    CloseHandle(pipe);
    return 0;
}
