#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace wpsrecorder::common {

// 进程完整性级别（med / high 决定管道名标签与 SDDL 完整性 ACE）
enum class IntegrityTier {
    Unknown = 0,
    LowOrBelow = 1,
    Medium = 2,
    HighOrAbove = 3,
};

// 完整性放行策略：生产唯一允许 EnforceMediumOrHigh；测试策略仅在单元测试目标编译期可见
enum class IntegrityPolicy {
    EnforceMediumOrHigh = 0,
#ifdef WPSRECORDER_UNIT_TEST_ONLY
    AllowLowForUnitTest = 1,
#endif
};

// 会话元数据（原子落盘至 %LOCALAPPDATA%\WPSRecorder\ipc_session_<tier>.json）
struct IpcSessionInfo {
    std::uint32_t serverPid = 0;
    std::uint32_t sessionId = 0;
    std::string pipeName;        // UTF-8，形如 \\.\pipe\wpsrecorder_ipc_1_med_<32hex>
    std::string authToken;       // 32 位小写十六进制（128-bit）
    std::string integrityLabel;  // "med" 或 "high"
};

// 命名管道安全原语：完整性探测、CSPRNG、动态 SDDL、四重双向身份核验
class IpcSecurity {
public:
    static IntegrityTier queryTokenIntegrity(HANDLE token);
    static IntegrityTier queryProcessIntegrity(HANDLE process);
    static IntegrityTier currentProcessIntegrity();

    static const char* integrityLabel(IntegrityTier tier);
    // 生产门禁：仅 Medium / High 允许启动守护进程
    static bool isSupportedTier(IntegrityTier tier);
    // 按策略判定是否放行（默认生产策略严格拒绝 LowOrBelow / Unknown）。
    // 该判定以头文件内联实现，使“测试放行”分支只在定义 WPSRECORDER_UNIT_TEST_ONLY 的
    // 测试目标翻译单元中存在；RecorderCore 与生产 CLI 的编译单元永远只含严格分支。
    static bool isIntegrityAllowed(IntegrityTier tier,
                                   IntegrityPolicy policy = IntegrityPolicy::EnforceMediumOrHigh) {
        if (tier == IntegrityTier::Medium || tier == IntegrityTier::HighOrAbove) {
            return true;
        }
#ifdef WPSRECORDER_UNIT_TEST_ONLY
        if (policy == IntegrityPolicy::AllowLowForUnitTest && tier == IntegrityTier::LowOrBelow) {
            return true;
        }
#else
        (void)policy;
#endif
        return false;
    }
    // 管道/SDDL 可用级别（含 Low，仅用于受限测试环境）
    static bool isUsableTier(IntegrityTier tier);

    // 动态 SDDL：仅所有者/系统可访问，并按完整性级别设置 NO_WRITE_UP
    static std::wstring integritySddl(IntegrityTier tier);

    // 128-bit CSPRNG → 32 位小写十六进制；失败返回空串
    static std::string generateRandomHex128();

    static std::wstring buildPipeName(std::uint32_t sessionId, IntegrityTier tier, const std::string& suffixHex);

    // 常量时间比较（防时序侧信道）
    static bool constantTimeEquals(const std::string& left, const std::string& right);

    static std::wstring directoryOf(const std::wstring& imagePath);
    static bool sameInstallDirectory(const std::wstring& imagePathA, const std::wstring& imagePathB);
    static bool queryProcessImagePath(std::uint32_t processId, std::wstring& outImagePath);
    static std::wstring currentProcessImagePath();

    // 客户端侧：PID 一致 + 同安装目录 + 同 TokenUser SID + 同完整性级别
    static bool verifyPipeServer(HANDLE pipe, const IpcSessionInfo& expected);
    // 服务端侧：同安装目录 + Impersonate 后同 SID + 同完整性级别
    static bool verifyPipeClient(HANDLE pipe);

    static std::wstring sessionMetadataPath(IntegrityTier tier);
    static std::wstring sessionMetadataPathForDirectory(const std::wstring& directory, IntegrityTier tier);
    static bool writeSessionMetadata(const IpcSessionInfo& info);
    static bool writeSessionMetadataTo(const std::wstring& directory, const IpcSessionInfo& info);
    static bool readSessionMetadata(IntegrityTier tier, IpcSessionInfo& outInfo);
    static bool readSessionMetadataFrom(const std::wstring& directory, IntegrityTier tier, IpcSessionInfo& outInfo);
    static void removeSessionMetadata(IntegrityTier tier);

private:
    static bool sameUserAndIntegrity(HANDLE tokenA, HANDLE tokenB);
};

}  // namespace wpsrecorder::common
