#include "source/VideoSourceFactory.h"

#include "common/DiagnosticLogger.h"
#include "common/SystemProbe.h"
#include "source/DxgiFullScreenSource.h"
#include "source/DxgiWindowFollowSource.h"
#include "source/GdiDwmFallbackSource.h"
#include "source/NullVideoSource.h"
#include "source/WindowCaptureDiagnostics.h"
#include "source/WgcWindowSource.h"

namespace wpsrecorder::core {

std::unique_ptr<IVideoSource> VideoSourceFactory::create(const SourceConfig& config, bool audioOnlyMode) {
    using common::DiagnosticLogger;

    if (audioOnlyMode) {
        auto source = std::make_unique<NullVideoSource>();
        if (!source->initialize(config)) {
            return nullptr;
        }
        return source;
    }

    const common::OsVersionInfo osVersion = common::SystemProbe::detectOsVersion();

    // 窗口模式三级防黑屏路由：WGC → GDI PrintWindow（非黑探针）→ DXGI 窗口动态跟随 → GDI 最终兜底
    if (config.targetWindow != nullptr) {
        WindowCaptureDiagnostics::reset();
        // 第 1 层：Win10 1903+ 优先 WGC（原生捕获被遮挡/后台窗口）
        if (!config.forceGdiFallback && osVersion.isWin10_1903OrGreater) {
            auto wgc = std::make_unique<WgcWindowSource>();
            if (wgc->initialize(config)) {
                return wgc;
            }
            DiagnosticLogger::instance().log(DiagnosticLogger::Level::Warning,
                                             "WGC 窗口捕获不可用，尝试降级 GDI PrintWindow");
        }

        // 第 2 层：GDI PrintWindow（完整 GetWindowRect 渲染 + DWM 阴影裁剪 + 首帧非黑探针），
        // 全黑缓冲绝不送进编码器
        auto gdi = std::make_unique<GdiDwmFallbackSource>();
        if (gdi->initialize(config) && gdi->probeWindowNonBlack()) {
            return gdi;
        }
        DiagnosticLogger::instance().log(DiagnosticLogger::Level::Warning,
                                         "GDI PrintWindow 捕获失败或输出全黑，切换 DXGI 窗口跟随兜底");

        // 第 3 层：Win8+ 走 DXGI 桌面复制 + 每帧窗口矩形跟随（普通权限 100% 出画、零闪烁）
        if (!config.forceGdiFallback && osVersion.isWin81OrGreater) {
            auto follow = std::make_unique<DxgiWindowFollowSource>();
            if (follow->initialize(config)) {
                return follow;
            }
            DiagnosticLogger::instance().log(DiagnosticLogger::Level::Warning,
                                             "DXGI 窗口跟随初始化失败，回退 GDI 窗口矩形抓取");
        }

        // Win7 / 强制 GDI 最终兜底：GDI/DWM 窗口抓取（跳过非黑探针，避免旧系统首帧延迟直接判死）
        auto gdiFollow = std::make_unique<GdiDwmFallbackSource>();
        if (gdiFollow->initializeWindowRectFallback(config)) {
            return gdiFollow;
        }
        DiagnosticLogger::instance().log(DiagnosticLogger::Level::Error,
                                         "窗口录制视频源全部不可用，录制会话无法建立视频通道");
        return nullptr;
    }

    // 单屏区域不再强制 GDI：DXGI 源在 GPU 侧 CopySubresourceRegion 裁剪，
    // 跨屏选区会因找不到完整包含的显示器而初始化失败，自动回退 GDI/DWM。
    const bool preferGdi = config.forceGdiFallback || !osVersion.isWin81OrGreater;

    if (!preferGdi) {
        auto dxgi = std::make_unique<DxgiFullScreenSource>();
        if (dxgi->initialize(config)) {
            return dxgi;
        }
        DiagnosticLogger::instance().logf(DiagnosticLogger::Level::Warning,
                                          "DXGI 桌面复制不可用，自动降级 GDI/DWM 通道（monitor=%d）",
                                          config.monitorIndex);
    }

    auto gdi = std::make_unique<GdiDwmFallbackSource>();
    if (!gdi->initialize(config)) {
        DiagnosticLogger::instance().log(DiagnosticLogger::Level::Error,
                                         "GDI/DWM 视频源初始化失败，录制会话无法建立视频通道");
        return nullptr;
    }
    return gdi;
}

VideoSourceKind VideoSourceFactory::kindOf(const IVideoSource* source) {
    if (dynamic_cast<const NullVideoSource*>(source) != nullptr) {
        return VideoSourceKind::Null;
    }
    if (dynamic_cast<const DxgiWindowFollowSource*>(source) != nullptr) {
        return VideoSourceKind::DxgiWindowFollow;
    }
    if (dynamic_cast<const DxgiFullScreenSource*>(source) != nullptr) {
        return VideoSourceKind::DxgiDesktopDuplication;
    }
    if (dynamic_cast<const GdiDwmFallbackSource*>(source) != nullptr) {
        return VideoSourceKind::GdiFallback;
    }
    if (dynamic_cast<const WgcWindowSource*>(source) != nullptr) {
        return VideoSourceKind::WgcWindowCapture;
    }
    return VideoSourceKind::Null;
}

}  // namespace wpsrecorder::core
