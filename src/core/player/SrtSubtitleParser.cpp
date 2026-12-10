#include "player/SrtSubtitleParser.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>

#include "common/SecureFileGuard.h"

namespace wpsrecorder::core {
namespace {

std::string trimWhitespace(const std::string& text) {
    std::size_t start = 0;
    while (start < text.size() &&
           (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' || text[start] == '\n')) {
        ++start;
    }
    std::size_t end = text.size();
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n')) {
        --end;
    }
    return text.substr(start, end - start);
}

bool parseNonNegInt(const std::string& text, std::size_t pos, std::size_t len, int& outVal) {
    if (len == 0 || pos + len > text.size()) {
        return false;
    }
    int value = 0;
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[pos + i]);
        if (ch < '0' || ch > '9') {
            return false;
        }
        if (value > 10000000) {
            return false;
        }
        value = value * 10 + static_cast<int>(ch - '0');
    }
    outVal = value;
    return true;
}

bool parseSrtTimestamp(const std::string& token, std::int64_t& outMs) {
    // 纯 C++ 解析 HH:MM:SS,mmm（亦兼容 '.' 分隔毫秒），零 CRT sscanf 废弃警告
    const std::size_t c1 = token.find(':');
    if (c1 == std::string::npos) {
        return false;
    }
    const std::size_t c2 = token.find(':', c1 + 1);
    if (c2 == std::string::npos) {
        return false;
    }
    std::size_t sep = token.find(',', c2 + 1);
    if (sep == std::string::npos) {
        sep = token.find('.', c2 + 1);
    }
    if (sep == std::string::npos || sep + 1 >= token.size()) {
        return false;
    }
    int h = 0;
    int m = 0;
    int s = 0;
    int ms = 0;
    if (!parseNonNegInt(token, 0, c1, h) || !parseNonNegInt(token, c1 + 1, c2 - c1 - 1, m) ||
        !parseNonNegInt(token, c2 + 1, sep - c2 - 1, s) ||
        !parseNonNegInt(token, sep + 1, token.size() - sep - 1, ms)) {
        return false;
    }
    const std::size_t msDigits = token.size() - sep - 1;
    if (msDigits == 1) {
        ms *= 100;
    } else if (msDigits == 2) {
        ms *= 10;
    } else if (msDigits > 3) {
        return false;
    }
    if (h < 0 || m < 0 || m >= 60 || s < 0 || s >= 60 || ms < 0 || ms > 999) {
        return false;
    }
    outMs = (static_cast<std::int64_t>(h) * 3600LL + static_cast<std::int64_t>(m) * 60LL +
             static_cast<std::int64_t>(s)) *
                1000LL +
            static_cast<std::int64_t>(ms);
    return true;
}

bool parseTimeRangeLine(const std::string& line, std::int64_t& startMs, std::int64_t& endMs) {
    const std::size_t arrow = line.find("-->");
    if (arrow == std::string::npos) {
        return false;
    }
    const std::string left = trimWhitespace(line.substr(0, arrow));
    std::string right = trimWhitespace(line.substr(arrow + 3));
    // 忽略行尾可能携带的坐标定位附加项（如 "00:00:02,000 X1:..."）
    const std::size_t spacePos = right.find_first_of(" \t");
    if (spacePos != std::string::npos) {
        right = right.substr(0, spacePos);
    }
    if (!parseSrtTimestamp(left, startMs) || !parseSrtTimestamp(right, endMs)) {
        return false;
    }
    return endMs >= startMs;
}

std::string formatSrtTimestamp(std::int64_t ms) {
    const std::int64_t clamped = std::max<std::int64_t>(0, ms);
    const std::int64_t totalSec = clamped / 1000;
    const int millis = static_cast<int>(clamped % 1000);
    const int sec = static_cast<int>(totalSec % 60);
    const int min = static_cast<int>((totalSec / 60) % 60);
    const int hour = static_cast<int>(std::min<std::int64_t>(totalSec / 3600, 99));
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d,%03d", hour, min, sec, millis);
    return std::string(buf);
}

}  // namespace

