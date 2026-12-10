#include "source/DxgiWindowFollowSource.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "common/DynamicApiLoader.h"
#include "common/DiagnosticLogger.h"
#include "source/DxgiFullScreenSource.h"

namespace wpsrecorder::core {
namespace {

constexpr DWORD kDwmwaExtendedFrameBounds = 9;
constexpr int kAlignBytes = 32;
using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);

int alignUp(int value, int alignment) {
    if (value <= 0) {
        return 0;
    }
    return (value + alignment - 1) / alignment * alignment;
}

// 物理窗口矩形：优先 DWMWA_EXTENDED_FRAME_BOUNDS（剔除 DWM 阴影），失败回退 GetWindowRect。
// DwmGetWindowAttribute 动态解析，严守 GATE-03 零 Win8+ 静态导入。
bool queryWindowBounds(HWND hwnd, RECT& outRect) {
    static const DwmGetWindowAttributeFn getter =
        common::DynamicApiLoader::resolve<DwmGetWindowAttributeFn>(L"dwmapi.dll", "DwmGetWindowAttribute");
    if (getter != nullptr) {
        RECT bounds = {};
        if (SUCCEEDED(getter(hwnd, kDwmwaExtendedFrameBounds, &bounds, sizeof(bounds))) &&
            bounds.right > bounds.left && bounds.bottom > bounds.top) {
            outRect = bounds;
            return true;
        }
    }
    return GetWindowRect(hwnd, &outRect) != FALSE;
}

bool queryMonitorRect(HMONITOR monitor, RectI& outRect) {
    if (monitor == nullptr) {
        return false;
    }
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return false;
    }
    outRect.x = static_cast<int>(info.rcMonitor.left);
    outRect.y = static_cast<int>(info.rcMonitor.top);
    outRect.width = static_cast<int>(info.rcMonitor.right - info.rcMonitor.left);
    outRect.height = static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top);
    return outRect.width > 0 && outRect.height > 0;
}

}  // namespace

DxgiWindowFollowSource::DxgiWindowFollowSource() = default;

DxgiWindowFollowSource::~DxgiWindowFollowSource() {
    releaseAll();
}

AdapterLuid DxgiWindowFollowSource::adapterLuid() const {
    return m_desktop != nullptr ? m_desktop->adapterLuid() : AdapterLuid{};
}

bool DxgiWindowFollowSource::refreshWindowRect(RectI& outRect) const {
    HWND hwnd = static_cast<HWND>(m_targetWindow);
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        return false;
    }
    RECT bounds = {};
    if (!queryWindowBounds(hwnd, bounds)) {
        return false;
    }
    outRect.x = static_cast<int>(bounds.left);
    outRect.y = static_cast<int>(bounds.top);
    outRect.width = static_cast<int>(bounds.right - bounds.left);
    outRect.height = static_cast<int>(bounds.bottom - bounds.top);
    return outRect.width > 0 && outRect.height > 0;
}

bool DxgiWindowFollowSource::bindMonitor(HMONITOR monitor) {
    RectI monitorRect;
    if (!queryMonitorRect(monitor, monitorRect)) {
        return false;
    }
    // 以“整块显示器矩形”作为 DXGI 裁剪区域：底层据此选中包含它的 output 并输出整屏桌面，
    // 后续每帧由本类在 CPU 侧裁剪窗口矩形，避免每次窗口移动都重建 D3D11 设备与桌面复制
    SourceConfig desktopConfig;
    desktopConfig.region = monitorRect;
    auto desktop = std::make_unique<DxgiFullScreenSource>();
    if (!desktop->initialize(desktopConfig) || !desktop->start()) {
        return false;
    }
    if (m_desktop != nullptr) {
        m_desktop->stop();
    }
    m_desktop = std::move(desktop);
    m_monitor = monitor;
    m_monitorRect = monitorRect;
    return true;
}

bool DxgiWindowFollowSource::initialize(const SourceConfig& config) {
    releaseAll();
    HWND hwnd = static_cast<HWND>(config.targetWindow);
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE) {
        return false;
    }
    RECT initialRect = {};
    if (!queryWindowBounds(hwnd, initialRect)) {
        return false;
    }
    const int canvasWidth = static_cast<int>(initialRect.right - initialRect.left);
    const int canvasHeight = static_cast<int>(initialRect.bottom - initialRect.top);
    if (canvasWidth <= 0 || canvasHeight <= 0) {
        return false;
    }

    m_targetWindow = hwnd;
    m_size = Size2i{canvasWidth, canvasHeight};
    m_canvasStride = alignUp(canvasWidth * 4, kAlignBytes);
    m_canvasBytes = static_cast<std::size_t>(m_canvasStride) * static_cast<std::size_t>(canvasHeight);
    m_canvas = static_cast<std::uint8_t*>(_aligned_malloc(m_canvasBytes, kAlignBytes));
    if (m_canvas == nullptr) {
        releaseAll();
        return false;
    }
    std::memset(m_canvas, 0, m_canvasBytes);

    // 按窗口中心所在显示器初始化底层桌面复制；窗口拖动跨屏时在 acquireFrame 内自动重绑
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!bindMonitor(monitor)) {
        releaseAll();
        return false;
    }
    return true;
}

bool DxgiWindowFollowSource::start() {
    m_running = m_desktop != nullptr && m_desktop->start() && m_canvas != nullptr;
    return m_running;
}

void DxgiWindowFollowSource::stop() {
    m_running = false;
    if (m_desktop != nullptr) {
        m_desktop->stop();
    }
}

