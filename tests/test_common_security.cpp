// M1-S1 common 模块单元测试：跨代探测、动态绑定与纵深安全原语
// 用例编号与设计文档 v12 第 7.2.1 / 7.3 节一一对应。

#include <gtest/gtest.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/DiagnosticLogger.h"
#include "common/DynamicApiLoader.h"
#include "common/MinidumpHandler.h"
#include "common/QpcClock.h"
#include "common/SecureFileGuard.h"
#include "common/SrwImmutableSnapshot.h"
#include "common/SystemProbe.h"

namespace {

using wpsrecorder::common::DynamicApiLoader;
using wpsrecorder::common::OsVersionInfo;
using wpsrecorder::common::SystemProbe;

using QueryPerformanceFrequencyFn = BOOL(WINAPI*)(LARGE_INTEGER*);
using GetSystemTimePreciseAsFileTimeFn = VOID(WINAPI*)(LPFILETIME);

std::wstring MakeUniqueTempDir(const wchar_t* tag, DWORD* lastError) {
    *lastError = ERROR_SUCCESS;
    // 优先系统临时目录；沙箱或受限环境下若被拒绝，回退到测试可执行文件所在目录
    std::wstring baseDirs[2];
    wchar_t tempPath[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempPath) != 0 && tempPath[0] != L'\0') {
        baseDirs[0] = tempPath;
    }
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) != 0) {
        const std::wstring moduleFullPath(modulePath);
        const std::wstring::size_type slash = moduleFullPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            baseDirs[1] = moduleFullPath.substr(0, slash + 1);
        }
    }

    for (const std::wstring& base : baseDirs) {
        if (base.empty()) {
            continue;
        }
        wchar_t uniqueName[64] = {};
        swprintf_s(uniqueName, L"%s_%lu_%llu", tag, GetCurrentProcessId(),
                   static_cast<unsigned long long>(GetTickCount64()));
        std::wstring dir = base + uniqueName;
        if (CreateDirectoryW(dir.c_str(), nullptr)) {
            return dir;
        }
        *lastError = GetLastError();
    }
    return std::wstring();
}

std::wstring CurrentDirectory() {
    wchar_t buffer[MAX_PATH * 4] = {};
    const DWORD length = GetCurrentDirectoryW(static_cast<DWORD>(std::size(buffer)), buffer);
    return length == 0 ? std::wstring() : std::wstring(buffer, length);
}

}  // namespace

// T-COM-001：真实内核版本探测必须来自 ntdll!RtlGetVersion，而不是被兼容性垫片欺骗
TEST(TCom001SystemProbe, DetectsRealKernelVersionFromNtdll) {
    const OsVersionInfo info = SystemProbe::detectOsVersion();
    EXPECT_GT(info.major, 0u);
    EXPECT_GT(info.build, 0u);
    EXPECT_TRUE(info.isWin7Sp1OrGreater);
}

// T-COM-001：纯函数版本按 Build 号触发各代特性门控分支（Win7 SP1 / 1809 / 1903 / 2004 / Win11）
TEST(TCom001SystemProbe, FeatureGatesFollowBuildNumbers) {
    const OsVersionInfo win7Sp1 = SystemProbe::detectOsVersionFromRaw(6, 1, 7601, 1);
    EXPECT_TRUE(win7Sp1.isWin7Sp1OrGreater);
    EXPECT_FALSE(win7Sp1.isWin81OrGreater);
    EXPECT_FALSE(win7Sp1.isWin10_1809OrGreater);

    const OsVersionInfo win81 = SystemProbe::detectOsVersionFromRaw(6, 3, 9600, 0);
    EXPECT_TRUE(win81.isWin7Sp1OrGreater);
    EXPECT_TRUE(win81.isWin81OrGreater);
    EXPECT_FALSE(win81.isWin10_1809OrGreater);

    const OsVersionInfo win10_1809 = SystemProbe::detectOsVersionFromRaw(10, 0, 17763, 0);
    EXPECT_TRUE(win10_1809.isWin10_1809OrGreater);
    EXPECT_FALSE(win10_1809.isWin10_1903OrGreater);

    const OsVersionInfo win10_1903 = SystemProbe::detectOsVersionFromRaw(10, 0, 18362, 0);
    EXPECT_TRUE(win10_1903.isWin10_1903OrGreater);
    EXPECT_FALSE(win10_1903.isWin10_2004OrGreater);

    const OsVersionInfo win10_2004 = SystemProbe::detectOsVersionFromRaw(10, 0, 19041, 0);
    EXPECT_TRUE(win10_2004.isWin10_2004OrGreater);
    EXPECT_FALSE(win10_2004.isWin11OrGreater);

    const OsVersionInfo win11 = SystemProbe::detectOsVersionFromRaw(10, 0, 22000, 0);
    EXPECT_TRUE(win11.isWin11OrGreater);
}

