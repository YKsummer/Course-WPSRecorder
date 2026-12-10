#pragma once

#include <windows.h>

#include <string>

namespace wpsrecorder::common {

// 用户隔离崩溃迷你转储（T-COM-006）：注册 SetUnhandledExceptionFilter，
// 崩溃时通过 SecureFileGuard 在私有目录写出随机 UUID 命名的 .dmp，仅保留最近 5 份。
class MinidumpHandler {
public:
    static bool install(const std::wstring& crashDir);
    static void uninstall();

    // 仅供单元测试：以合成异常记录走与崩溃回调完全一致的转储写入路径
    static bool writeDumpForTesting(const std::wstring& crashDir);

private:
    static LONG WINAPI onUnhandledException(EXCEPTION_POINTERS* exceptionPointers);
    static void writeDump(EXCEPTION_POINTERS* exceptionPointers);

    static std::wstring s_crashDir;
};

}  // namespace wpsrecorder::common