bool DxgiWindowFollowSource::acquireFrame(VideoFrame& outFrame, int timeoutMs) {
    if (!m_running || m_desktop == nullptr) {
        return false;
    }
    HWND hwnd = static_cast<HWND>(m_targetWindow);
    if (hwnd == nullptr || IsWindow(hwnd) == FALSE || IsIconic(hwnd) != FALSE) {
        // 窗口关闭或最小化：复用末帧有效画面，不黑屏不崩溃
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    RectI windowRect;
    if (!refreshWindowRect(windowRect)) {
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    // 跨显示器拖动：窗口中心进入新显示器时重新绑定桌面复制（失败则保留原绑定继续裁剪）
    const int centerX = windowRect.x + windowRect.width / 2;
    const int centerY = windowRect.y + windowRect.height / 2;
    HMONITOR monitor = MonitorFromPoint(POINT{centerX, centerY}, MONITOR_DEFAULTTONEAREST);
    if (monitor != nullptr && monitor != m_monitor && !bindMonitor(monitor)) {
        common::DiagnosticLogger::instance().log(common::DiagnosticLogger::Level::Warning,
                                                 "DXGI 窗口跟随切换显示器失败，继续使用原显示器绑定");
    }

    // 窗口矩形钳位到当前显示器物理边界，越界部分直接裁掉，严禁读取帧外内存
    RectI clipped;
    clipped.x = std::max(windowRect.x, m_monitorRect.x);
    clipped.y = std::max(windowRect.y, m_monitorRect.y);
    const int clippedRight = std::min(windowRect.x + windowRect.width, m_monitorRect.x + m_monitorRect.width);
    const int clippedBottom = std::min(windowRect.y + windowRect.height, m_monitorRect.y + m_monitorRect.height);
    if (clippedRight <= clipped.x || clippedBottom <= clipped.y) {
        return m_hasCachedFrame && fillOutput(outFrame);
    }
    clipped.width = clippedRight - clipped.x;
    clipped.height = clippedBottom - clipped.y;

    VideoFrame desktopFrame;
    if (!m_desktop->acquireFrame(desktopFrame, timeoutMs) || desktopFrame.data[0] == nullptr) {
        return m_hasCachedFrame && fillOutput(outFrame);
    }
    if (desktopFrame.width != m_monitorRect.width || desktopFrame.height != m_monitorRect.height) {
        return m_hasCachedFrame && fillOutput(outFrame);
    }

    // 恒定画布：窗口大于画布时居中裁剪，窗口小于画布时居中黑边填充
    const int copyWidth = std::min(clipped.width, m_size.width);
    const int copyHeight = std::min(clipped.height, m_size.height);
    const int sourceX = clipped.x - m_monitorRect.x + (clipped.width - copyWidth) / 2;
    const int sourceY = clipped.y - m_monitorRect.y + (clipped.height - copyHeight) / 2;
    const int targetX = (m_size.width - copyWidth) / 2;
    const int targetY = (m_size.height - copyHeight) / 2;
    if (copyWidth != m_size.width || copyHeight != m_size.height) {
        std::memset(m_canvas, 0, m_canvasBytes);
    }
    for (int row = 0; row < copyHeight; ++row) {
        std::memcpy(m_canvas + static_cast<std::size_t>(targetY + row) * static_cast<std::size_t>(m_canvasStride) +
                        static_cast<std::size_t>(targetX) * 4u,
                    desktopFrame.data[0] + static_cast<std::size_t>(sourceY + row) *
                                               static_cast<std::size_t>(desktopFrame.linesize[0]) +
                        static_cast<std::size_t>(sourceX) * 4u,
                    static_cast<std::size_t>(copyWidth) * 4u);
    }
    m_hasCachedFrame = true;
    return fillOutput(outFrame);
}

bool DxgiWindowFollowSource::fillOutput(VideoFrame& outFrame) {
    if (m_canvas == nullptr) {
        return false;
    }
    const int sourceStride = m_size.width * 4;
    const bool useCallerBuffer = outFrame.data[0] != nullptr && outFrame.linesize[0] >= sourceStride &&
                                 outFrame.width == m_size.width && outFrame.height == m_size.height;
    outFrame.width = m_size.width;
    outFrame.height = m_size.height;
    outFrame.format = PixelFormat::Bgra32;
    outFrame.gpuTexture = nullptr;
    if (useCallerBuffer) {
        for (int row = 0; row < m_size.height; ++row) {
            std::memcpy(outFrame.data[0] + static_cast<std::size_t>(row) * static_cast<std::size_t>(outFrame.linesize[0]),
                        m_canvas + static_cast<std::size_t>(row) * static_cast<std::size_t>(m_canvasStride),
                        static_cast<std::size_t>(sourceStride));
        }
    } else {
        outFrame.data[0] = m_canvas;
        outFrame.linesize[0] = m_canvasStride;
    }
    return true;
}

void DxgiWindowFollowSource::releaseAll() {
    m_running = false;
    m_hasCachedFrame = false;
    if (m_desktop != nullptr) {
        m_desktop->stop();
        m_desktop.reset();
    }
    if (m_canvas != nullptr) {
        _aligned_free(m_canvas);
        m_canvas = nullptr;
    }
    m_canvasStride = 0;
    m_canvasBytes = 0;
    m_targetWindow = nullptr;
    m_monitor = nullptr;
    m_monitorRect = RectI{};
    m_size = Size2i{};
}

}  // namespace wpsrecorder::core