// T-COM-002：动态解析系统函数指针成功、未知符号静默返回 nullptr，且高版本 API 仅在真实支持的
// 系统上解析成功（Win7 SP1 下必须为空指针且不崩溃）
TEST(TCom002DynamicApiLoader, ResolvesSystemProcedureAndRejectsUnknown) {
    const auto qpcFrequency =
        DynamicApiLoader::resolve<QueryPerformanceFrequencyFn>(L"kernel32.dll", "QueryPerformanceFrequency");
    ASSERT_NE(qpcFrequency, nullptr);
    LARGE_INTEGER frequency{};
    EXPECT_NE(qpcFrequency(&frequency), FALSE);
    EXPECT_GT(frequency.QuadPart, 0);

    const auto missing = DynamicApiLoader::resolve<QueryPerformanceFrequencyFn>(L"kernel32.dll", "NoSuchProcedureXyz");
    EXPECT_EQ(missing, nullptr);

    const auto preciseTime =
        DynamicApiLoader::resolve<GetSystemTimePreciseAsFileTimeFn>(L"kernel32.dll", "GetSystemTimePreciseAsFileTime");
    const OsVersionInfo info = SystemProbe::detectOsVersion();
    if (info.isWin81OrGreater) {
        EXPECT_NE(preciseTime, nullptr);
    } else {
        EXPECT_EQ(preciseTime, nullptr);
    }
}

// T-SEC-001：锁定 DLL 搜索目录后，当前工作目录下的同名 DLL 不得被加载；
// 未打 KB2533623 的纯净 Win7 SP1 缺失 SetDefaultDllDirectories 时，按设计返回 false 且不崩溃
TEST(TSec001DllSearchPath, CwdDllHijackBlockedAfterLock) {
    using SetDefaultDllDirectoriesFn = BOOL(WINAPI*)(DWORD);
    const auto setDefaultDllDirectories =
        DynamicApiLoader::resolve<SetDefaultDllDirectoriesFn>(L"kernel32.dll", "SetDefaultDllDirectories");
    const OsVersionInfo info = SystemProbe::detectOsVersion();

    if (setDefaultDllDirectories == nullptr) {
        // API 不存在属预期行为：显式断言安全回退，不得以 GTEST_SKIP 掩盖
        EXPECT_FALSE(info.isWin81OrGreater) << "Win8.1+ 系统不应缺失 SetDefaultDllDirectories";
        EXPECT_FALSE(SystemProbe::lockProcessDllSearchPaths())
            << "SetDefaultDllDirectories 不可用时 lockProcessDllSearchPaths 必须返回 false";
        return;
    }

    ASSERT_TRUE(SystemProbe::lockProcessDllSearchPaths())
        << "SetDefaultDllDirectories 在当前系统可用，但锁定 DLL 搜索目录失败";

    const std::wstring originalDir = CurrentDirectory();
    ASSERT_FALSE(originalDir.empty());

    DWORD tempDirError = ERROR_SUCCESS;
    const std::wstring probeDir = MakeUniqueTempDir(L"wps_cwd_probe", &tempDirError);
    ASSERT_FALSE(probeDir.empty()) << "创建临时探针目录失败，GetLastError=" << tempDirError;

    wchar_t systemDir[MAX_PATH] = {};
    ASSERT_NE(GetSystemDirectoryW(systemDir, MAX_PATH), 0u);
    const std::wstring sourceDll = std::wstring(systemDir) + L"\\version.dll";
    const std::wstring probeDll = probeDir + L"\\wpsrecorder_cwd_probe.dll";
    ASSERT_NE(CopyFileW(sourceDll.c_str(), probeDll.c_str(), FALSE), FALSE)
        << "无法复制系统 DLL 作为 CWD 劫持测试样本";

    ASSERT_NE(SetCurrentDirectoryW(probeDir.c_str()), FALSE);
    HMODULE hijacked = LoadLibraryW(L"wpsrecorder_cwd_probe.dll");
    SetCurrentDirectoryW(originalDir.c_str());

    if (hijacked != nullptr) {
        FreeLibrary(hijacked);
    }
    EXPECT_EQ(hijacked, nullptr) << "锁定 DLL 搜索目录后仍从当前工作目录加载了 DLL";

    DeleteFileW(probeDll.c_str());
    RemoveDirectoryW(probeDir.c_str());
}

