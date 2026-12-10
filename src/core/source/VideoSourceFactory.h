#pragma once

#include <memory>

#include "source/IVideoSource.h"

namespace wpsrecorder::core {

enum class VideoSourceKind {
    Null = 0,
    GdiFallback = 1,
    DxgiDesktopDuplication = 2,
    WgcWindowCapture = 3,
    DxgiWindowFollow = 4,
};

// 视频源工厂：按操作系统代际、采集模式与初始化结果自动路由并降级
class VideoSourceFactory {
public:
    // 返回已 initialize() 但未 start() 的实例；失败返回 nullptr
    static std::unique_ptr<IVideoSource> create(const SourceConfig& config, bool audioOnlyMode);

    static VideoSourceKind kindOf(const IVideoSource* source);

private:
    VideoSourceFactory() = delete;
};

}  // namespace wpsrecorder::core