std::string SrtSubtitleParser::sanitizeSubtitleText(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool inBraceTag = false;
    bool inAngleTag = false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (!inAngleTag && ch == '{' && i + 1 < raw.size() && raw[i + 1] == '\\') {
            inBraceTag = true;
            continue;
        }
        if (inBraceTag) {
            if (ch == '}') {
                inBraceTag = false;
            }
            continue;
        }
        if (ch == '<') {
            inAngleTag = true;
            continue;
        }
        if (inAngleTag) {
            if (ch == '>') {
                inAngleTag = false;
            }
            continue;
        }
        if (ch != '\r') {
            out.push_back(ch);
        }
    }
    return trimWhitespace(out);
}

bool SrtSubtitleParser::loadFromFile(const std::wstring& filePath, std::string* errorOut) {
    clear();
    if (filePath.empty() || common::SecureFileGuard::isUnsafeOrDevicePath(filePath)) {
        if (errorOut != nullptr) {
            *errorOut = "字幕路径未通过安全校验";
        }
        return false;
    }
    common::UniqueHandle handle = common::SecureFileGuard::openValidatedLocalFile(
        filePath, kMaxSrtFileBytes, common::FileShareMode::AllowConcurrentWriter);
    if (!handle.isValid()) {
        if (errorOut != nullptr) {
            *errorOut = "无法打开字幕文件（不存在、超 5MB 上限或存在重解析点/多硬链接）";
        }
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (::GetFileSizeEx(handle.get(), &fileSize) == FALSE || fileSize.QuadPart <= 0 ||
        static_cast<std::uint64_t>(fileSize.QuadPart) > kMaxSrtFileBytes) {
        if (errorOut != nullptr) {
            *errorOut = "字幕文件为空或超过 5MB 上限";
        }
        return false;
    }
    std::string content(static_cast<std::size_t>(fileSize.QuadPart), '\0');
    std::size_t offset = 0;
    while (offset < content.size()) {
        DWORD readBytes = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, 65536u));
        if (::ReadFile(handle.get(), content.data() + offset, chunk, &readBytes, nullptr) == FALSE || readBytes == 0) {
            if (errorOut != nullptr) {
                *errorOut = "读取字幕文件内容失败";
            }
            return false;
        }
        offset += readBytes;
    }
    return parseString(content, errorOut);
}

bool SrtSubtitleParser::parseString(const std::string& utf8Content, std::string* errorOut) {
    if (utf8Content.size() > kMaxSrtFileBytes) {
        clear();
        if (errorOut != nullptr) {
            *errorOut = "字幕内容超过 5MB 上限";
        }
        return false;
    }
    std::size_t startOffset = 0;
    if (utf8Content.size() >= 3 && static_cast<unsigned char>(utf8Content[0]) == 0xEF &&
        static_cast<unsigned char>(utf8Content[1]) == 0xBB &&
        static_cast<unsigned char>(utf8Content[2]) == 0xBF) {
        startOffset = 3;
    }

    std::vector<SrtCue> parsed;
    std::istringstream stream(utf8Content.substr(startOffset));
    std::string line;
    std::vector<std::string> blockLines;
    const auto flushBlock = [&]() {
        if (blockLines.empty()) {
            return;
        }
        std::size_t timeLineIndex = std::string::npos;
        std::int64_t startMs = 0;
        std::int64_t endMs = 0;
        for (std::size_t i = 0; i < blockLines.size(); ++i) {
            if (parseTimeRangeLine(blockLines[i], startMs, endMs)) {
                timeLineIndex = i;
                break;
            }
        }
        if (timeLineIndex != std::string::npos && timeLineIndex + 1 < blockLines.size()) {
            std::string merged;
            for (std::size_t i = timeLineIndex + 1; i < blockLines.size(); ++i) {
                if (!merged.empty()) {
                    merged.push_back('\n');
                }
                merged += blockLines[i];
            }
            const std::string cleaned = sanitizeSubtitleText(merged);
            if (!cleaned.empty()) {
                parsed.push_back(SrtCue{startMs, endMs, cleaned});
            }
        }
        blockLines.clear();
    };

    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (trimWhitespace(line).empty()) {
            flushBlock();
        } else {
            blockLines.push_back(line);
        }
    }
    flushBlock();

    std::stable_sort(parsed.begin(), parsed.end(),
                     [](const SrtCue& a, const SrtCue& b) { return a.startMs < b.startMs; });
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cues = std::move(parsed);
    }
    const bool hasCues = !empty();
    if (!hasCues && errorOut != nullptr) {
        *errorOut = "未解析到有效的 SRT 字幕条目";
    }
    return hasCues;
}