// ---------------- T-SEC-004 ~ T-SEC-009、T-SEC-017：纵深文件与路径防御 ----------------

using wpsrecorder::common::FileShareMode;
using wpsrecorder::common::SecureFileGuard;
using wpsrecorder::common::UniqueHandle;

// T-SEC-004：UNC 网络路径与 // 前置路径必须被前置黑名单拦截
TEST(TSec004UncPath, RejectsUncAndNetworkPaths) {
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"\\\\192.168.1.99\\share\\out.mp4"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"//evil/a.png"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L""));
    EXPECT_FALSE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\out.mp4"));
    EXPECT_FALSE(SecureFileGuard::isUnsafeOrDevicePath(L"relative\\clip.mp4"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(std::wstring(40000, L'a')));
}

// T-SEC-005：设备命名空间与扩展路径前缀（\\.\、\\?\）必须被拒绝
TEST(TSec005DevicePath, RejectsDeviceAndExtendedPrefixes) {
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"\\\\.\\PhysicalDrive0"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume0"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"\\\\?\\C:\\out.mp4"));
}

// T-SEC-006：DOS 保留设备名（含带扩展名与大小写变体）必须被拒绝
TEST(TSec006ReservedName, RejectsDosDeviceNames) {
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"CON"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"prn"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"aux.txt"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\NUL.mp4"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\Com1.log"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"LPT9"));
    EXPECT_TRUE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\nul .mp4"));
    EXPECT_FALSE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\console.txt"));
    EXPECT_FALSE(SecureFileGuard::isUnsafeOrDevicePath(L"C:\\Temp\\nulled.mp4"));
}

// T-SEC-007：NTFS 硬链接覆盖防御——多链接文件必须被 nNumberOfLinks==1 断言拒绝
TEST(TSec007HardLink, RejectsFileWithMultipleHardLinks) {
    DWORD dirError = ERROR_SUCCESS;
    const std::wstring dir = MakeUniqueTempDir(L"wps_hardlink", &dirError);
    ASSERT_FALSE(dir.empty()) << "创建测试目录失败，GetLastError=" << dirError;

    std::wstring payloadPath;
    UniqueHandle payload = SecureFileGuard::createExclusiveTempFile(dir, L"payload", L".bin", payloadPath);
    ASSERT_TRUE(payload.isValid());
    EXPECT_FALSE(SecureFileGuard::isUnsafeOrDevicePath(payloadPath));

    // 单链接时校验通过（写入句柄仍打开，显式允许并发写以隔离共享模式断言）
    EXPECT_TRUE(SecureFileGuard::openValidatedLocalFile(payloadPath, 4096, FileShareMode::AllowConcurrentWriter)
                    .isValid());

    const std::wstring hardLinkPath = dir + L"\\hardlink.bin";
    ASSERT_NE(CreateHardLinkW(hardLinkPath.c_str(), payloadPath.c_str(), nullptr), FALSE)
        << "创建 NTFS 硬链接失败，GetLastError=" << GetLastError();

    EXPECT_FALSE(SecureFileGuard::openValidatedLocalFile(hardLinkPath, 4096, FileShareMode::AllowConcurrentWriter)
                     .isValid());
    EXPECT_FALSE(SecureFileGuard::openValidatedLocalFile(payloadPath, 4096, FileShareMode::AllowConcurrentWriter)
                     .isValid());

    payload.reset();
    // 关闭写句柄后，默认 ReadOnlyStrict 模式仍必须因硬链接计数被拒
    EXPECT_FALSE(SecureFileGuard::openValidatedLocalFile(payloadPath, 4096).isValid());

    DeleteFileW(hardLinkPath.c_str());
    DeleteFileW(payloadPath.c_str());
    RemoveDirectoryW(dir.c_str());
}

