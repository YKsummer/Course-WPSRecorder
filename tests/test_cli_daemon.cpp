// M1-S3 Step 2 单元测试：守护进程 + IPC 客户端四重双向核验与命令生命周期。

#include <gtest/gtest.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "DaemonServer.h"
#include "IpcClient.h"
#include "WindowTargetResolver.h"
#include "common/IpcFraming.h"
#include "common/IpcSecurity.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::cli::DaemonOptions;
using wpsrecorder::cli::DaemonServer;
using wpsrecorder::cli::IpcClient;
using wpsrecorder::common::IntegrityTier;
using wpsrecorder::common::IpcFraming;
using wpsrecorder::common::IpcSecurity;
using wpsrecorder::common::IpcSessionInfo;
using wpsrecorder::core::CoreJson;

std::wstring utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::string utf8From(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), bytes, nullptr,
                        nullptr);
    return result;
}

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

// CLI 与单测同处 src/bin 安装目录：单测在 tests/Release 下，向上一级即 tests，再上一级即 bin
std::wstring cliExecutablePath() {
    const std::wstring directory = executableDirectory();
    if (directory.empty()) {
        return std::wstring();
    }
    return directory + L"\\..\\..\\wpsrecorder_cli.exe";
}

int runCliProcess(const std::wstring& arguments, DWORD timeoutMs = 60000) {
    const std::wstring executable = cliExecutablePath();
    if (executable.empty()) {
        return -1;
    }
    std::wstring command = L"\"" + executable + L"\" " + arguments;
    std::vector<wchar_t> buffer(command.begin(), command.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process = {};
    if (::CreateProcessW(executable.c_str(), buffer.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                         nullptr, &startup, &process) == FALSE) {
        return -1;
    }
    ::WaitForSingleObject(process.hProcess, timeoutMs);
    DWORD exitCode = static_cast<DWORD>(-1);
    ::GetExitCodeProcess(process.hProcess, &exitCode);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    return static_cast<int>(exitCode);
}

std::int64_t fileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) {
        return -1;
    }
    return (static_cast<std::int64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
}

CoreJson makeRequest(const char* command) {
    CoreJson request = CoreJson::makeObject();
    request.set("command", CoreJson(command));
    return request;
}

class DaemonFixture : public ::testing::Test {
protected:
    void SetUp() override {
        m_directory = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_daemon");
        ASSERT_FALSE(m_directory.empty());
        SetEnvironmentVariableW(L"WPSRECORDER_IPC_DIR", m_directory.c_str());
    }

    void TearDown() override {
        m_server.stop();
        SetEnvironmentVariableW(L"WPSRECORDER_IPC_DIR", nullptr);
        wpsrecorder::test::removeFlatDirectory(m_directory);
    }

    bool startServer() {
        DaemonOptions options;
        options.allowLowIntegrity = true;  // 受限测试环境可能处于 Low 完整性
        return m_server.start(options);
    }

    DaemonServer m_server;
    std::wstring m_directory;
};

TEST_F(DaemonFixture, TSec014FirstPipeInstanceBlocksSquatting) {
    ASSERT_TRUE(startServer()) << m_server.lastError();
    const std::wstring pipeName = m_server.pipeName();
    ASSERT_FALSE(pipeName.empty());

    HANDLE squat = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    const DWORD error = GetLastError();
    if (squat != INVALID_HANDLE_VALUE) {
        CloseHandle(squat);
    }
    EXPECT_EQ(squat, INVALID_HANDLE_VALUE) << "同管道名必须无法二次抢注";
    EXPECT_TRUE(error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY) << "实际错误码: " << error;
}

TEST_F(DaemonFixture, TSec014ClientRejectsForgedServerPid) {
    ASSERT_TRUE(startServer()) << m_server.lastError();
    IpcSessionInfo session;
    ASSERT_TRUE(IpcClient::readActiveSession(session));

    IpcSessionInfo forged = session;
    forged.serverPid += 12345;
    ASSERT_TRUE(IpcSecurity::writeSessionMetadata(forged));

    IpcClient client;
    EXPECT_FALSE(client.connect(0));
    EXPECT_EQ(client.lastError(), "server_identity_mismatch") << "PID 不一致必须在发送 auth_token 之前拒绝";

    ASSERT_TRUE(IpcSecurity::writeSessionMetadata(session));
}