void SrtSubtitleParser::setCues(std::vector<SrtCue> cues) {
    std::vector<SrtCue> cleaned;
    cleaned.reserve(cues.size());
    for (SrtCue& cue : cues) {
        const std::string sanitized = sanitizeSubtitleText(cue.text);
        if (sanitized.empty()) {
            continue;
        }
        const std::int64_t startMs = std::max<std::int64_t>(0, cue.startMs);
        const std::int64_t endMs = std::max(startMs, cue.endMs);
        cleaned.push_back(SrtCue{startMs, endMs, sanitized});
    }
    std::stable_sort(cleaned.begin(), cleaned.end(),
                     [](const SrtCue& a, const SrtCue& b) { return a.startMs < b.startMs; });
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cues = std::move(cleaned);
}

std::string SrtSubtitleParser::serializeToSrt() const {
    std::vector<SrtCue> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_cues;
    }
    std::ostringstream out;
    for (std::size_t i = 0; i < snapshot.size(); ++i) {
        const SrtCue& cue = snapshot[i];
        out << (i + 1) << "\n"
            << formatSrtTimestamp(cue.startMs) << " --> " << formatSrtTimestamp(cue.endMs) << "\n"
            << cue.text << "\n\n";
    }
    return out.str();
}

bool SrtSubtitleParser::saveToFile(const std::wstring& filePath, std::string* errorOut) const {
    if (filePath.empty() || common::SecureFileGuard::isUnsafeOrDevicePath(filePath)) {
        if (errorOut != nullptr) {
            *errorOut = "字幕保存路径未通过安全校验";
        }
        return false;
    }
    if (!common::SecureFileGuard::validateOutputParentDirectory(filePath)) {
        if (errorOut != nullptr) {
            *errorOut = "字幕保存目录不存在或存在安全风险（如重解析点/非法目录）";
        }
        return false;
    }
    const DWORD existingAttrs = ::GetFileAttributesW(filePath.c_str());
    if (existingAttrs != INVALID_FILE_ATTRIBUTES && (existingAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (errorOut != nullptr) {
            *errorOut = "拒绝覆盖重解析点目标文件";
        }
        return false;
    }

    const std::string content = serializeToSrt();
    if (content.size() > kMaxSrtFileBytes) {
        if (errorOut != nullptr) {
            *errorOut = "字幕内容超过 5MB 安全上限";
        }
        return false;
    }

    common::UniqueHandle handle(::CreateFileW(filePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                              FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!handle.isValid()) {
        if (errorOut != nullptr) {
            *errorOut = "无法创建或写入目标 SRT 文件";
        }
        return false;
    }
    std::size_t offset = 0;
    while (offset < content.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, 65536u));
        if (::WriteFile(handle.get(), content.data() + offset, chunk, &written, nullptr) == FALSE || written == 0) {
            if (errorOut != nullptr) {
                *errorOut = "写入 SRT 文件内容失败";
            }
            return false;
        }
        offset += written;
    }
    return true;
}

void SrtSubtitleParser::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cues.clear();
}

bool SrtSubtitleParser::empty() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cues.empty();
}

std::vector<SrtCue> SrtSubtitleParser::cues() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cues;
}

std::string SrtSubtitleParser::subtitleAtMs(std::int64_t ptsMs) const {
    if (ptsMs < 0) {
        return std::string();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_cues.empty()) {
        return std::string();
    }
    std::string combined;
    for (const SrtCue& cue : m_cues) {
        if (cue.startMs > ptsMs) {
            break;
        }
        if (ptsMs >= cue.startMs && ptsMs <= cue.endMs) {
            if (!combined.empty()) {
                combined.push_back('\n');
            }
            combined += cue.text;
        }
    }
    return combined;
}

}  // namespace wpsrecorder::core
