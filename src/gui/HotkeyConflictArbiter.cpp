#include "HotkeyConflictArbiter.h"

#include <cwchar>
#include <iterator>

namespace wpsrecorder::gui {
namespace {

bool isFunctionKey(unsigned int virtualKey) {
    return virtualKey >= VK_F1 && virtualKey <= VK_F12;
}

bool isModifierKey(unsigned int virtualKey) {
    switch (virtualKey) {
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_LWIN:
        case VK_RWIN:
            return true;
        default:
            return false;
    }
}

std::wstring keyName(unsigned int virtualKey) {
    if (virtualKey >= static_cast<unsigned int>('A') && virtualKey <= static_cast<unsigned int>('Z')) {
        return std::wstring(1, static_cast<wchar_t>(virtualKey));
    }
    if (virtualKey >= static_cast<unsigned int>('0') && virtualKey <= static_cast<unsigned int>('9')) {
        return std::wstring(1, static_cast<wchar_t>(virtualKey));
    }
    if (isFunctionKey(virtualKey)) {
        return L"F" + std::to_wstring(virtualKey - VK_F1 + 1);
    }
    switch (virtualKey) {
        case VK_SPACE:
            return L"Space";
        case VK_RETURN:
            return L"Enter";
        case VK_TAB:
            return L"Tab";
        case VK_ESCAPE:
            return L"Esc";
        case VK_DELETE:
            return L"Delete";
        case VK_INSERT:
            return L"Insert";
        case VK_HOME:
            return L"Home";
        case VK_END:
            return L"End";
        case VK_PRIOR:
            return L"PageUp";
        case VK_NEXT:
            return L"PageDown";
        case VK_LEFT:
            return L"Left";
        case VK_RIGHT:
            return L"Right";
        case VK_UP:
            return L"Up";
        case VK_DOWN:
            return L"Down";
        default: {
            wchar_t buffer[16] = {};
            std::swprintf(buffer, std::size(buffer), L"VK(0x%02X)", virtualKey);
            return std::wstring(buffer);
        }
    }
}

}  // namespace

std::wstring HotkeyBinding::toDisplayString() const {
    if (isEmpty()) {
        return std::wstring();
    }
    std::wstring text;
    if (ctrl) {
        text += L"Ctrl+";
    }
    if (alt) {
        text += L"Alt+";
    }
    if (shift) {
        text += L"Shift+";
    }
    if (win) {
        text += L"Win+";
    }
    text += keyName(virtualKey);
    return text;
}

bool HotkeyConflictArbiter::isLegalBinding(const HotkeyBinding& binding, std::wstring* reason) {
    const auto fail = [reason](const wchar_t* message) {
        if (reason != nullptr) {
            *reason = message;
        }
        return false;
    };
    if (binding.isEmpty()) {
        return fail(L"未录入按键");
    }
    if (binding.virtualKey == 0) {
        return fail(L"缺少主键，禁止只绑定修饰键");
    }
    if (isModifierKey(binding.virtualKey)) {
        return fail(L"禁止只绑定修饰键");
    }
    if (!binding.hasModifier() && !isFunctionKey(binding.virtualKey)) {
        return fail(L"除 F1~F12 外必须包含至少一个修饰键");
    }
    if (reason != nullptr) {
        reason->clear();
    }
    return true;
}

bool HotkeyConflictArbiter::isSystemReserved(const HotkeyBinding& binding, std::wstring* reason) {
    const unsigned int key = binding.virtualKey;
    const bool onlyWin = binding.win && !binding.ctrl && !binding.alt && !binding.shift;
    const bool onlyAlt = binding.alt && !binding.ctrl && !binding.win && !binding.shift;
    const bool ctrlAlt = binding.ctrl && binding.alt && !binding.win && !binding.shift;
    const bool ctrlShift = binding.ctrl && binding.shift && !binding.alt && !binding.win;
    const bool winAlt = binding.win && binding.alt && !binding.ctrl && !binding.shift;

    const wchar_t* blockedName = nullptr;
    if (onlyWin && key == static_cast<unsigned int>('L')) {
        blockedName = L"Win+L（系统锁屏）";
    } else if (ctrlAlt && key == VK_DELETE) {
        blockedName = L"Ctrl+Alt+Delete（安全注意序列）";
    } else if (onlyWin && key == static_cast<unsigned int>('G')) {
        blockedName = L"Win+G（Xbox Game Bar）";
    } else if (winAlt && key == static_cast<unsigned int>('R')) {
        blockedName = L"Win+Alt+R（系统录屏）";
    } else if (onlyAlt && key == VK_F4) {
        blockedName = L"Alt+F4（关闭窗口）";
    } else if (onlyAlt && key == VK_TAB) {
        blockedName = L"Alt+Tab（切换窗口）";
    } else if (ctrlShift && key == VK_ESCAPE) {
        blockedName = L"Ctrl+Shift+Esc（任务管理器）";
    }

    if (blockedName == nullptr) {
        if (reason != nullptr) {
            reason->clear();
        }
        return false;
    }
    if (reason != nullptr) {
        *reason = blockedName;
    }
    return true;
}

HotkeyBindings HotkeyConflictArbiter::defaultBindings() {
    HotkeyBindings bindings{};
    bindings[static_cast<int>(HotkeyAction::StartStop)] = {true, true, false, false, 'R'};
    bindings[static_cast<int>(HotkeyAction::PauseResume)] = {true, true, false, false, 'P'};
    bindings[static_cast<int>(HotkeyAction::ToggleAnnotation)] = {true, true, false, false, 'D'};
    bindings[static_cast<int>(HotkeyAction::ShowHideMain)] = {true, true, false, false, 'H'};
    return bindings;
}

const wchar_t* HotkeyConflictArbiter::actionDisplayName(HotkeyAction action) {
    switch (action) {
        case HotkeyAction::StartStop:
            return L"开始/停止录制";
        case HotkeyAction::PauseResume:
            return L"暂停/继续录制";
        case HotkeyAction::ToggleAnnotation:
            return L"开关屏幕标注";
        case HotkeyAction::ShowHideMain:
            return L"显示/隐藏主控台";
        default:
            return L"未知动作";
    }
}

unsigned int HotkeyConflictArbiter::encodeBinding(const HotkeyBinding& binding) {
    unsigned int encoded = binding.virtualKey & 0xFFFFu;
    if (binding.ctrl) {
        encoded |= 1u << 16;
    }
    if (binding.alt) {
        encoded |= 1u << 17;
    }
    if (binding.shift) {
        encoded |= 1u << 18;
    }
    if (binding.win) {
        encoded |= 1u << 19;
    }
    return encoded;
}

HotkeyBinding HotkeyConflictArbiter::decodeBinding(unsigned int encoded) {
    HotkeyBinding binding;
    binding.virtualKey = encoded & 0xFFFFu;
    binding.ctrl = (encoded & (1u << 16)) != 0;
    binding.alt = (encoded & (1u << 17)) != 0;
    binding.shift = (encoded & (1u << 18)) != 0;
    binding.win = (encoded & (1u << 19)) != 0;
    return binding;
}

bool HotkeyConflictArbiter::bindingsEqual(const HotkeyBinding& left, const HotkeyBinding& right) {
    return left.virtualKey == right.virtualKey && left.ctrl == right.ctrl && left.alt == right.alt &&
           left.shift == right.shift && left.win == right.win;
}

unsigned int HotkeyConflictArbiter::winModifiers(const HotkeyBinding& binding) {
    unsigned int modifiers = 0;
    if (binding.ctrl) {
        modifiers |= MOD_CONTROL;
    }
    if (binding.alt) {
        modifiers |= MOD_ALT;
    }
    if (binding.shift) {
        modifiers |= MOD_SHIFT;
    }
    if (binding.win) {
        modifiers |= MOD_WIN;
    }
    return modifiers;
}

HotkeyValidationResult HotkeyConflictArbiter::validate(HotkeyAction action, const HotkeyBindings& currentBindings,
                                                       const HotkeyBinding& candidate, bool probeSystemConflict) {
    HotkeyValidationResult result;
    if (candidate.isEmpty()) {
        return result;  // 清空表示禁用该动作，无需冲突检测
    }

    std::wstring reason;
    if (!isLegalBinding(candidate, &reason)) {
        // 非法组合按阻断处理：UI 无法保存，必须重新录入
        result.level = HotkeyConflictLevel::SystemReservedBlocked;
        result.conflictTargetName = reason;
        result.canForceApply = false;
        return result;
    }

    // 一级：与其余动作的当前绑定完全一致即阻断
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        if (index == static_cast<int>(action)) {
            continue;
        }
        if (bindingsEqual(currentBindings[static_cast<std::size_t>(index)], candidate)) {
            result.level = HotkeyConflictLevel::InternalActionConflict;
            result.conflictTargetName = actionDisplayName(static_cast<HotkeyAction>(index));
            result.canForceApply = false;
            return result;
        }
    }

    // 二级：Windows 系统独占保留组合
    if (isSystemReserved(candidate, &reason)) {
        result.level = HotkeyConflictLevel::SystemReservedBlocked;
        result.conflictTargetName = reason;
        result.canForceApply = false;
        return result;
    }

    // 与自身当前绑定相同：无需（也不应）做 OS 试探，否则会撞到本进程已注册的旧热键
    const bool unchanged = bindingsEqual(currentBindings[static_cast<std::size_t>(action)], candidate);
    if (!probeSystemConflict || unchanged) {
        return result;
    }

    // 三级：RegisterHotKey 真实试探（立即释放探针 ID）
    const unsigned int modifiers = winModifiers(candidate) | MOD_NOREPEAT;
    if (!RegisterHotKey(nullptr, kProbeHotkeyId, modifiers, candidate.virtualKey)) {
        if (GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED) {
            result.level = HotkeyConflictLevel::ExternalAppOccupied;
            result.conflictTargetName = L"其他后台程序";
            result.canForceApply = true;
        }
    } else {
        UnregisterHotKey(nullptr, kProbeHotkeyId);
    }
    return result;
}

}  // namespace wpsrecorder::gui
