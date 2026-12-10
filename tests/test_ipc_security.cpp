// M1-S3 Step 1 单元测试：IPC 安全原语（完整性/SDDL/CSPRNG/常量时间比对）与 1 MB 帧协议。

#include <gtest/gtest.h>
#include <windows.h>

#include <sddl.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "DaemonServer.h"
#include "common/IpcFraming.h"
#include "common/IpcSecurity.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::common::IntegrityTier;
using wpsrecorder::common::IpcFraming;
using wpsrecorder::common::IpcSecurity;
using wpsrecorder::common::IpcSessionInfo;

TEST(TSec018IpcSddl, SetsNoWriteUpIntegrityAce) {
    const std::wstring medium = IpcSecurity::integritySddl(IntegrityTier::Medium);
    const std::wstring high = IpcSecurity::integritySddl(IntegrityTier::HighOrAbove);
    EXPECT_NE(medium.find(L"(A;;GA;;;OW)"), std::wstring::npos);
    EXPECT_NE(medium.find(L"(A;;GA;;;SY)"), std::wstring::npos);
    EXPECT_NE(medium.find(L"S:(ML;;NW;;;ME)"), std::wstring::npos);
    EXPECT_NE(high.find(L"S:(ML;;NW;;;HI)"), std::wstring::npos);
    EXPECT_NE(IpcSecurity::integritySddl(IntegrityTier::LowOrBelow).find(L"S:(ML;;NW;;;LW)"), std::wstring::npos);
    EXPECT_TRUE(IpcSecurity::integritySddl(IntegrityTier::Unknown).empty());

    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(high.c_str(), SDDL_REVISION_1, &descriptor,
                                                                     nullptr));
    EXPECT_NE(descriptor, nullptr);
    LocalFree(descriptor);
}