// T-SEC-007 扩展：默认 FILE_SHARE_READ 拒绝与写入方并存，显式 AllowConcurrentWriter 才放行
TEST(TSecShareModeStrict, RejectsConcurrentWriterUnlessExplicitlyAllowed) {
    DWORD dirError = ERROR_SUCCESS;
    const std::wstring dir = MakeUniqueTempDir(L"wps_sharemode", &dirError);
    ASSERT_FALSE(dir.empty()) << "创建测试目录失败，GetLastError=" << dirError;

    std::wstring filePath;
    UniqueHandle writer = SecureFileGuard::createExclusiveTempFile(dir, L"locked", L".bin", filePath);
    ASSERT_TRUE(writer.isValid());

    EXPECT_FALSE(SecureFileGuard::openValidatedLocalFile(filePath, 4096).isValid())
        << "默认 ReadOnlyStrict 模式不应允许与写句柄并存";
    EXPECT_TRUE(SecureFileGuard::openValidatedLocalFile(filePath, 4096, FileShareMode::AllowConcurrentWriter).isValid())
        << "显式 AllowConcurrentWriter 应允许打开正被写入的文件";

    writer.reset();
    EXPECT_TRUE(SecureFileGuard::openValidatedLocalFile(filePath, 4096).isValid())
        << "写句柄关闭后默认严格模式应恢复可用";

    DeleteFileW(filePath.c_str());
    RemoveDirectoryW(dir.c_str());
}

// T-SEC-008：重解析点（符号链接）不得被内核跟随，句柄校验不得读出目标敏感内容
TEST(TSec008ReparsePoint, SymlinkDoesNotTraverseToTarget) {
    DWORD dirError = ERROR_SUCCESS;
    const std::wstring dir = MakeUniqueTempDir(L"wps_reparse", &dirError);
    ASSERT_FALSE(dir.empty()) << "创建测试目录失败，GetLastError=" << dirError;

    const std::wstring victimPath = dir + L"\\victim.txt";
    {
        UniqueHandle victim(CreateFileW(victimPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr));
        ASSERT_TRUE(victim.isValid());
        const char secret[] = "SECRET-PAYLOAD";
        DWORD written = 0;
        ASSERT_NE(WriteFile(victim.get(), secret, sizeof(secret) - 1, &written, nullptr), FALSE);
    }

    const std::wstring linkPath = dir + L"\\link.txt";
    if (CreateSymbolicLinkW(linkPath.c_str(), victimPath.c_str(), 0) == FALSE) {
        const DWORD linkError = GetLastError();
        DeleteFileW(victimPath.c_str());
        RemoveDirectoryW(dir.c_str());
        GTEST_SKIP() << "当前环境缺少创建符号链接权限，GetLastError=" << linkError;
    }

    UniqueHandle link = SecureFileGuard::openValidatedLocalFile(linkPath, 4096);
    if (link.isValid()) {
        char buffer[64] = {};
        DWORD read = 0;
        ReadFile(link.get(), buffer, sizeof(buffer), &read, nullptr);
        EXPECT_EQ(std::string(buffer, read).find("SECRET-PAYLOAD"), std::string::npos)
            << "句柄校验跟随了符号链接并读出目标文件内容";
    }

    link.reset();
    DeleteFileW(linkPath.c_str());
    DeleteFileW(victimPath.c_str());
    RemoveDirectoryW(dir.c_str());
}

// ---------------- T-COM-003、T-COM-004：高精度时钟与无锁不可变快照 ----------------

using wpsrecorder::common::QpcClock;
using wpsrecorder::common::SrwImmutableSnapshot;

// T-COM-003：暂停期间计时严格冻结，恢复后无缝累加，且 pause/resume 幂等
TEST(TCom003QpcClock, PauseExcludesPausedInterval) {
    QpcClock clock;
    clock.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    clock.pause();
    const std::int64_t pausedAt = clock.elapsedMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_NEAR(static_cast<double>(clock.elapsedMs()), static_cast<double>(pausedAt), 2.0)
        << "暂停期间计时未冻结";

    clock.pause();  // 幂等：重复暂停不得改变计时
    clock.resume();
    clock.resume();  // 幂等：重复恢复不得重复累加
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const std::int64_t total = clock.elapsedMs();
    EXPECT_GE(total, 420) << "暂停区间未被正确剔除或计时偏短";
    EXPECT_LE(total, 560) << "暂停区间被计入，计时偏长";

    clock.reset();
    EXPECT_EQ(clock.elapsedMs(), 0);
    EXPECT_EQ(clock.state(), QpcClock::State::Stopped);
}

