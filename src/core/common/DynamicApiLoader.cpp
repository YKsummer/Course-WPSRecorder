#include "common/DynamicApiLoader.h"

namespace wpsrecorder::common {
namespace {

// LOAD_LIBRARY_SEARCH_SYSTEM32：仅从 System32 解析系统 DLL
constexpr DWORD kLoadLibrarySearchSystem32 = 0x00000800;

}  // namespace

HMODULE DynamicApiLoader::loadModule(const wchar_t* moduleName, bool allowSystemOnly) {
    if (moduleName == nullptr || moduleName[0] == L'\0') {
        return nullptr;
    }

    // 已加载模块直接复用句柄，避免引用计数抖动
    if (HMODULE loaded = GetModuleHandleW(moduleName); loaded != nullptr) {
        return loaded;
    }

    if (allowSystemOnly) {
        if (HMODULE systemModule = LoadLibraryExW(moduleName, nullptr, kLoadLibrarySearchSystem32);
            systemModule != nullptr) {
            return systemModule;
        }
    }
    return LoadLibraryW(moduleName);
}

}  // namespace wpsrecorder::common
