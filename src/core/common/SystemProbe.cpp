#include "common/SystemProbe.h"

#include <windows.h>

namespace wpsrecorder::common {
namespace {

// RtlGetVersion 所需的 RTL_OSVERSIONINFOEXW 等价结构（SDK 头文件默认不导出该类型）
struct RtlOsVersionInfoExW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
    USHORT wServicePackMajor;
    USHORT wServicePackMinor;
    USHORT wSuiteMask;
    BYTE wProductType;
    BYTE wReserved;
};

using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoExW*);
using SetDefaultDllDirectoriesFn = BOOL(WINAPI*)(DWORD);

// LOAD_LIBRARY_SEARCH_DEFAULT_DIRS：仅搜索应用程序目录、System32 与已添加的搜索目录
constexpr DWORD kLoadLibrarySearchDefaultDirs = 0x00001000;

template <typename FnPtr>
FnPtr ResolveProc(HMODULE module, const char* procName) {
    if (module == nullptr || procName == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<FnPtr>(reinterpret_cast<void*>(GetProcAddress(module, procName)));
}

bool IsAtLeast(std::uint32_t major, std::uint32_t minor, std::uint32_t build,
               std::uint32_t requiredMajor, std::uint32_t requiredMinor, std::uint32_t requiredBuild) {
    if (major != requiredMajor) {
        return major > requiredMajor;
    }
    if (minor != requiredMinor) {
        return minor > requiredMinor;
    }
    return build >= requiredBuild;
}

}  // namespace

OsVersionInfo SystemProbe::detectOsVersionFromRaw(std::uint32_t major,
                                                  std::uint32_t minor,
                                                  std::uint32_t build,
                                                  std::uint16_t servicePackMajor) {
    OsVersionInfo info;
    info.major = major;
    info.minor = minor;
    info.build = build;
    info.servicePackMajor = servicePackMajor;

    // Windows 7 SP1 的 Build 号为 7601（RTM 为 7600）
    info.isWin7Sp1OrGreater = IsAtLeast(major, minor, build, 6, 1, 7601);
    info.isWin81OrGreater = IsAtLeast(major, minor, build, 6, 3, 9600);
    info.isWin10_1809OrGreater = IsAtLeast(major, minor, build, 10, 0, 17763);
    info.isWin10_1903OrGreater = IsAtLeast(major, minor, build, 10, 0, 18362);
    info.isWin10_2004OrGreater = IsAtLeast(major, minor, build, 10, 0, 19041);
    info.isWin11OrGreater = IsAtLeast(major, minor, build, 10, 0, 22000);
    return info;
}

OsVersionInfo SystemProbe::detectOsVersion() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto rtlGetVersion = ResolveProc<RtlGetVersionFn>(ntdll, "RtlGetVersion");
    if (rtlGetVersion == nullptr) {
        return OsVersionInfo{};
    }

    RtlOsVersionInfoExW raw{};
    raw.dwOSVersionInfoSize = sizeof(raw);
    if (rtlGetVersion(&raw) != 0) {
        return OsVersionInfo{};
    }
    return detectOsVersionFromRaw(raw.dwMajorVersion, raw.dwMinorVersion, raw.dwBuildNumber,
                                  raw.wServicePackMajor);
}

bool SystemProbe::lockProcessDllSearchPaths() {
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    const auto setDefaultDllDirectories =
        ResolveProc<SetDefaultDllDirectoriesFn>(kernel32, "SetDefaultDllDirectories");
    if (setDefaultDllDirectories == nullptr) {
        return false;
    }
    return setDefaultDllDirectories(kLoadLibrarySearchDefaultDirs) != FALSE;
}

}  // namespace wpsrecorder::common
