#pragma once

#include <windows.h>

#include <string>

namespace wpsrecorder::cli {

// 解析 --window <标题关键字或十进制/0x 十六进制 HWND>：
// 1. 纯数字或 0x 前缀按 HWND 解析并校验 IsWindow；
// 2. 其它按标题模糊匹配（忽略大小写、跳过不可见/最小化窗口与空标题）；
// 失败时 error 返回 "missing_window_argument" / "invalid_window_hwnd" / "window_not_found"。
// skipOwnProcessWindows 默认开启（防止 CLI 误匹配自身消息框）；单元测试可关闭以验证标题匹配。
bool resolveWindowTarget(const std::wstring& spec, HWND& outWindow, std::string& error,
                         bool skipOwnProcessWindows = true);

}  // namespace wpsrecorder::cli
