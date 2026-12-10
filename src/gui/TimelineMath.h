#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wpsrecorder::gui {

// 时间轴单个可编辑片段（纯 C++17，零 Qt 依赖，便于单元测试与 GUI 共享）
struct TimelineClip {
    int id = 0;
    std::wstring filePath;
    std::string label;
    std::int64_t sourceDurationMs = 0;
    std::int64_t inMs = 0;
    std::int64_t outMs = 0;
    bool excluded = false;

    std::int64_t durationMs() const { return (outMs > inMs) ? (outMs - inMs) : 0; }
};

struct TimelineLookup {
    int clipIndex = -1;
    std::int64_t localSourceMs = 0;
    std::int64_t clipStartTimelineMs = 0;
};

constexpr std::int64_t kMinTimelineClipMs = 200;

inline std::int64_t timelineTotalDurationMs(const std::vector<TimelineClip>& clips) {
    std::int64_t total = 0;
    for (const TimelineClip& clip : clips) {
        total += clip.durationMs();
    }
    return total;
}

inline std::int64_t timelineKeptDurationMs(const std::vector<TimelineClip>& clips) {
    std::int64_t total = 0;
    for (const TimelineClip& clip : clips) {
        if (!clip.excluded) {
            total += clip.durationMs();
        }
    }
    return total;
}

inline std::size_t timelineKeptCount(const std::vector<TimelineClip>& clips) {
    std::size_t count = 0;
    for (const TimelineClip& clip : clips) {
        if (!clip.excluded) {
            ++count;
        }
    }
    return count;
}

inline std::int64_t timelineClipStartMs(const std::vector<TimelineClip>& clips, std::size_t index) {
    std::int64_t start = 0;
    const std::size_t limit = std::min(index, clips.size());
    for (std::size_t i = 0; i < limit; ++i) {
        start += clips[i].durationMs();
    }
    return start;
}

inline TimelineLookup findClipAtTimelineMs(const std::vector<TimelineClip>& clips, std::int64_t timelineMs) {
    TimelineLookup result;
    if (clips.empty()) {
        return result;
    }
    const std::int64_t total = timelineTotalDurationMs(clips);
    const std::int64_t clamped = std::clamp<std::int64_t>(timelineMs, 0, total);

    std::int64_t cursor = 0;
    for (std::size_t i = 0; i < clips.size(); ++i) {
        const std::int64_t dur = clips[i].durationMs();
        const bool isLast = (i + 1 == clips.size());
        if (clamped < cursor + dur || isLast) {
            const std::int64_t offset = std::clamp<std::int64_t>(clamped - cursor, 0, dur);
            result.clipIndex = static_cast<int>(i);
            result.localSourceMs = clips[i].inMs + offset;
            result.clipStartTimelineMs = cursor;
            return result;
        }
        cursor += dur;
    }
    return result;
}

// 在给定时间轴游标处拆分所在片段，返回新生成的右侧片段下标；若距边界不足 minClipMs 则返回 -1
inline int splitClipAtTimelineMs(std::vector<TimelineClip>& clips, std::int64_t timelineMs, int nextId,
                                 std::int64_t minClipMs = kMinTimelineClipMs) {
    const TimelineLookup loc = findClipAtTimelineMs(clips, timelineMs);
    if (loc.clipIndex < 0 || static_cast<std::size_t>(loc.clipIndex) >= clips.size()) {
        return -1;
    }
    const std::size_t idx = static_cast<std::size_t>(loc.clipIndex);
    TimelineClip& target = clips[idx];
    const std::int64_t splitSourceMs = loc.localSourceMs;
    if (splitSourceMs - target.inMs < minClipMs || target.outMs - splitSourceMs < minClipMs) {
        return -1;
    }

    TimelineClip rightClip = target;
    rightClip.id = nextId;
    rightClip.inMs = splitSourceMs;
    target.outMs = splitSourceMs;

    clips.insert(clips.begin() + static_cast<std::ptrdiff_t>(idx + 1), rightClip);
    return static_cast<int>(idx + 1);
}