TEST(TSec014IpcCrypto, GeneratesDistinct128BitHexTokens) {
    const std::string first = IpcSecurity::generateRandomHex128();
    const std::string second = IpcSecurity::generateRandomHex128();
    ASSERT_EQ(first.size(), 32u);
    ASSERT_EQ(second.size(), 32u);
    EXPECT_NE(first, second) << "两次 CSPRNG 输出不得相同";
    const bool isHex = std::all_of(first.begin(), first.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
    EXPECT_TRUE(isHex);
}

TEST(TSec016IpcSecurity, ConstantTimeComparisonMatchesExactly) {
    EXPECT_TRUE(IpcSecurity::constantTimeEquals("0123456789abcdef0123456789abcdef",
                                                "0123456789abcdef0123456789abcdef"));
    EXPECT_FALSE(IpcSecurity::constantTimeEquals("0123456789abcdef0123456789abcdef",
                                                 "0123456789abcdef0123456789abcdee"));
    EXPECT_FALSE(IpcSecurity::constantTimeEquals("short", "longer-value"));
    EXPECT_TRUE(IpcSecurity::constantTimeEquals("", ""));
}

TEST(TSec015IpcSecurity, ComparesInstallDirectoriesCaseInsensitively) {
    EXPECT_TRUE(IpcSecurity::sameInstallDirectory(L"C:\\App\\wpsrecorder_cli.exe", L"c:\\app\\WPSRecorder_CLI.exe"));
    EXPECT_TRUE(IpcSecurity::sameInstallDirectory(L"\\\\?\\C:\\App\\wpsrecorder_cli.exe", L"C:\\App\\other.exe"));
    EXPECT_FALSE(IpcSecurity::sameInstallDirectory(L"C:\\App\\wpsrecorder_cli.exe", L"C:\\Temp\\wpsrecorder_cli.exe"));
    EXPECT_FALSE(IpcSecurity::sameInstallDirectory(L"", L"C:\\App\\wpsrecorder_cli.exe"));
}

TEST(TSec018IpcSecurity, ReportsSupportedCurrentIntegrityTier) {
    const IntegrityTier tier = IpcSecurity::currentProcessIntegrity();
    EXPECT_TRUE(IpcSecurity::isUsableTier(tier)) << "测试进程完整性级别探测失败";
    EXPECT_STRNE(IpcSecurity::integrityLabel(tier), "unknown");
    // 受限沙箱会把子进程降到 Low；生产环境（Medium/High）必须满足守护进程启动门禁
    if (tier != IntegrityTier::LowOrBelow) {
        EXPECT_TRUE(IpcSecurity::isSupportedTier(tier));
    }
}

TEST(TSec014IpcSecurity, BuildsSessionScopedPipeName) {
    const std::wstring pipeName = IpcSecurity::buildPipeName(3, IntegrityTier::HighOrAbove,
                                                             "0123456789abcdef0123456789abcdef");
    EXPECT_EQ(pipeName.rfind(L"\\\\.\\pipe\\wpsrecorder_ipc_3_high_", 0), 0u);
    EXPECT_NE(pipeName.find(L"0123456789abcdef0123456789abcdef"), std::wstring::npos);
}

TEST(TSec016IpcFraming, RejectsOversizedFramesBeforeAllocation) {
    std::uint8_t header[4] = {};
    EXPECT_FALSE(IpcFraming::encodeFrameHeader(10u * 1024u * 1024u, header)) << "10 MB 帧长必须被拒绝";
    EXPECT_FALSE(IpcFraming::encodeFrameHeader(0, header));

    // 手工构造大端 10 MB 长度头：整型解析阶段即拒绝，绝不进入 resize
    const std::uint32_t oversized = 10u * 1024u * 1024u;
    header[0] = static_cast<std::uint8_t>((oversized >> 24) & 0xFFu);
    header[1] = static_cast<std::uint8_t>((oversized >> 16) & 0xFFu);
    header[2] = static_cast<std::uint8_t>((oversized >> 8) & 0xFFu);
    header[3] = static_cast<std::uint8_t>(oversized & 0xFFu);
    std::uint32_t parsed = 0;
    EXPECT_FALSE(IpcFraming::parseFrameLength(header, parsed));

    header[0] = 0;
    header[1] = 0;
    header[2] = 0;
    header[3] = 0;
    EXPECT_FALSE(IpcFraming::parseFrameLength(header, parsed)) << "零长度帧必须被拒绝";

    bool encoded = true;
    const std::vector<std::uint8_t> frame = IpcFraming::encodeFrame(std::string(2u * 1024u * 1024u, 'x'), encoded);
    EXPECT_FALSE(encoded);
    EXPECT_TRUE(frame.empty());
}

TEST(TSec016IpcFraming, RoundTripsValidFrameThroughAnonymousPipe) {
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    ASSERT_TRUE(CreatePipe(&readEnd, &writeEnd, nullptr, 64 * 1024));

    const std::string payload = "{\"protocol_version\":1,\"command\":\"status\"}";
    EXPECT_TRUE(IpcFraming::writeFrame(writeEnd, payload));

    std::string received;
    EXPECT_TRUE(IpcFraming::readFrame(readEnd, received));
    EXPECT_EQ(received, payload);

    CloseHandle(writeEnd);
    CloseHandle(readEnd);
}

TEST(TSec016IpcFraming, RejectsOversizedLengthHeaderOnPipe) {
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    ASSERT_TRUE(CreatePipe(&readEnd, &writeEnd, nullptr, 4096));

    const std::uint32_t oversized = 10u * 1024u * 1024u;
    std::uint8_t header[4] = {static_cast<std::uint8_t>((oversized >> 24) & 0xFFu),
                              static_cast<std::uint8_t>((oversized >> 16) & 0xFFu),
                              static_cast<std::uint8_t>((oversized >> 8) & 0xFFu),
                              static_cast<std::uint8_t>(oversized & 0xFFu)};
    DWORD written = 0;
    ASSERT_TRUE(WriteFile(writeEnd, header, sizeof(header), &written, nullptr));
    ASSERT_EQ(written, 4u);

    std::string payload;
    EXPECT_FALSE(IpcFraming::readFrame(readEnd, payload)) << "超限帧必须立即失败且不做大块分配";
    EXPECT_TRUE(payload.empty());

    CloseHandle(writeEnd);
    CloseHandle(readEnd);
}

// BUG-M1-002 回归：环境变量绝不能成为生产权限放行口子
TEST(TSecRemoveEnvBypass, EnvFlagCannotAllowLowIntegrity) {
    SetEnvironmentVariableW(L"WPSRECORDER_ALLOW_LOW_INTEGRITY", L"1");
    EXPECT_FALSE(IpcSecurity::isIntegrityAllowed(IntegrityTier::LowOrBelow))
        << "设置环境变量后 Low 完整性仍必须被默认生产策略拒绝";
    EXPECT_FALSE(IpcSecurity::isIntegrityAllowed(IntegrityTier::Unknown));
    EXPECT_TRUE(IpcSecurity::isIntegrityAllowed(IntegrityTier::Medium));
    EXPECT_TRUE(IpcSecurity::isIntegrityAllowed(IntegrityTier::HighOrAbove));
    SetEnvironmentVariableW(L"WPSRECORDER_ALLOW_LOW_INTEGRITY", nullptr);
}

TEST(TSecRemoveEnvBypass, DefaultPolicyRefusesLowIntegrityDaemon) {
    if (IpcSecurity::currentProcessIntegrity() != IntegrityTier::LowOrBelow) {
        GTEST_SKIP() << "当前进程非 Low 完整性，默认拒绝路径由策略用例覆盖";
    }
    SetEnvironmentVariableW(L"WPSRECORDER_ALLOW_LOW_INTEGRITY", L"1");
    wpsrecorder::cli::DaemonServer server;
    wpsrecorder::cli::DaemonOptions options;  // allowLowIntegrity 默认 false
    EXPECT_FALSE(server.start(options)) << "默认生产配置不得因环境变量而放行 Low 完整性";
    server.stop();
    SetEnvironmentVariableW(L"WPSRECORDER_ALLOW_LOW_INTEGRITY", nullptr);
}

TEST(TSec014IpcSession, MetadataRoundTripsThroughAtomicFile) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_ipc");
    ASSERT_FALSE(directory.empty());

    IpcSessionInfo info;
    info.serverPid = GetCurrentProcessId();
    info.sessionId = 7;
    info.pipeName = "\\\\.\\pipe\\wpsrecorder_ipc_7_med_0123456789abcdef0123456789abcdef";
    info.authToken = "0123456789abcdef0123456789abcdef";
    info.integrityLabel = "med";
    ASSERT_TRUE(IpcSecurity::writeSessionMetadataTo(directory, info));

    IpcSessionInfo loaded;
    ASSERT_TRUE(IpcSecurity::readSessionMetadataFrom(directory, IntegrityTier::Medium, loaded));
    EXPECT_EQ(loaded.serverPid, info.serverPid);
    EXPECT_EQ(loaded.sessionId, info.sessionId);
    EXPECT_EQ(loaded.pipeName, info.pipeName);
    EXPECT_EQ(loaded.authToken, info.authToken);
    EXPECT_EQ(loaded.integrityLabel, "med");

    DeleteFileW(IpcSecurity::sessionMetadataPathForDirectory(directory, IntegrityTier::Medium).c_str());
    RemoveDirectoryW(directory.c_str());
}

}  // namespace
