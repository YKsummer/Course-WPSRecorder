#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace wpsrecorder::core {

struct SrtCue {
    std::int64_t startMs = 0;
    std::int64_t endMs = 0;
    std::string text;
};

// 纯 C++17 SRT 字幕解析器（零 Qt）：
// - 文件大小门禁 <= 5 MB，经 SecureFileGuard 校验本地磁盘单硬链接；
// - 支持 UTF-8（含 BOM）、剥离 ASS {\...} 与 HTML <...> 不安全标签；
// - 提供按时间戳查询，供播放器软字幕叠加与后续硬字幕烧录复用。
class SrtSubtitleParser {
public:
    static constexpr std::uint64_t kMaxSrtFileBytes = 5ULL * 1024ULL * 1024ULL;

    bool loadFromFile(const std::wstring& filePath, std::string* errorOut = nullptr);
    bool parseString(const std::string& utf8Content, std::string* errorOut = nullptr);
    void setCues(std::vector<SrtCue> cues);
    std::string serializeToSrt() const;
    bool saveToFile(const std::wstring& filePath, std::string* errorOut = nullptr) const;

    void clear();
    bool empty() const;
    std::vector<SrtCue> cues() const;

    // 查询 ptsMs 时刻应显示的清洗后字幕文本（支持同时间多条叠加）
    std::string subtitleAtMs(std::int64_t ptsMs) const;

    // 清洗单条字幕：剥离 {\...}、HTML 标签及多余空白
    static std::string sanitizeSubtitleText(const std::string& raw);

private:
    mutable std::mutex m_mutex;
    std::vector<SrtCue> m_cues;
};

}  // namespace wpsrecorder::core
