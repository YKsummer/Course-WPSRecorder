// M1-S4 GUI 启动安全单测：T-SEC-002（Qt 插件路径锁定）与 T-SEC-003（Fontconfig 锁定）
// 通过子进程调用 wpsrecorder.exe --self-test-env 验证，避免在单测进程内构造 QApplication。

#include <gtest/gtest.h>
#include <windows.h>

#include <iterator>
#include <string>
#include <vector>

namespace {

std::wstring executableDirectory() {
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (length == 0) {
        return std::wstring();
    }
    const std::wstring full(path, length);
    const std::wstring::size_type slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : full.substr(0, slash);
}

// 兼容宿主（bin/tests/Release -> ../../）与 Win7 摆渡包（stage -> 同级）两种布局
std::wstring findGuiExecutable() {
    const std::wstring directory = executableDirectory();
    if (directory.empty()) {
        return std::wstring();
    }
    const std::wstring candidates[] = {
        directory + L"\\..\\..\\wpsrecorder.exe",
        directory + L"\\..\\wpsrecorder.exe",
        directory + L"\\wpsrecorder.exe",
    };
    for (const std::wstring& candidate : candidates) {
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    return std::wstring();
}

struct ChildProbeResult {
    bool launched = false;
    DWORD exitCode = 1;
    std::string output;
};

ChildProbeResult runSelfTestEnvProbe(const std::wstring& exePath) {
    ChildProbeResult result;
    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &attributes, 0)) {
        return result;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.hStdOutput = writePipe;
    startupInfo.hStdError = writePipe;
    startupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    std::wstring commandLine = L"\"" + exePath + L"\" --self-test-env";
    std::vector<wchar_t> commandBuffer(commandLine.begin(), commandLine.end());
    commandBuffer.push_back(L'\0');

    PROCESS_INFORMATION processInfo = {};
    const BOOL created = CreateProcessW(exePath.c_str(), commandBuffer.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startupInfo, &processInfo);
    CloseHandle(writePipe);
    if (!created) {
        CloseHandle(readPipe);
        return result;
    }

    char chunk[512] = {};
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, chunk, static_cast<DWORD>(sizeof(chunk)), &bytesRead, nullptr) && bytesRead > 0) {
        result.output.append(chunk, bytesRead);
    }
    CloseHandle(readPipe);

    WaitForSingleObject(processInfo.hProcess, 30000);
    GetExitCodeProcess(processInfo.hProcess, &result.exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    result.launched = true;
    return result;
}

// 作用域内临时污染环境变量，析构恢复原值（子进程通过继承获得脏环境）
class ScopedEnvironmentVariable {
public:
    ScopedEnvironmentVariable(const wchar_t* name, const wchar_t* value) : m_name(name) {
        wchar_t buffer[32767] = {};
        const DWORD length = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
        if (length > 0 && length < static_cast<DWORD>(std::size(buffer))) {
            m_hadPreviousValue = true;
            m_previousValue.assign(buffer, length);
        }
        SetEnvironmentVariableW(name, value);
    }
    ~ScopedEnvironmentVariable() {
        SetEnvironmentVariableW(m_name, m_hadPreviousValue ? m_previousValue.c_str() : nullptr);
    }
    ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
    ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

private:
    const wchar_t* m_name = nullptr;
    bool m_hadPreviousValue = false;
    std::wstring m_previousValue;
};

}  // namespace

// T-SEC-002 + T-SEC-003：脏环境变量注入下仍返回 0，且插件搜索路径死锁至安装目录 plugins/
TEST(TGuiStartup, SelfTestEnvLocksPluginPathsUnderPoisonedEnvironment) {
    const std::wstring exePath = findGuiExecutable();
    if (exePath.empty()) {
        GTEST_SKIP() << "wpsrecorder.exe 未构建，跳过 GUI 启动环境自检";
    }

    ScopedEnvironmentVariable poisonedPluginPath(L"QT_PLUGIN_PATH", L"C:\\NonExistent_Evil_QtPlugins_Path");
    ScopedEnvironmentVariable poisonedFontFile(L"FONTCONFIG_FILE", L"C:\\NonExistent_Evil_FontConfig.xml");
    ScopedEnvironmentVariable poisonedFontPath(L"FONTCONFIG_PATH", L"C:\\NonExistent_Evil_FontConfig_Dir");

    const ChildProbeResult result = runSelfTestEnvProbe(exePath);
    ASSERT_TRUE(result.launched) << "无法启动 wpsrecorder.exe --self-test-env";
    EXPECT_EQ(result.exitCode, 0u) << result.output;
    EXPECT_NE(result.output.find("\"plugin_lock_ok\":true"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("\"dll_locked\":"), std::string::npos) << result.output;
    EXPECT_NE(result.output.find("/plugins"), std::string::npos) << result.output;
}

// 干净环境下自检同样通过，避免“只在脏环境偶然成立”的假绿
TEST(TGuiStartup, SelfTestEnvPassesWithCleanEnvironment) {
    const std::wstring exePath = findGuiExecutable();
    if (exePath.empty()) {
        GTEST_SKIP() << "wpsrecorder.exe 未构建，跳过 GUI 启动环境自检";
    }
    ScopedEnvironmentVariable cleanPluginPath(L"QT_PLUGIN_PATH", nullptr);
    ScopedEnvironmentVariable cleanFontFile(L"FONTCONFIG_FILE", nullptr);
    ScopedEnvironmentVariable cleanFontPath(L"FONTCONFIG_PATH", nullptr);

    const ChildProbeResult result = runSelfTestEnvProbe(exePath);
    ASSERT_TRUE(result.launched) << "无法启动 wpsrecorder.exe --self-test-env";
    EXPECT_EQ(result.exitCode, 0u) << result.output;
    EXPECT_NE(result.output.find("\"plugin_lock_ok\":true"), std::string::npos) << result.output;
}
