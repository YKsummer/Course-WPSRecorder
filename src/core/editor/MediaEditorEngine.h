#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "player/SrtSubtitleParser.h"

namespace wpsrecorder::core {

struct TrimRequest {
    std::wstring inputPath;
    std::wstring outputPath;
    std::int64_t startMs = 0;
    std::int64_t endMs = 0;
    // true = 极速无损关键帧吸附（Stream Copy）；false = 精准毫秒切点（视频重编码 + AVFilterGraph 流式音频裁剪）
    bool losslessStreamCopy = true;
};

struct SplitRequest {
    std::wstring inputPath;
    std::wstring outputDir;
    std::wstring baseName;  // 为空时自动取输入文件名去后缀
    // 任选其一：按切点列表拆分，或直接指定 [startMs, endMs] 区间列表（intervalsMs 非空优先）
    std::vector<std::int64_t> splitPointsMs;
    std::vector<std::pair<std::int64_t, std::int64_t>> intervalsMs;
    bool losslessStreamCopy = true;
};

struct MergeRequest {
    std::vector<std::wstring> inputPaths;
    std::wstring outputPath;
};

struct TimelineClipSpec {
    std::wstring inputPath;
    std::int64_t startMs = 0;
    std::int64_t endMs = 0;  // <= 0 表示自动取源文件完整时长
};

struct TimelineExportRequest {
    std::vector<TimelineClipSpec> clips;
    std::wstring outputPath;
    bool losslessPreferred = true;
};

struct HardSubtitleRequest {
    std::wstring inputVideoPath;
    std::wstring srtPath;      // 可选：当 cues 为空时从此 .srt 文件加载
    std::vector<SrtCue> cues;  // 优先使用内存中已编辑的字幕条目
    std::wstring outputPath;
    int fontSizePx = 0;        // <= 0 时按视频高度自适应（约 4.8% 高度，范围 18~56px）
};

struct MixNarrationRequest {
    std::wstring inputVideoPath;
    std::wstring narrationWavPath;
    std::wstring outputPath;
    std::int64_t insertOffsetMs = 0;  // 旁白插入时间点（毫秒）
    float originalVolume = 0.6f;      // 原声保留比例 [0.0, 2.0]
    float narrationVolume = 1.0f;     // 旁白音量比例 [0.0, 2.0]
};

// 纯 C++17 视频剪辑引擎（零 Qt）：
// - 首尾裁剪（Trim）：支持 IDR 关键帧吸附无损导出与流式 AVFilterGraph 精准切点导出（长视频峰值内存 < 15 MB）；
// - 按区间拆分（Split）：按切点或区间批量落盘；
// - 多段合并（Merge）：同参数秒级无损 Stream Copy 合并，异参数自动重编码对齐拼接；
// - 多片段时间轴导出（exportTimeline）：支持去中段/多文件区间混拼，临时片段 RAII 自动清理；
// - 所有输入强制 protocol_whitelist="file" + format_whitelist + 分辨率/音频安全门禁，输出过 SecureFileGuard。
class MediaEditorEngine {
public:
    using ProgressCallback = std::function<void(int percent)>;

    static bool trim(const TrimRequest& request, const ProgressCallback& onProgress,
                     const std::atomic<bool>& cancelFlag, std::string* errorOut = nullptr);

    static bool split(const SplitRequest& request, std::vector<std::wstring>& outFiles,
                      const ProgressCallback& onProgress, const std::atomic<bool>& cancelFlag,
                      std::string* errorOut = nullptr);

    static bool merge(const MergeRequest& request, const ProgressCallback& onProgress,
                      const std::atomic<bool>& cancelFlag, std::string* errorOut = nullptr);

    static bool exportTimeline(const TimelineExportRequest& request, const ProgressCallback& onProgress,
                               const std::atomic<bool>& cancelFlag, std::string* errorOut = nullptr);

    static bool burnHardSubtitles(const HardSubtitleRequest& request, const ProgressCallback& onProgress,
                                  const std::atomic<bool>& cancelFlag, std::string* errorOut = nullptr);

    static bool mixNarrationAudio(const MixNarrationRequest& request, const ProgressCallback& onProgress,
                                  const std::atomic<bool>& cancelFlag, std::string* errorOut = nullptr);
};

}  // namespace wpsrecorder::core