// 拖拽左/右裁剪把手：自动钳制在 [0, sourceDurationMs] 且保持最短片段时长 >= minClipMs
inline bool trimClipHandle(TimelineClip& clip, bool isLeftHandle, std::int64_t newBoundarySourceMs,
                           std::int64_t minClipMs = kMinTimelineClipMs) {
    if (clip.sourceDurationMs <= 0) {
        return false;
    }
    const std::int64_t effectiveMin = std::min(minClipMs, clip.sourceDurationMs);
    if (isLeftHandle) {
        const std::int64_t maxIn = std::max<std::int64_t>(0, clip.outMs - effectiveMin);
        const std::int64_t clamped = std::clamp<std::int64_t>(newBoundarySourceMs, 0, maxIn);
        if (clamped == clip.inMs) {
            return false;
        }
        clip.inMs = clamped;
        return true;
    }
    const std::int64_t minOut = std::min<std::int64_t>(clip.sourceDurationMs, clip.inMs + effectiveMin);
    const std::int64_t clamped = std::clamp<std::int64_t>(newBoundarySourceMs, minOut, clip.sourceDurationMs);
    if (clamped == clip.outMs) {
        return false;
    }
    clip.outMs = clamped;
    return true;
}

inline bool trimClipHandleDelta(TimelineClip& clip, bool isLeftHandle, std::int64_t deltaMs,
                                std::int64_t minClipMs = kMinTimelineClipMs) {
    const std::int64_t base = isLeftHandle ? clip.inMs : clip.outMs;
    return trimClipHandle(clip, isLeftHandle, base + deltaMs, minClipMs);
}

inline bool toggleClipExcluded(std::vector<TimelineClip>& clips, std::size_t index) {
    if (index >= clips.size()) {
        return false;
    }
    clips[index].excluded = !clips[index].excluded;
    return clips[index].excluded;
}

inline int moveClip(std::vector<TimelineClip>& clips, std::size_t index, int delta) {
    if (index >= clips.size() || delta == 0) {
        return static_cast<int>(index);
    }
    const int target = static_cast<int>(index) + (delta < 0 ? -1 : 1);
    if (target < 0 || target >= static_cast<int>(clips.size())) {
        return static_cast<int>(index);
    }
    std::swap(clips[index], clips[static_cast<std::size_t>(target)]);
    return target;
}

inline std::vector<TimelineClip> collectKeptClips(const std::vector<TimelineClip>& clips) {
    std::vector<TimelineClip> kept;
    kept.reserve(clips.size());
    for (const TimelineClip& clip : clips) {
        if (!clip.excluded && clip.durationMs() > 0) {
            kept.push_back(clip);
        }
    }
    return kept;
}

inline int findFirstKeptClipIndex(const std::vector<TimelineClip>& clips) {
    for (std::size_t i = 0; i < clips.size(); ++i) {
        if (!clips[i].excluded && clips[i].durationMs() > 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline int findNextKeptClipIndex(const std::vector<TimelineClip>& clips, int afterIndex) {
    const std::size_t start = afterIndex < 0 ? 0u : static_cast<std::size_t>(afterIndex + 1);
    for (std::size_t i = start; i < clips.size(); ++i) {
        if (!clips[i].excluded && clips[i].durationMs() > 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline bool hasTimelineEdits(const std::vector<TimelineClip>& clips) {
    if (clips.size() > 1) {
        return true;
    }
    if (clips.size() == 1) {
        const TimelineClip& c = clips[0];
        if (c.excluded || c.inMs > 20 || (c.sourceDurationMs > 0 && c.outMs < c.sourceDurationMs - 20)) {
            return true;
        }
    }
    return false;
}

}  // namespace wpsrecorder::gui
