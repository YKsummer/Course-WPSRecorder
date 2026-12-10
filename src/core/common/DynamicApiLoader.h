#pragma once

#include <windows.h>

namespace wpsrecorder::common {

// 模板化类型安全函数指针解析器：仅做 LoadLibraryExW / GetProcAddress 延迟绑定，
// 严禁在 RecorderCore 中静态导入 Windows 8/10/11 专属符号（T-COM-002）
class DynamicApiLoader {
public:
    template <typename FnPtr>
    static FnPtr resolve(const wchar_t* moduleName, const char* procName, bool allowSystemOnly = true) {
        HMODULE module = loadModule(moduleName, allowSystemOnly);
        if (module == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<FnPtr>(reinterpret_cast<void*>(GetProcAddress(module, procName)));
    }

private:
    // allowSystemOnly 为 true 时优先以 LOAD_LIBRARY_SEARCH_SYSTEM32 加载系统 DLL；
    // 无 KB2533623 的极老环境回退普通 LoadLibraryW，保证单包跨代可用
    static HMODULE loadModule(const wchar_t* moduleName, bool allowSystemOnly);
};

}  // namespace wpsrecorder::common
