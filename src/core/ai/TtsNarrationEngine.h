#pragma once

#include <string>
#include <vector>

namespace wpsrecorder::core {

struct TtsVoiceInfo {
    std::string id;        // Windows SAPI 5 Token ID（UTF-8）
    std::string name;      // 显示名称（如 Microsoft Huihui Desktop）
    std::string language;  // 语言代码属性（如 804 / 409）
};

struct TtsSynthesizeRequest {
    std::string textUtf8;        // 旁白脚本文本（UTF-8）
    std::string voiceId;         // 为空时使用系统默认音色
    int rateDelta = 0;           // SAPI 5 语速偏移 [-10, +10]，0 为正常语速
    int volumePct = 100;         // SAPI 5 合成音量 [0, 100]
    std::wstring outputWavPath;  // 目标 WAV 路径（48kHz / 16-bit PCM）
};

// 纯 C++17 / Win32 COM SAPI 5 离线语音合成引擎（零 Qt、零 ATL、零 WinRT、100% Win7 SP1 兼容）：
// - 仅在调用方主动枚举/合成时按需经 COM CoCreateInstance 激活 SAPI，应用待机态零 sapi.dll 加载；
// - 所有 COM 操作隔离在独立 STA 工作线程内执行，避免与调用方公寓模型冲突并确保 WAV 句柄完整关闭；
// - 输出路径强制经 SecureFileGuard 校验，文本经 SPF_IS_NOT_XML 隔离杜绝 SSML 注入。
class TtsNarrationEngine {
public:
    static std::vector<TtsVoiceInfo> enumerateVoices(std::string* errorOut = nullptr);
    static bool synthesizeToWav(const TtsSynthesizeRequest& request, std::string* errorOut = nullptr);
};

}  // namespace wpsrecorder::core
