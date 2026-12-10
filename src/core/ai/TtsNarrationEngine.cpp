#include "ai/TtsNarrationEngine.h"

#include <windows.h>
#include <mmreg.h>
#include <objbase.h>
#include <sapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/DiagnosticLogger.h"
#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

constexpr std::size_t kMaxNarrationUtf8Bytes = 20000;
constexpr HRESULT kSperrInvalidRegistryKey = static_cast<HRESULT>(0x80045040L);

// 显式内联 SAPI 5 标准 COM GUID，零外部 sapi.lib / ATL / WinRT 依赖，零静态 sapi.dll 导入
constexpr CLSID kClsidSpVoice = {
    0x96749377, 0x3391, 0x11D2, {0x9E, 0xE3, 0x00, 0xC0, 0x4F, 0x79, 0x73, 0x96}};
constexpr CLSID kClsidSpObjectTokenCategory = {
    0xA910187F, 0x0C7A, 0x45AC, {0x92, 0xCC, 0x59, 0xED, 0xAF, 0xB7, 0x7B, 0x53}};
constexpr CLSID kClsidSpStream = {
    0x715D9C59, 0x4442, 0x11D2, {0x96, 0x05, 0x00, 0xC0, 0x4F, 0x8E, 0xE6, 0x28}};
constexpr GUID kSpdfidWaveFormatEx = {
    0xC31ADBAE, 0x527F, 0x4FF5, {0xA2, 0x30, 0xF6, 0x2B, 0xB6, 0x1F, 0xF7, 0x0C}};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T** put() {
        reset();
        return &m_ptr;
    }
    T* get() const { return m_ptr; }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }

    void reset() {
        if (m_ptr != nullptr) {
            m_ptr->Release();
            m_ptr = nullptr;
        }
    }

private:
    T* m_ptr = nullptr;
};

struct CoTaskStr {
    LPWSTR ptr = nullptr;
    ~CoTaskStr() {
        if (ptr != nullptr) {
            ::CoTaskMemFree(ptr);
        }
    }
};

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return std::string();
    }
    const int needed =
        ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return std::string();
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), needed, nullptr,
                          nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return std::wstring();
    }
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return std::wstring();
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

void setError(std::string* errorOut, const std::string& msg) {
    if (errorOut != nullptr) {
        *errorOut = msg;
    }
    if (!msg.empty()) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning, msg.c_str());
    }
}

template <typename Fn>
void runInDedicatedSta(Fn&& fn) {
    std::thread worker([func = std::forward<Fn>(fn)]() mutable {
        const HRESULT hrInit = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool needUninit = SUCCEEDED(hrInit);
        func(hrInit);
        if (needUninit) {
            ::CoUninitialize();
        }
    });
    worker.join();
}

bool isCurrentProcessLowIntegrity() {
    HANDLE rawToken = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &rawToken) == FALSE) {
        return false;
    }
    common::UniqueHandle token(rawToken);
    DWORD needed = 0;
    ::GetTokenInformation(token.get(), TokenIntegrityLevel, nullptr, 0, &needed);
    if (needed == 0) {
        return false;
    }
    std::vector<std::uint8_t> buf(needed);
    if (::GetTokenInformation(token.get(), TokenIntegrityLevel, buf.data(), needed, &needed) == FALSE) {
        return false;
    }
    const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
    if (label->Label.Sid == nullptr) {
        return false;
    }
    const PUCHAR subAuthCount = ::GetSidSubAuthorityCount(label->Label.Sid);
    if (subAuthCount == nullptr || *subAuthCount == 0) {
        return false;
    }
    const DWORD rid = *::GetSidSubAuthority(label->Label.Sid, static_cast<DWORD>(*subAuthCount - 1));
    return rid < SECURITY_MANDATORY_MEDIUM_RID;
}

}  // namespace

