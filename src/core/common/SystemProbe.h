#pragma once

#include <cstdint>
#include <string>

namespace wpsrecorder::common {

// 真实内核版本与跨代特性门控（T-COM-001）
struct OsVersionInfo {
    std::uint32_t major = 0;
    std::uint32_t minor = 0;
    std::uint32_t build = 0;
    std::uint16_t servicePackMajor = 0;
    bool isWin7Sp1OrGreater = false;
    bool isWin81OrGreater = false;
    bool isWin10_1809OrGreater = false;
    bool isWin10_1903OrGreater = false;
    bool isWin10_2004OrGreater = false;
    bool isWin11OrGreater = false;
};

class SystemProbe {
public:
    // 经 ntdll!RtlGetVersion 读取真实内核版本，绕过应用程序兼容性垫片
    static OsVersionInfo detectOsVersion();

    // 纯函数版本：供单元测试用任意 Build 号触发各代特性门控分支
    static OsVersionInfo detectOsVersionFromRaw(std::uint32_t major,
                                                std::uint32_t minor,
                                                std::uint32_t build,
                                                std::uint16_t servicePackMajor);

    // 动态解析 kernel32!SetDefaultDllDirectories 并锁定 DLL 搜索目录（T-SEC-001）；
    // 系统不支持该 API 时静默返回 false，不弹窗、不崩溃
    static bool lockProcessDllSearchPaths();

private:
    SystemProbe() = delete;
};

}  // namespace wpsrecorder::common
