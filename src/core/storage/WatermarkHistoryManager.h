#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "common/CoreTypes.h"

// 水印历史资产库：零 Qt 持久化层（设计文档 v12 第 4.3 节、T-STR-001 ~ T-STR-006）。
// 全文件严禁引入任何 Qt 头文件；GUI 侧通过纯标准库结构体与 RecorderCore 解耦。
namespace wpsrecorder::core {

// UI「透明度」百分比 [0..100] <-> 渲染不透明度 [1.0..0.0]：数值越高越透明，符合中文直觉。
// 底层模型与 JSON 仍沿用既有 opacity 字段（0.0 全透明 / 1.0 完全不透明），历史数据零迁移。
inline float transparencyPercentToOpacity(int transparencyPct) {
    const int clamped = std::clamp(transparencyPct, 0, 100);
    return static_cast<float>(100 - clamped) / 100.0f;
}

inline int opacityToTransparencyPercent(float opacity) {
    const float clamped = std::clamp(opacity, 0.0f, 1.0f);
    return static_cast<int>(std::lround((1.0f - clamped) * 100.0f));
}

// 文字水印历史预设：与 GUI 水印面板字段一一对应
struct TextWatermarkPreset {
    std::string id;                // UUID（去花括号小写）
    std::string text;              // 支持 {TIME} / {DATE} 动态变量
    std::string fontFamily = "Microsoft YaHei";
    int fontSize = 24;
    ColorRgba textColor{255, 255, 255, 217};  // 默认透明度 15%
    ColorRgba bgColor{0, 0, 0, 128};
    RectF normalizedBounds{0.05f, 0.05f, 0.30f, 0.08f};
    std::int64_t createdAt = 0;    // Unix 毫秒时间戳，加载后按倒序排列
};

// 图片水印历史预设：加载时经 SecureFileGuard 句柄校验并标注失效/安全拦截状态
struct ImageWatermarkPreset {
    std::string id;
    std::wstring imagePath;        // 本地图片绝对路径
    double opacity = 1.0;          // [0.0, 1.0]，默认透明度 0%（完全不透明）
    RectF normalizedBounds{0.75f, 0.05f, 0.20f, 0.15f};
    std::int64_t createdAt = 0;
    bool isAssetMissing = false;   // 运行时探测：文件缺失或无法通过安全校验
    bool isSecurityBlocked = false;// 运行时探测：命中 UNC / 设备名 / 硬链接等危险路径
};

// 落盘路径默认 %LOCALAPPDATA%\WPSRecorder\watermark_history.json；
// 构造函数支持注入自定义目录，供单元测试隔离。
class WatermarkHistoryManager {
public:
    // 历史文件大小硬上限：超过即视为损坏/恶意膨胀，拒绝解析
    static constexpr std::uint64_t kMaxHistoryFileBytes = 1024ull * 1024ull;
    // 图片水印单文件上限（与设计文档 10 MB 门禁一致）
    static constexpr std::uint64_t kMaxWatermarkImageBytes = 10ull * 1024ull * 1024ull;

    WatermarkHistoryManager();
    explicit WatermarkHistoryManager(std::wstring storageDir);

    // 读取历史：文件不存在视为空历史并返回 true；
    // JSON 损坏时备份为 watermark_history.corrupt.<ts>.json 后返回 false（不抛异常阻断启动）
    bool load();

    // 原子写入：SecureFileGuard 独占临时文件 + MoveFileExW 替换
    bool save();

    const std::vector<TextWatermarkPreset>& textPresets() const { return m_textPresets; }
    const std::vector<ImageWatermarkPreset>& imagePresets() const { return m_imagePresets; }

    // 追加预设并立即落盘；成功返回预设 id，失败返回空串（lastError 说明原因）
    std::string addText(TextWatermarkPreset preset);
    std::string addImage(ImageWatermarkPreset preset);

    bool removeById(const std::string& id);

    const std::string& lastError() const { return m_lastError; }
    const std::wstring& storageFilePath() const { return m_storageFilePath; }
    const std::wstring& lastCorruptBackupPath() const { return m_lastCorruptBackupPath; }

private:
    bool parseDocument(const std::string& payload);
    bool backupCorruptFile();
    void sortByCreatedAtDescending();
    void probeImageAsset(ImageWatermarkPreset& preset) const;

    std::wstring m_storageDir;
    std::wstring m_storageFilePath;
    std::wstring m_lastCorruptBackupPath;
    std::string m_lastError;
    std::vector<TextWatermarkPreset> m_textPresets;
    std::vector<ImageWatermarkPreset> m_imagePresets;
};

}  // namespace wpsrecorder::core