std::vector<TtsVoiceInfo> TtsNarrationEngine::enumerateVoices(std::string* errorOut) {
    std::vector<TtsVoiceInfo> voices;
    std::string localErr;

    runInDedicatedSta([&](HRESULT hrInit) {
        if (FAILED(hrInit)) {
            localErr = "初始化 COM STA 失败，无法枚举本机语音音色";
            return;
        }
        ComPtr<ISpObjectTokenCategory> category;
        HRESULT hr = ::CoCreateInstance(kClsidSpObjectTokenCategory, nullptr, CLSCTX_ALL,
                                        __uuidof(ISpObjectTokenCategory), reinterpret_cast<void**>(category.put()));
        if (FAILED(hr) || !category) {
            localErr = "本机未启用 Windows SAPI 5 语音服务";
            return;
        }
        hr = category->SetId(SPCAT_VOICES, FALSE);
        if (FAILED(hr)) {
            localErr = "定位系统 SAPI 5 音色目录失败";
            return;
        }

        ComPtr<IEnumSpObjectTokens> enumerator;
        hr = category->EnumTokens(nullptr, nullptr, enumerator.put());
        if (FAILED(hr) || !enumerator) {
            localErr = "枚举本机语音音色列表失败";
            return;
        }

        ULONG count = 0;
        if (FAILED(enumerator->GetCount(&count)) || count == 0) {
            return;
        }

        voices.reserve(count);
        for (ULONG i = 0; i < count; ++i) {
            ComPtr<ISpObjectToken> token;
            if (FAILED(enumerator->Item(i, token.put())) || !token) {
                continue;
            }
            CoTaskStr idStr;
            if (FAILED(token->GetId(&idStr.ptr)) || idStr.ptr == nullptr) {
                continue;
            }
            TtsVoiceInfo info;
            info.id = wideToUtf8(idStr.ptr);

            CoTaskStr descStr;
            if (SUCCEEDED(token->GetStringValue(nullptr, &descStr.ptr)) && descStr.ptr != nullptr &&
                descStr.ptr[0] != L'\0') {
                info.name = wideToUtf8(descStr.ptr);
            } else {
                info.name = info.id;
            }

            ComPtr<ISpDataKey> attrKey;
            if (SUCCEEDED(token->OpenKey(L"Attributes", attrKey.put())) && attrKey) {
                CoTaskStr langStr;
                if (SUCCEEDED(attrKey->GetStringValue(L"Language", &langStr.ptr)) && langStr.ptr != nullptr) {
                    info.language = wideToUtf8(langStr.ptr);
                }
            }
            voices.push_back(std::move(info));
        }
    });

    if (!localErr.empty()) {
        setError(errorOut, localErr);
    }
    return voices;
}