TEST_F(DaemonFixture, TSec016ServerRejectsWrongAuthToken) {
    ASSERT_TRUE(startServer()) << m_server.lastError();
    IpcSessionInfo session;
    ASSERT_TRUE(IpcClient::readActiveSession(session));

    HANDLE pipe = CreateFileW(utf8ToWide(session.pipeName).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);

    CoreJson request = makeRequest("status");
    request.set("protocol_version", CoreJson(1));
    request.set("auth_token", CoreJson(std::string(32, '0')));
    EXPECT_TRUE(IpcFraming::writeJson(pipe, request));

    CoreJson response;
    EXPECT_FALSE(IpcFraming::readJson(pipe, response)) << "错误 auth_token 必须被服务端直接断开";
    CloseHandle(pipe);

    for (int attempt = 0; attempt < 40 && m_server.lastRejectionReason().empty(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    EXPECT_EQ(m_server.lastRejectionReason(), "auth_token_or_protocol_mismatch");
}

TEST_F(DaemonFixture, TSec015ServerRejectsClientFromOtherDirectory) {
    ASSERT_TRUE(startServer()) << m_server.lastError();
    IpcSessionInfo session;
    ASSERT_TRUE(IpcClient::readActiveSession(session));

    // 兼容两种产物布局：宿主 bin/tests/Release → ../probe/Release；摆渡包 stage → ./probe/Release
    std::wstring probePath = executableDirectory() + L"\\..\\probe\\Release\\wpsrecorder_ipc_probe.exe";
    if (GetFileAttributesW(probePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        probePath = executableDirectory() + L"\\probe\\Release\\wpsrecorder_ipc_probe.exe";
    }
    if (GetFileAttributesW(probePath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        GTEST_SKIP() << "IPC 对抗探针未构建，跳过非同目录客户端拦截用例";
    }

    std::wstring commandLine = L"\"" + probePath + L"\" \"" + utf8ToWide(session.pipeName) + L"\" \"" +
                               utf8ToWide(session.authToken) + L"\"";
    std::vector<wchar_t> commandBuffer(commandLine.begin(), commandLine.end());
    commandBuffer.push_back(L'\0');

    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    ASSERT_TRUE(CreatePipe(&readPipe, &writePipe, &attributes, 0));
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startupInfo = {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.hStdOutput = writePipe;
    startupInfo.hStdError = writePipe;
    startupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION processInfo = {};
    const BOOL created = CreateProcessW(probePath.c_str(), commandBuffer.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                        nullptr, &startupInfo, &processInfo);
    CloseHandle(writePipe);
    ASSERT_TRUE(created) << "无法启动 IPC 对抗探针";
    WaitForSingleObject(processInfo.hProcess, 30000);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);

    std::string output;
    char chunk[256] = {};
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, chunk, sizeof(chunk), &bytesRead, nullptr) && bytesRead > 0) {
        output.append(chunk, bytesRead);
    }
    CloseHandle(readPipe);

    EXPECT_NE(output.find("CONNECT=1"), std::string::npos) << output;
    EXPECT_NE(output.find("READ=0"), std::string::npos)
        << "服务端必须在读取业务命令前断开非同安装目录客户端: " << output;

    for (int attempt = 0; attempt < 40 && m_server.lastRejectionReason().empty(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    EXPECT_EQ(m_server.lastRejectionReason(), "client_identity_mismatch");
}

TEST_F(DaemonFixture, TDaemonStatusStartStopShutdownLifecycle) {
    ASSERT_TRUE(startServer()) << m_server.lastError();

    IpcClient client;
    ASSERT_TRUE(client.connect(2000)) << client.lastError();

    CoreJson status;
    ASSERT_TRUE(client.request(makeRequest("status"), status));
    ASSERT_NE(status.find("state"), nullptr);
    EXPECT_EQ(status.find("state")->asString(), "idle");
    EXPECT_NE(status.find("mem_mb"), nullptr);
    EXPECT_NE(status.find("cpu_pct"), nullptr);
    EXPECT_EQ(status.find("protocol_version")->asInt64(), 1);

    const std::wstring outputPath = m_directory + L"\\daemon_lifecycle.mp4";
    CoreJson startRequest = makeRequest("start");
    startRequest.set("output", CoreJson(utf8From(outputPath)));
    startRequest.set("format", CoreJson("mp4"));
    startRequest.set("fps", CoreJson(30));
    startRequest.set("width", CoreJson(640));
    startRequest.set("height", CoreJson(360));
    startRequest.set("audio", CoreJson("tone"));
    startRequest.set("source", CoreJson("gdi"));
    CoreJson startResponse;
    ASSERT_TRUE(client.request(startRequest, startResponse))
        << "client=" << client.lastError() << " server=" << m_server.lastError()
        << " rejection=" << m_server.lastRejectionReason();
    ASSERT_TRUE(startResponse.find("ok")->asBool()) << startResponse.stringify();

    std::this_thread::sleep_for(std::chrono::milliseconds(700));

    CoreJson recordingStatus;
    ASSERT_TRUE(client.request(makeRequest("status"), recordingStatus));
    EXPECT_EQ(recordingStatus.find("state")->asString(), "recording");
    EXPECT_GT(recordingStatus.find("frames_written")->asInt64(), 0);

    CoreJson stopResponse;
    ASSERT_TRUE(client.request(makeRequest("stop"), stopResponse));
    EXPECT_TRUE(stopResponse.find("ok")->asBool());

    EXPECT_GT(fileSize(outputPath), 0);

    CoreJson shutdownResponse;
    ASSERT_TRUE(client.request(makeRequest("shutdown"), shutdownResponse));
    EXPECT_TRUE(shutdownResponse.find("ok")->asBool());

    for (int attempt = 0; attempt < 60 && m_server.isRunning(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    EXPECT_FALSE(m_server.isRunning()) << "shutdown 后守护循环必须退出";
}

TEST_F(DaemonFixture, TDaemonStartRejectsForbiddenOutputDirectory) {
    ASSERT_TRUE(startServer()) << m_server.lastError();
    IpcClient client;
    ASSERT_TRUE(client.connect(2000)) << client.lastError();

    wchar_t systemRoot[MAX_PATH] = {};
    ASSERT_GT(GetEnvironmentVariableW(L"SystemRoot", systemRoot, MAX_PATH), 0);
    CoreJson startRequest = makeRequest("start");
    startRequest.set("output", CoreJson(utf8From(std::wstring(systemRoot) + L"\\wpsrecorder_evil.mp4")));
    startRequest.set("source", CoreJson("null"));
    startRequest.set("format", CoreJson("wav"));

    CoreJson response;
    ASSERT_TRUE(client.request(startRequest, response));
    EXPECT_FALSE(response.find("ok")->asBool());
    ASSERT_NE(response.find("error"), nullptr);
    EXPECT_EQ(response.find("error")->asString(), "forbidden_output_directory");
}

TEST_F(DaemonFixture, TWindowFollowCliWindowTargetParsingAndRejection) {
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hbrBackground = CreateSolidBrush(RGB(30, 160, 220));
    windowClass.lpszClassName = L"WpsRecorderCliWindowTargetClass";
    ASSERT_NE(RegisterClassExW(&windowClass), static_cast<ATOM>(0));
    HWND target = CreateWindowExW(0, windowClass.lpszClassName, L"WpsRecorderCliWindowTarget",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, 120, 120, 360, 260, nullptr, nullptr,
                                  windowClass.hInstance, nullptr);
    ASSERT_NE(target, nullptr);
    ShowWindow(target, SW_SHOW);
    UpdateWindow(target);
    Sleep(80);

    HWND resolved = nullptr;
    std::string error;
    // 标题模糊匹配（忽略大小写）；测试窗口属于本进程，显式关闭“跳过本进程窗口”以覆盖标题分支
    EXPECT_TRUE(wpsrecorder::cli::resolveWindowTarget(L"wpsrecorderCLIwindowtarget", resolved, error, false))
        << error;
    EXPECT_EQ(resolved, target);

    // 十进制 HWND 直解析
    resolved = nullptr;
    EXPECT_TRUE(wpsrecorder::cli::resolveWindowTarget(std::to_wstring(reinterpret_cast<INT_PTR>(target)), resolved,
                                                      error));
    EXPECT_EQ(resolved, target);

    // 非法 HWND 与找不到标题必须返回明确错误码
    resolved = nullptr;
    EXPECT_FALSE(wpsrecorder::cli::resolveWindowTarget(L"0", resolved, error));
    EXPECT_EQ(error, "invalid_window_hwnd");
    EXPECT_FALSE(wpsrecorder::cli::resolveWindowTarget(L"0x7FFFFFFF", resolved, error));
    EXPECT_EQ(error, "invalid_window_hwnd");
    EXPECT_FALSE(wpsrecorder::cli::resolveWindowTarget(L"definitely-no-such-window-title-xyz", resolved, error));
    EXPECT_EQ(error, "window_not_found");

    // 守护进程 JSON 协议：window_hwnd 非法必须在启动录制前拦截并返回非 ok
    ASSERT_TRUE(startServer()) << m_server.lastError();
    CoreJson request = makeRequest("start");
    request.set("output", CoreJson(utf8From(m_directory + L"\\cli_window_invalid.mp4")));
    request.set("source", CoreJson("gdi"));
    request.set("window_hwnd", CoreJson(static_cast<std::int64_t>(0x7FFFFFFF)));
    const CoreJson response = m_server.handleRequestForTesting(request);
    ASSERT_NE(response.find("ok"), nullptr);
    EXPECT_FALSE(response.find("ok")->asBool());
    ASSERT_NE(response.find("error"), nullptr);
    EXPECT_EQ(response.find("error")->asString(), "invalid_window_hwnd");

    DestroyWindow(target);
    UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    DeleteObject(windowClass.hbrBackground);
}

// TCli007：教师评测脚本三参数 --res / --bitrate / --audio mix 的解析与落地
TEST(TCli007ResBitrateMixParams, ParsesAutomationFlagsAndRejectsBadRes) {
    ASSERT_NE(GetFileAttributesW(cliExecutablePath().c_str()), INVALID_FILE_ATTRIBUTES)
        << "缺少 wpsrecorder_cli.exe，无法验证 CLI 参数解析";
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_cli007");
    ASSERT_FALSE(directory.empty());

    // 1) 非法 --res 必须在解析阶段直接拒绝并返回非 0 退出码
    const int invalidRes = runCliProcess(L"--record --duration 0.3 --output \"" + directory +
                                         L"\\cli007_bad.mp4\" --res abc --audio tone --source null");
    EXPECT_EQ(invalidRes, 2) << "非法 --res 必须返回解析错误退出码 2";

    // 2) 三参数组合必须被解析接受（--status 不触发录制，只验证参数解析链路）
    const int statusWithFlags = runCliProcess(L"--status --res 1280x720 --bitrate 4500 --audio mix");
    EXPECT_EQ(statusWithFlags, 0) << "--res/--bitrate/--audio mix 组合必须解析通过";

    // 3) 真实录制路径同样接受三参数：320x240 + 4500kbps + 混合音频
    const std::wstring recordPath = directory + L"\\cli007_record.mp4";
    const int recorded = runCliProcess(L"--record --duration 1.0 --output \"" + recordPath +
                                       L"\" --res 320x240 --bitrate 4500 --audio mix --source gdi");
    EXPECT_EQ(recorded, 0) << "带 --res/--bitrate/--audio mix 的录制必须成功";
    EXPECT_GT(fileSize(recordPath), 0);

    wpsrecorder::test::removeFlatDirectory(directory);
}

}  // namespace
