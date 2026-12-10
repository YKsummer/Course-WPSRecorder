#include "WindowTargetResolver.h"

#include <cstdint>
#include <cwchar>
#include <cwctype>

namespace wpsrecorder::cli {
namespace {

bool isWindowHandleSpec(const std::wstring& spec) {
    if (spec.empty()) {
        return false;
    }
    std::size_t index = 0;
    if (spec.size() > 2 && spec[0] == L'0' && (spec[1] == L'x' || spec[1] == L'X')) {
        index = 2;
        if (index >= spec.size()) {
            return false;
        }
        for (; index < spec.size(); ++index) {
            if (std::iswxdigit(spec[index]) == 0) {
                return false;
            }
        }
        return true;
    }
    for (; index < spec.size(); ++index) {
        if (std::iswdigit(spec[index]) == 0) {
            return false;
        }
    }
    return true;
}

std::wstring toLower(const std::wstring& text) {
    std::wstring result = text;
    for (wchar_t& character : result) {
        character = static_cast<wchar_t>(std::towlower(character));
    }
    return result;
}

struct WindowSearch {
    const std::wstring* keyword = nullptr;
    DWORD selfProcessId = 0;
    bool skipOwnProcess = true;
    HWND result = nullptr;
};

BOOL CALLBACK windowEnumProc(HWND hwnd, LPARAM lParam) {
    auto* search = reinterpret_cast<WindowSearch*>(lParam);
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (search->skipOwnProcess && processId == search->selfProcessId) {
        return TRUE;  // 跳过 CLI 自身窗口，避免误匹配控制台/消息框
    }
    if (IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE) {
        return TRUE;
    }
    const int length = GetWindowTextLengthW(hwnd);
    if (length <= 0) {
        return TRUE;
    }
    std::wstring title(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), length + 1);
    if (copied <= 0) {
        return TRUE;
    }
    title.resize(static_cast<std::size_t>(copied));
    if (toLower(title).find(*search->keyword) == std::wstring::npos) {
        return TRUE;
    }
    search->result = hwnd;
    return FALSE;
}

}  // namespace

bool resolveWindowTarget(const std::wstring& spec, HWND& outWindow, std::string& error, bool skipOwnProcessWindows) {
    outWindow = nullptr;
    error.clear();
    if (spec.empty()) {
        error = "missing_window_argument";
        return false;
    }

    if (isWindowHandleSpec(spec)) {
        wchar_t* end = nullptr;
        const unsigned long long value = std::wcstoull(spec.c_str(), &end, 0);
        const HWND window = reinterpret_cast<HWND>(static_cast<INT_PTR>(value));
        if (end == nullptr || *end != L'\0' || value > static_cast<unsigned long long>(INTPTR_MAX) ||
            window == nullptr || IsWindow(window) == FALSE) {
            error = "invalid_window_hwnd";
            return false;
        }
        outWindow = window;
        return true;
    }

    const std::wstring keyword = toLower(spec);
    WindowSearch search;
    search.keyword = &keyword;
    search.selfProcessId = GetCurrentProcessId();
    search.skipOwnProcess = skipOwnProcessWindows;
    EnumWindows(windowEnumProc, reinterpret_cast<LPARAM>(&search));
    if (search.result == nullptr) {
        error = "window_not_found";
        return false;
    }
    outWindow = search.result;
    return true;
}

}  // namespace wpsrecorder::cli