// T-COM-004：写线程高频替换不可变快照、4 读线程并发遍历，零数据竞争且单次交接远低于帧预算
TEST(TCom004SrwSnapshot, ConcurrentReadersSeeConsistentSnapshots) {
    SrwImmutableSnapshot<std::vector<int>> snapshot;
    constexpr int kIterations = 10000;

    std::atomic<bool> stop{false};
    std::atomic<int> inconsistentReads{0};
    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int readerIndex = 0; readerIndex < 4; ++readerIndex) {
        readers.emplace_back([&snapshot, &stop, &inconsistentReads]() {
            while (!stop.load(std::memory_order_acquire)) {
                const std::shared_ptr<const std::vector<int>> current = snapshot.loadShared();
                if (!current) {
                    continue;
                }
                if (current->size() != 3 || current->front() != current->back()) {
                    inconsistentReads.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    const auto startTime = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < kIterations; ++iteration) {
        snapshot.store(std::make_shared<const std::vector<int>>(3, iteration));
    }
    const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - startTime)
                               .count();

    stop.store(true, std::memory_order_release);
    for (std::thread& reader : readers) {
        reader.join();
    }

    EXPECT_EQ(inconsistentReads.load(), 0) << "读到撕裂快照（存在数据竞争）";
    const std::shared_ptr<const std::vector<int>> latest = snapshot.loadShared();
    ASSERT_NE(latest, nullptr);
    EXPECT_EQ((*latest)[0], kIterations - 1);

    // 宿主机（≥4 逻辑核）用严格阈值 5µs；虚拟机/低核数环境放宽到 20µs，
    // 仍远低于 60fps 帧预算（16.6ms），可继续证明“交接开销不影响渲染节奏”
    const double budgetUs = std::thread::hardware_concurrency() >= 4 ? 5.0 : 20.0;
    const double averageStoreUs = static_cast<double>(elapsedUs) / kIterations;
    EXPECT_LT(averageStoreUs, budgetUs)
        << "单次快照交接平均耗时 " << averageStoreUs << " us，超出预算 " << budgetUs << " us";
}

// T-SEC-009：Junction 父目录规范化——指向系统目录的目录联接必须在创建文件前被拦截
TEST(TSec009JunctionParent, RejectsJunctionIntoSystemDirectory) {
    wchar_t windowsDir[MAX_PATH] = {};
    ASSERT_NE(GetWindowsDirectoryW(windowsDir, MAX_PATH), 0u);

    DWORD dirError = ERROR_SUCCESS;
    const std::wstring baseDir = MakeUniqueTempDir(L"wps_junction", &dirError);
    ASSERT_FALSE(baseDir.empty()) << "创建测试目录失败，GetLastError=" << dirError;

    const std::wstring junctionPath = baseDir + L"\\link_sys";
    const std::wstring command = L"cmd.exe /c mklink /J \"" + junctionPath + L"\" \"" + std::wstring(windowsDir) + L"\"";
    if (_wsystem(command.c_str()) != 0) {
        RemoveDirectoryW(baseDir.c_str());
        GTEST_SKIP() << "当前环境无法创建目录 Junction";
    }

    EXPECT_FALSE(SecureFileGuard::validateOutputParentDirectory(junctionPath + L"\\pwn.mp4"));
    EXPECT_TRUE(SecureFileGuard::validateOutputParentDirectory(baseDir + L"\\ok.mp4"));
    EXPECT_FALSE(SecureFileGuard::validateOutputParentDirectory(L"C:\\Windows\\pwn.mp4"));

    RemoveDirectoryW(junctionPath.c_str());
    RemoveDirectoryW(baseDir.c_str());
}

// T-SEC-017：命令行参数转义必须防止尾随反斜杠吞并结束引号（MSVC _wargv 解析规则）
TEST(TSec017CommandLineEscape, EscapesTrailingBackslashAndQuotes) {
    EXPECT_EQ(SecureFileGuard::escapeWindowsCommandLineArg(L"C:\\Users\\Test\\dir\\"),
              L"\"C:\\Users\\Test\\dir\\\\\"");
    EXPECT_EQ(SecureFileGuard::escapeWindowsCommandLineArg(L"plain"), L"plain");
    EXPECT_EQ(SecureFileGuard::escapeWindowsCommandLineArg(L"C:\\Program Files\\a.txt"),
              L"\"C:\\Program Files\\a.txt\"");
    EXPECT_EQ(SecureFileGuard::escapeWindowsCommandLineArg(L"say \"hi\""), L"\"say \\\"hi\\\"\"");
    EXPECT_EQ(SecureFileGuard::escapeWindowsCommandLineArg(L""), L"\"\"");
}

// ---------------- T-COM-005、T-COM-006：异步诊断日志与崩溃转储 ----------------

using wpsrecorder::common::DiagnosticLogger;
using wpsrecorder::common::MinidumpHandler;

// T-COM-005：16 线程并发写入 100000 条日志，刷盘后行数必须严格相等（零丢失）
TEST(TCom005DiagnosticLogger, SixteenThreadsWriteWithoutLoss) {
    DWORD dirError = ERROR_SUCCESS;
    const std::wstring logDir = MakeUniqueTempDir(L"wps_logger", &dirError);
    ASSERT_FALSE(logDir.empty()) << "创建日志目录失败，GetLastError=" << dirError;

    DiagnosticLogger& logger = DiagnosticLogger::instance();
    ASSERT_TRUE(logger.start(logDir)) << "DiagnosticLogger 启动失败";

    constexpr int kThreadCount = 16;
    constexpr int kLogsPerThread = 6250;
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);
    for (int threadIndex = 0; threadIndex < kThreadCount; ++threadIndex) {
        workers.emplace_back([&logger, threadIndex]() {
            for (int logIndex = 0; logIndex < kLogsPerThread; ++logIndex) {
                logger.logf(DiagnosticLogger::Level::Info, "worker=%d seq=%d", threadIndex, logIndex);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
    logger.flushAndShutdown();

    const std::wstring logPath = logger.logFilePath();
    ASSERT_FALSE(logPath.empty()) << "日志文件路径为空";

    std::ifstream stream(logPath, std::ios::binary);
    ASSERT_TRUE(stream.is_open()) << "无法打开日志文件校验行数";
    std::size_t lineCount = 0;
    std::string line;
    while (std::getline(stream, line)) {
        ++lineCount;
    }
    stream.close();

    EXPECT_EQ(lineCount, static_cast<std::size_t>(kThreadCount * kLogsPerThread))
        << "并发日志存在丢失或重复";

    DeleteFileW(logPath.c_str());
    RemoveDirectoryW(logDir.c_str());
}

// T-COM-006（子进程侧）：安装崩溃过滤器后触发 SEH，必须生成非空 .dmp 转储
TEST(TCom006Minidump, ChildWritesDumpOnCrash) {
    wchar_t dumpDir[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"WPSRECORDER_TEST_DUMP_DIR", dumpDir, MAX_PATH) == 0) {
        GTEST_SKIP() << "仅在受控子进程模式下运行";
    }
    ASSERT_TRUE(MinidumpHandler::install(dumpDir)) << "注册 SetUnhandledExceptionFilter 失败";

    // 用 RaiseException 制造不可继续的 SEH 访问冲突，确保编译器无法优化掉该崩溃
    RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    FAIL() << "崩溃子进程不应执行到此处";
}

// 探测当前环境是否真正支持删除文件：部分沙箱会把删除操作重定向到回收站并返回成功，
// 但文件仍留在原目录，此时保留策略无法验证，用例应显式跳过而非伪造通过。
bool IsFileDeletionSupported(const std::wstring& dir) {
    const std::wstring probePath = dir + L"\\delete_probe.tmp";
    HANDLE probe = CreateFileW(probePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(probe);
    if (DeleteFileW(probePath.c_str()) == FALSE) {
        return false;
    }
    return GetFileAttributesW(probePath.c_str()) == INVALID_FILE_ATTRIBUTES;
}

// T-COM-006（确定性校验）：走与崩溃回调一致的转储写入路径，并验证仅保留最近 5 份
TEST(TCom006Minidump, WritesDumpFileAndRetainsLatestFive) {
    DWORD dirError = ERROR_SUCCESS;
    const std::wstring crashDir = MakeUniqueTempDir(L"wps_dump", &dirError);
    ASSERT_FALSE(crashDir.empty()) << "创建转储目录失败，GetLastError=" << dirError;

    ASSERT_TRUE(MinidumpHandler::install(crashDir));
    for (int index = 0; index < 5; ++index) {
        ASSERT_TRUE(MinidumpHandler::writeDumpForTesting(crashDir)) << "第 " << index + 1 << " 次转储写入失败";
    }

    const std::wstring pattern = crashDir + L"\\*.dmp";
    WIN32_FIND_DATAW findData{};
    HANDLE findHandle = FindFirstFileW(pattern.c_str(), &findData);
    ASSERT_NE(findHandle, INVALID_HANDLE_VALUE) << "未生成 .dmp 崩溃转储";

    std::size_t dumpCount = 0;
    std::wstring firstDumpPath;
    do {
        if (dumpCount == 0) {
            firstDumpPath = crashDir + L"\\" + findData.cFileName;
        }
        ++dumpCount;
    } while (FindNextFileW(findHandle, &findData) != FALSE);
    FindClose(findHandle);
    EXPECT_GE(dumpCount, 1u) << "未生成任何转储文件";

    std::ifstream dumpStream(firstDumpPath, std::ios::binary);
    ASSERT_TRUE(dumpStream.is_open());
    char magic[4] = {};
    dumpStream.read(magic, sizeof(magic));
    dumpStream.close();
    EXPECT_EQ(std::string(magic, sizeof(magic)), std::string("MDMP")) << "转储文件缺少 MiniDump 魔数";

    if (!IsFileDeletionSupported(crashDir)) {
        MinidumpHandler::uninstall();
        GTEST_SKIP() << "当前环境禁止删除文件，无法验证「仅保留最近 5 份」清理策略；"
                        "转储写入与 MiniDump 魔数校验已通过";
    }

    // 触发清理策略：第 6、7 次写入后应仅保留最近 5 份
    MinidumpHandler::writeDumpForTesting(crashDir);
    MinidumpHandler::writeDumpForTesting(crashDir);
    MinidumpHandler::uninstall();

    WIN32_FIND_DATAW remaining{};
    HANDLE remainingHandle = FindFirstFileW(pattern.c_str(), &remaining);
    ASSERT_NE(remainingHandle, INVALID_HANDLE_VALUE);
    std::size_t remainingCount = 0;
    do {
        if ((remaining.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ++remainingCount;
            const std::wstring dumpPath = crashDir + L"\\" + remaining.cFileName;
            DeleteFileW(dumpPath.c_str());
        }
    } while (FindNextFileW(remainingHandle, &remaining) != FALSE);
    FindClose(remainingHandle);
    EXPECT_EQ(remainingCount, 5u) << "转储保留策略未生效（应仅保留最近 5 份）";
    RemoveDirectoryW(crashDir.c_str());
}

// T-COM-006（受控子进程侧）：仅在显式开启 WPSRECORDER_ENABLE_CRASH_CHILD_TEST=1 时执行真实 SEH 崩溃
TEST(TCom006Minidump, SpawnedChildProducesDumpFile) {
    char enabled[8] = {};
    if (GetEnvironmentVariableA("WPSRECORDER_ENABLE_CRASH_CHILD_TEST", enabled, sizeof(enabled)) == 0 ||
        std::string(enabled) != "1") {
        GTEST_SKIP() << "真实崩溃子进程校验默认关闭（沙箱会拦截降级进程崩溃）；"
                        "需以 WPSRECORDER_ENABLE_CRASH_CHILD_TEST=1 显式开启";
    }

    DWORD dirError = ERROR_SUCCESS;
    const std::wstring crashDir = MakeUniqueTempDir(L"wps_dump", &dirError);
    ASSERT_FALSE(crashDir.empty()) << "创建转储目录失败，GetLastError=" << dirError;

    wchar_t exePath[MAX_PATH] = {};
    ASSERT_NE(GetModuleFileNameW(nullptr, exePath, MAX_PATH), 0u);
    ASSERT_NE(SetEnvironmentVariableW(L"WPSRECORDER_TEST_DUMP_DIR", crashDir.c_str()), FALSE);

    std::wstring commandLine =
        L"\"" + std::wstring(exePath) +
        L"\" --gtest_catch_exceptions=0 --gtest_filter=TCom006Minidump.ChildWritesDumpOnCrash";
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    const BOOL started = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                                        &startupInfo, &processInfo);
    SetEnvironmentVariableW(L"WPSRECORDER_TEST_DUMP_DIR", nullptr);
    ASSERT_NE(started, FALSE) << "拉起崩溃子进程失败，GetLastError=" << GetLastError();

    WaitForSingleObject(processInfo.hProcess, 30000);
    DWORD exitCode = 0;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    EXPECT_NE(exitCode, 0u) << "子进程未按预期异常退出";

    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = crashDir + L"\\*.dmp";
    HANDLE findHandle = FindFirstFileW(pattern.c_str(), &findData);
    ASSERT_NE(findHandle, INVALID_HANDLE_VALUE) << "未生成 .dmp 崩溃转储";
    const std::wstring dumpPath = crashDir + L"\\" + findData.cFileName;
    FindClose(findHandle);

    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    ASSERT_NE(GetFileAttributesExW(dumpPath.c_str(), GetFileExInfoStandard, &attributes), FALSE);
    const std::uint64_t dumpSize =
        (static_cast<std::uint64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
    EXPECT_GT(dumpSize, 0u) << "转储文件为空";

    DeleteFileW(dumpPath.c_str());
    RemoveDirectoryW(crashDir.c_str());
}

// T-PORT-001：WPSRECORDER_DATA_DIR 显式覆盖优先，且目录会被递归创建
TEST(TPort001PortableDir, EnvOverrideWinsAndDirectoryIsCreated) {
    DWORD lastError = ERROR_SUCCESS;
    const std::wstring base = MakeUniqueTempDir(L"wps_port001", &lastError);
    ASSERT_FALSE(base.empty()) << "lastError=" << lastError;
    const std::wstring target = base + L"\\nested\\data";
    SetEnvironmentVariableW(L"WPSRECORDER_DATA_DIR", nullptr);
    ASSERT_NE(SetEnvironmentVariableW(L"WPSRECORDER_DATA_DIR", target.c_str()), FALSE);

    const std::wstring resolved =
        wpsrecorder::common::SecureFileGuard::resolveWritableDataDir(base + L"\\exe");
    SetEnvironmentVariableW(L"WPSRECORDER_DATA_DIR", nullptr);

    EXPECT_EQ(resolved, target);
    EXPECT_NE(GetFileAttributesW(target.c_str()), INVALID_FILE_ATTRIBUTES)
        << "覆盖目录必须被递归创建";

    RemoveDirectoryW((base + L"\\nested\\data").c_str());
    RemoveDirectoryW((base + L"\\nested").c_str());
    RemoveDirectoryW(base.c_str());
}

// T-PORT-002：<exe_dir>\\data 无法创建时自动回退到用户可写目录，绝不返回不可写路径
TEST(TPort002PortableDir, FallsBackWhenPortableDirCannotBeCreated) {
    DWORD lastError = ERROR_SUCCESS;
    const std::wstring base = MakeUniqueTempDir(L"wps_port002", &lastError);
    ASSERT_FALSE(base.empty()) << "lastError=" << lastError;
    const std::wstring exeDir = base + L"\\exe";
    ASSERT_NE(CreateDirectoryW(exeDir.c_str(), nullptr), FALSE);

    // 用同名普通文件占住 data 路径，模拟安装目录只读/被占用
    const std::wstring blocker = exeDir + L"\\data";
    HANDLE guard = CreateFileW(blocker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(guard, INVALID_HANDLE_VALUE);
    CloseHandle(guard);

    SetEnvironmentVariableW(L"WPSRECORDER_DATA_DIR", nullptr);
    // 隔离 LOCALAPPDATA 到临时目录，使回退路径可预测且不污染真实用户目录
    wchar_t previousLocalAppData[MAX_PATH * 2] = {};
    const DWORD previousLength = GetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData,
                                                         static_cast<DWORD>(std::size(previousLocalAppData)));
    const std::wstring fakeLocalAppData = base + L"\\localappdata";
    ASSERT_NE(CreateDirectoryW(fakeLocalAppData.c_str(), nullptr), FALSE);
    ASSERT_NE(SetEnvironmentVariableW(L"LOCALAPPDATA", fakeLocalAppData.c_str()), FALSE);

    const std::wstring resolved = wpsrecorder::common::SecureFileGuard::resolveWritableDataDir(exeDir);

    if (previousLength > 0 && previousLength < static_cast<DWORD>(std::size(previousLocalAppData))) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previousLocalAppData);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    }

    const std::wstring expectedFallback = fakeLocalAppData + L"\\WPSRecorder\\WPSRecorder_User";
    EXPECT_EQ(resolved, expectedFallback) << "首选目录不可写时必须回退到 LOCALAPPDATA\\\\WPSRecorder_User";
    EXPECT_NE(resolved, blocker);

    // 回退目录必须真实可写（创建并删除探针文件）
    const std::wstring probe = resolved + L"\\port002_probe.tmp";
    guard = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(guard, INVALID_HANDLE_VALUE) << "回退目录不可写";
    if (guard != INVALID_HANDLE_VALUE) {
        CloseHandle(guard);
        DeleteFileW(probe.c_str());
    }

    DeleteFileW(blocker.c_str());
    RemoveDirectoryW((expectedFallback).c_str());
    RemoveDirectoryW((fakeLocalAppData + L"\\WPSRecorder").c_str());
    RemoveDirectoryW(fakeLocalAppData.c_str());
    RemoveDirectoryW(exeDir.c_str());
    RemoveDirectoryW(base.c_str());
}
