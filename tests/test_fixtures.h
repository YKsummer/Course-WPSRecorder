#pragma once

#include <windows.h>

#include <objbase.h>
#include <wincodec.h>

#include <cstdint>
#include <string>
#include <vector>

#include <atomic>

// 测试公用夹具：临时目录、WIC 测试图片生成、COM 初始化守卫。
// 仅供 tests/ 使用，不参与 RecorderCore 编译。
namespace wpsrecorder::test {

// 优先系统临时目录；受限环境下回退到测试可执行文件所在目录
inline std::wstring makeUniqueTempDir(const wchar_t* tag) {
    std::wstring bases[2];
    wchar_t tempPath[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempPath) != 0 && tempPath[0] != L'\0') {
        bases[0] = tempPath;
    }
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) != 0) {
        const std::wstring moduleFullPath(modulePath);
        const std::wstring::size_type slash = moduleFullPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            bases[1] = moduleFullPath.substr(0, slash + 1);
        }
    }

    static std::atomic<unsigned> counter{0};
    wchar_t uniqueName[96] = {};
    swprintf_s(uniqueName, L"%s_%lu_%llu_%u", tag, GetCurrentProcessId(),
               static_cast<unsigned long long>(GetTickCount64()), counter.fetch_add(1));
    for (const std::wstring& base : bases) {
        if (base.empty()) {
            continue;
        }
        const std::wstring dir = base + uniqueName;
        if (CreateDirectoryW(dir.c_str(), nullptr)) {
            return dir;
        }
    }
    return std::wstring();
}

// 通过 WIC 写出 32bppBGRA 的 PNG（严禁向 Git 提交二进制测试图）
inline bool saveBgraPng(const std::wstring& path, int width, int height, const std::vector<std::uint8_t>& bgra) {
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* properties = nullptr;
    bool success = false;
    do {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory)))) {
            break;
        }
        if (FAILED(factory->CreateStream(&stream))) {
            break;
        }
        if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
            break;
        }
        if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) {
            break;
        }
        if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
            break;
        }
        if (FAILED(encoder->CreateNewFrame(&frame, &properties))) {
            break;
        }
        if (FAILED(frame->Initialize(properties))) {
            break;
        }
        if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
            break;
        }
        WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(frame->SetPixelFormat(&pixelFormat))) {
            break;
        }
        if (FAILED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width) * 4u,
                                      static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data())))) {
            break;
        }
        if (FAILED(frame->Commit())) {
            break;
        }
        if (FAILED(encoder->Commit())) {
            break;
        }
        success = true;
    } while (false);

    if (properties != nullptr) {
        properties->Release();
    }
    if (frame != nullptr) {
        frame->Release();
    }
    if (encoder != nullptr) {
        encoder->Release();
    }
    if (stream != nullptr) {
        stream->Release();
    }
    if (factory != nullptr) {
        factory->Release();
    }
    return success;
}

// 生成纯色 BGRA32 像素缓冲
inline std::vector<std::uint8_t> makeSolidBgra(int width, int height, std::uint8_t b, std::uint8_t g,
                                               std::uint8_t r, std::uint8_t a) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u, 0);
    for (std::size_t index = 0; index + 3 < pixels.size(); index += 4) {
        pixels[index] = b;
        pixels[index + 1] = g;
        pixels[index + 2] = r;
        pixels[index + 3] = a;
    }
    return pixels;
}

// 清理测试目录内的平铺文件后删目录（沙箱可能把删除重定向到回收站，失败可忽略）
inline void removeFlatDirectory(const std::wstring& directory) {
    if (directory.empty()) {
        return;
    }
    WIN32_FIND_DATAW entry = {};
    HANDLE finder = FindFirstFileW((directory + L"\\*").c_str(), &entry);
    if (finder != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) {
                continue;
            }
            DeleteFileW((directory + L"\\" + entry.cFileName).c_str());
        } while (FindNextFileW(finder, &entry));
        FindClose(finder);
    }
    RemoveDirectoryW(directory.c_str());
}

class ScopedComApartment {
public:
    ScopedComApartment() { m_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~ScopedComApartment() {
        if (m_initialized) {
            CoUninitialize();
        }
    }
    ScopedComApartment(const ScopedComApartment&) = delete;
    ScopedComApartment& operator=(const ScopedComApartment&) = delete;

private:
    bool m_initialized = false;
};

}  // namespace wpsrecorder::test
