#include "common/MinidumpHandler.h"

#include "common/SecureFileGuard.h"

#include <dbghelp.h>

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <vector>

namespace wpsrecorder::common {
namespace {

// dbghelp 动态解析，避免静态导入 dbghelp.lib（Windows 7 ABI 与部署体积双重约束）
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                          PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION,
                                          PMINIDUMP_CALLBACK_INFORMATION);

constexpr std::size_t kMaxRetainedDumps = 5;

void purgeOldDumps(const std::wstring& crashDir) {
    std::wstring pattern = crashDir;
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern.push_back(L'\\');
    }
    pattern.append(L"*.dmp");

    std::vector<std::pair<std::uint64_t, std::wstring>> dumps;
    WIN32_FIND_DATAW findData{};
    HANDLE findHandle = FindFirstFileW(pattern.c_str(), &findData);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const std::uint64_t stamp = (static_cast<std::uint64_t>(findData.ftLastWriteTime.dwHighDateTime) << 32) |
                                    findData.ftLastWriteTime.dwLowDateTime;
        dumps.emplace_back(stamp, crashDir + L"\\" + findData.cFileName);
    } while (FindNextFileW(findHandle, &findData) != FALSE);
    FindClose(findHandle);

    if (dumps.size() <= kMaxRetainedDumps) {
        return;
    }
    std::sort(dumps.begin(), dumps.end(),
              [](const std::pair<std::uint64_t, std::wstring>& left,
                 const std::pair<std::uint64_t, std::wstring>& right) { return left.first > right.first; });
    for (std::size_t index = kMaxRetainedDumps; index < dumps.size(); ++index) {
        DeleteFileW(dumps[index].second.c_str());
    }
}

std::size_t countDumpFiles(const std::wstring& crashDir) {
    std::error_code error;
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(crashDir, error)) {
        if (error) {
            break;
        }
        if (entry.is_regular_file(error) && entry.path().extension() == L".dmp") {
            ++count;
        }
    }
    return count;
}

}  // namespace

std::wstring MinidumpHandler::s_crashDir;

bool MinidumpHandler::install(const std::wstring& crashDir) {
    if (crashDir.empty() || SecureFileGuard::isUnsafeOrDevicePath(crashDir)) {
        return false;
    }
    s_crashDir = crashDir;
    SetUnhandledExceptionFilter(&MinidumpHandler::onUnhandledException);
    return true;
}

void MinidumpHandler::uninstall() {
    SetUnhandledExceptionFilter(nullptr);
    s_crashDir.clear();
}

bool MinidumpHandler::writeDumpForTesting(const std::wstring& crashDir) {
    if (crashDir.empty() || SecureFileGuard::isUnsafeOrDevicePath(crashDir)) {
        return false;
    }
    const std::size_t before = countDumpFiles(crashDir);
    s_crashDir = crashDir;

    EXCEPTION_RECORD exceptionRecord{};
    exceptionRecord.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    exceptionRecord.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    CONTEXT context{};
    RtlCaptureContext(&context);

    EXCEPTION_POINTERS exceptionPointers{};
    exceptionPointers.ExceptionRecord = &exceptionRecord;
    exceptionPointers.ContextRecord = &context;

    writeDump(&exceptionPointers);
    return countDumpFiles(crashDir) == before + 1;
}

LONG WINAPI MinidumpHandler::onUnhandledException(EXCEPTION_POINTERS* exceptionPointers) {
    writeDump(exceptionPointers);
    return EXCEPTION_EXECUTE_HANDLER;
}

void MinidumpHandler::writeDump(EXCEPTION_POINTERS* exceptionPointers) {
    if (s_crashDir.empty()) {
        return;
    }

    std::wstring dumpPath;
    UniqueHandle dumpFile = SecureFileGuard::createExclusiveTempFile(s_crashDir, L"crash", L".dmp", dumpPath);
    if (!dumpFile.isValid()) {
        return;
    }

    const HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (dbghelp == nullptr) {
        return;
    }
    const auto writeDumpFn =
        reinterpret_cast<MiniDumpWriteDumpFn>(reinterpret_cast<void*>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
    if (writeDumpFn != nullptr) {
        MINIDUMP_EXCEPTION_INFORMATION exceptionInfo{};
        exceptionInfo.ThreadId = GetCurrentThreadId();
        exceptionInfo.ExceptionPointers = exceptionPointers;
        exceptionInfo.ClientPointers = FALSE;
        writeDumpFn(GetCurrentProcess(), GetCurrentProcessId(), dumpFile.get(), MiniDumpNormal,
                    exceptionPointers != nullptr ? &exceptionInfo : nullptr, nullptr, nullptr);
    }
    FreeLibrary(dbghelp);

    // 先关闭句柄再清理旧转储，否则正在写入的转储文件无法被删除
    dumpFile.reset();
    purgeOldDumps(s_crashDir);
}

}  // namespace wpsrecorder::common
