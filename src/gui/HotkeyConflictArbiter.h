#pragma once

#include <windows.h>

#include <array>
#include <string>

// 全局热键三级冲突仲裁（设计文档 v12 第 3.2 节）：
// 一级应用内动作互锁 -> 二级 Windows 系统保留黑名单 -> 三级 RegisterHotKey 真实试探。
// 纯 Win32 + 标准库实现，零 Qt 依赖，可在无窗口循环的单测进程中全自动验证。
namespace wpsrecorder::gui {

enum class HotkeyConflictLevel {
    None = 0,
    InternalActionConflict = 1,  // 与本软件其他动作重复（阻断）
    SystemReservedBlocked = 2,   // 命中 Windows 系统保留组合（阻断）
    ExternalAppOccupied = 3,     // 已被其他进程注册（警告，可强制覆盖）
};

enum class HotkeyAction {
    StartStop = 0,
    PauseResume = 1,
    ToggleAnnotation = 2,
    ShowHideMain = 3,
};

constexpr int kHotkeyActionCount = 4;

struct HotkeyBinding {
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool win = false;
    unsigned int virtualKey = 0;

    bool hasModifier() const { return ctrl || alt || shift || win; }
    bool isEmpty() const { return virtualKey == 0 && !hasModifier(); }
    std::wstring toDisplayString() const;
};

struct HotkeyValidationResult {
    HotkeyConflictLevel level = HotkeyConflictLevel::None;
    std::wstring conflictTargetName;
    bool canForceApply = false;

    bool isBlocking() const {
        return level == HotkeyConflictLevel::InternalActionConflict ||
               level == HotkeyConflictLevel::SystemReservedBlocked;
    }
};

using HotkeyBindings = std::array<HotkeyBinding, kHotkeyActionCount>;

class HotkeyConflictArbiter {
public:
    // 三级试探使用的临时探针 ID（0x7F00 位于常规应用 ID 之外，避免与业务热键冲突）
    static constexpr int kProbeHotkeyId = 0x7F00;

    // 合法性前置过滤：拒绝孤立修饰键；除 F1~F12 外必须含至少 1 个修饰键 + 1 个主键
    static bool isLegalBinding(const HotkeyBinding& binding, std::wstring* reason = nullptr);
    static bool isSystemReserved(const HotkeyBinding& binding, std::wstring* reason = nullptr);

    static HotkeyBindings defaultBindings();
    static const wchar_t* actionDisplayName(HotkeyAction action);

    // 设置持久化编解码（QSettings 仅存整数，避免显示字符串解析歧义）
    static unsigned int encodeBinding(const HotkeyBinding& binding);
    static HotkeyBinding decodeBinding(unsigned int encoded);

    // currentBindings 按 HotkeyAction 下标索引；probeSystemConflict=false 时跳过三级 OS 试探
    static HotkeyValidationResult validate(HotkeyAction action, const HotkeyBindings& currentBindings,
                                           const HotkeyBinding& candidate, bool probeSystemConflict = true);

private:
    static bool bindingsEqual(const HotkeyBinding& left, const HotkeyBinding& right);
    static unsigned int winModifiers(const HotkeyBinding& binding);
};

}  // namespace wpsrecorder::gui