bool TtsNarrationEngine::synthesizeToWav(const TtsSynthesizeRequest& request, std::string* errorOut) {
    if (request.textUtf8.empty()) {
        setError(errorOut, "旁白文本为空，无法合成语音");
        return false;
    }
    if (request.textUtf8.size() > kMaxNarrationUtf8Bytes) {
        setError(errorOut, "旁白文本超出单次 20KB 长度上限");
        return false;
    }
    if (request.outputWavPath.empty() || common::SecureFileGuard::isUnsafeOrDevicePath(request.outputWavPath)) {
        setError(errorOut, "安全门禁拦截：旁白输出 WAV 路径非法");
        return false;
    }
    if (!common::SecureFileGuard::validateOutputParentDirectory(request.outputWavPath)) {
        setError(errorOut, "安全门禁拦截：旁白输出目录不存在或未通过安全校验");
        return false;
    }
    const DWORD existingAttrs = ::GetFileAttributesW(request.outputWavPath.c_str());
    if (existingAttrs != INVALID_FILE_ATTRIBUTES && (existingAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        setError(errorOut, "安全门禁拦截：拒绝覆盖重解析点目标 WAV");
        return false;
    }

    const std::wstring wideText = utf8ToWide(request.textUtf8);
    if (wideText.empty()) {
        setError(errorOut, "旁白文本 UTF-8 转换失败");
        return false;
    }
    const std::wstring targetVoiceId = utf8ToWide(request.voiceId);
    const int clampedRate = std::clamp(request.rateDelta, -10, 10);
    const USHORT clampedVol = static_cast<USHORT>(std::clamp(request.volumePct, 0, 100));

    bool ok = false;
    std::string localErr;

    runInDedicatedSta([&](HRESULT hrInit) {
        if (FAILED(hrInit)) {
            localErr = "初始化 COM STA 失败，无法启动 SAPI 语音合成";
            return;
        }

        ComPtr<ISpVoice> voice;
        HRESULT hr = ::CoCreateInstance(kClsidSpVoice, nullptr, CLSCTX_ALL, __uuidof(ISpVoice),
                                        reinterpret_cast<void**>(voice.put()));
        if (FAILED(hr) || !voice) {
            localErr = "无法创建 Windows SAPI 5 语音引擎（ISpVoice）";
            return;
        }

        ComPtr<ISpObjectToken> selectedToken;
        {
            ComPtr<ISpObjectTokenCategory> category;
            if (SUCCEEDED(::CoCreateInstance(kClsidSpObjectTokenCategory, nullptr, CLSCTX_ALL,
                                             __uuidof(ISpObjectTokenCategory),
                                             reinterpret_cast<void**>(category.put()))) &&
                category && SUCCEEDED(category->SetId(SPCAT_VOICES, FALSE))) {
                ComPtr<IEnumSpObjectTokens> enumerator;
                if (SUCCEEDED(category->EnumTokens(nullptr, nullptr, enumerator.put())) && enumerator) {
                    ULONG count = 0;
                    if (SUCCEEDED(enumerator->GetCount(&count))) {
                        for (ULONG i = 0; i < count; ++i) {
                            ComPtr<ISpObjectToken> token;
                            if (FAILED(enumerator->Item(i, token.put())) || !token) {
                                continue;
                            }
                            if (targetVoiceId.empty()) {
                                selectedToken.reset();
                                token.get()->AddRef();
                                *selectedToken.put() = token.get();
                                break;
                            }
                            CoTaskStr idStr;
                            if (SUCCEEDED(token->GetId(&idStr.ptr)) && idStr.ptr != nullptr &&
                                _wcsicmp(idStr.ptr, targetVoiceId.c_str()) == 0) {
                                token.get()->AddRef();
                                *selectedToken.put() = token.get();
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (selectedToken) {
            voice->SetVoice(selectedToken.get());
        }

        voice->SetRate(clampedRate);
        voice->SetVolume(clampedVol);

        ComPtr<ISpStream> stream;
        hr = ::CoCreateInstance(kClsidSpStream, nullptr, CLSCTX_ALL, __uuidof(ISpStream),
                                reinterpret_cast<void**>(stream.put()));
        if (FAILED(hr) || !stream) {
            localErr = "无法创建 SAPI WAV 输出流（ISpStream）";
            return;
        }

        WAVEFORMATEX wfx = {};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = 22050;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
        wfx.cbSize = 0;

        hr = stream->BindToFile(request.outputWavPath.c_str(), SPFM_CREATE_ALWAYS, &kSpdfidWaveFormatEx, &wfx, 0);
        if (FAILED(hr)) {
            char hrBuf[256] = {};
            if (isCurrentProcessLowIntegrity()) {
                std::snprintf(
                    hrBuf, sizeof(hrBuf),
                    "当前程序位于 Low Integrity 低完整性受限目录，Windows SAPI 5 语音输出流绑定受系统安全策略限制 (hr=0x%08lX)，请将程序复制到常规本地目录（如 D:\\CODE\\bin）后使用",
                    static_cast<unsigned long>(hr));
            } else {
                std::snprintf(hrBuf, sizeof(hrBuf), "无法绑定旁白输出 WAV 文件 (hr=0x%08lX)",
                              static_cast<unsigned long>(hr));
            }
            localErr = hrBuf;
            return;
        }

        // allowFormatChanges=FALSE 强制按 22.05kHz 16-bit PCM WAV 标准格式写入（FFmpeg amix 自动重采样至 48kHz）
        hr = voice->SetOutput(stream.get(), FALSE);
        if (FAILED(hr)) {
            stream->Close();
            char hrBuf[256] = {};
            if (isCurrentProcessLowIntegrity()) {
                std::snprintf(
                    hrBuf, sizeof(hrBuf),
                    "当前程序位于 Low Integrity 低完整性受限目录，Windows SAPI 5 语音输出流绑定受系统安全策略限制 (hr=0x%08lX)，请将程序复制到常规本地目录（如 D:\\CODE\\bin）后使用",
                    static_cast<unsigned long>(hr));
            } else {
                std::snprintf(hrBuf, sizeof(hrBuf), "无法将 SAPI 语音输出重定向到 WAV 文件 (hr=0x%08lX)",
                              static_cast<unsigned long>(hr));
            }
            localErr = hrBuf;
            return;
        }

        // SPF_IS_NOT_XML 强制纯文本朗读，防止用户输入中的尖括号被当作 SSML 控制标签解析
        hr = voice->Speak(wideText.c_str(), SPF_IS_NOT_XML, nullptr);
        voice->SetOutput(nullptr, TRUE);
        stream->Close();
        stream.reset();

        if (FAILED(hr)) {
            if (hr == kSperrInvalidRegistryKey && isCurrentProcessLowIntegrity()) {
                localErr =
                    "当前进程处于 Low Integrity 低完整性目录（Windows SAPI 5 语音引擎无法在低完整性进程初始化声学模型，hr=0x80045040），请将程序部署至常规本地目录使用";
            } else {
                char hrBuf[128] = {};
                std::snprintf(hrBuf, sizeof(hrBuf), "Windows SAPI 5 语音合成失败 (hr=0x%08lX)",
                              static_cast<unsigned long>(hr));
                localErr = hrBuf;
            }
            return;
        }
        ok = true;
    });

    if (!ok) {
        ::DeleteFileW(request.outputWavPath.c_str());
        setError(errorOut, localErr.empty() ? "旁白语音合成失败" : localErr);
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (::GetFileAttributesExW(request.outputWavPath.c_str(), GetFileExInfoStandard, &fad) == FALSE) {
        setError(errorOut, "旁白 WAV 文件未成功落盘");
        return false;
    }
    const ULONGLONG fileBytes =
        (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | static_cast<ULONGLONG>(fad.nFileSizeLow);
    if (fileBytes <= 44ULL) {
        ::DeleteFileW(request.outputWavPath.c_str());
        setError(errorOut, "合成的旁白 WAV 数据为空");
        return false;
    }
    return true;
}

}  // namespace wpsrecorder::core
