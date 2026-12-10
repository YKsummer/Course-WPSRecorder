// 崩溃现场捕获：仅当设置环境变量 WPSRECORDER_TEST_DUMP_DIR 时安装 MinidumpHandler。
// 用于在没有 WER 的 Win7 SP1 实机上定位访问冲突等未处理异常，默认不影响常规测试。

#include <gtest/gtest.h>
#include <windows.h>

#include <string>

#include "common/MinidumpHandler.h"

namespace {

class CrashDumpEnvironment : public ::testing::Environment {
public:
    void SetUp() override {
        wchar_t dumpDir[MAX_PATH] = {};
        const DWORD length = GetEnvironmentVariableW(L"WPSRECORDER_TEST_DUMP_DIR", dumpDir, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) {
            return;
        }
        m_installed = wpsrecorder::common::MinidumpHandler::install(dumpDir);
    }

    void TearDown() override {
        if (m_installed) {
            wpsrecorder::common::MinidumpHandler::uninstall();
        }
    }

private:
    bool m_installed = false;
};

::testing::Environment* const g_crashDumpEnvironment =
    ::testing::AddGlobalTestEnvironment(new CrashDumpEnvironment());

}  // namespace
