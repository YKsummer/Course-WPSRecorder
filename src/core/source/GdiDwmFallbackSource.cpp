#include "source/GdiDwmFallbackSource.h"

#include <algorithm>
#include <cstring>

#include "common/DynamicApiLoader.h"

namespace wpsrecorder::core {
namespace {

constexpr DWORD kDwmwaExtendedFrameBounds = 9;
constexpr UINT kPwRenderFullContent = 0x00000002u;  // PW_RENDERFULLCONTENT，兼容 _WIN32_WINNT=0x0601
using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);

// 动态解析 DwmGetWindowAttribute，严守 GATE-03 零 Win8+ 静态导入
bool queryWindowBounds(HWND hwnd, RECT& outRect) {
    static const DwmGetWindowAttributeFn getter =
        wpsrecorder::common::DynamicApiLoader::resolve<DwmGetWindowAttributeFn>(L"dwmapi.dll",
                                                                               "DwmGetWindowAttribute");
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

struct MonitorSearch {
    int targetIndex = 0;
    int currentIndex = 0;
    RECT rect = {};
    bool found = false;
};

BOOL CALLBACK MonitorEnumProc(HMONITOR monitor, HDC monitorDc, LPRECT monitorRect, LPARAM userData) {
    (void)monitorDc;
    (void)monitorRect;
    auto* search = reinterpret_cast<MonitorSearch*>(userData);
    if (search->currentIndex != search->targetIndex) {
        ++search->currentIndex;
        return TRUE;
    }
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) {
        search->rect = info.rcMonitor;
        search->found = true;
    }
    return FALSE;
}

RectI virtualDesktopRect() {
    RectI rect;
    rect.x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    rect.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    rect.width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    rect.height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return rect;
}

// 把请求区域钳位到虚拟桌面合法边界内，越界部分直接裁掉
RectI clampToVirtualDesktop(const RectI& request) {
    const RectI desktop = virtualDesktopRect();
    const int left = std::max(request.x, desktop.x);
    const int top = std::max(request.y, desktop.y);
    const int right = std::min(request.x + request.width, desktop.x + desktop.width);
    const int bottom = std::min(request.y + request.height, desktop.y + desktop.height);
    if (right <= left || bottom <= top) {
        return RectI{};
    }
    RectI clamped;
    clamped.x = left;
    clamped.y = top;
    clamped.width = right - left;
    clamped.height = bottom - top;
    return clamped;
}

}  // namespace

GdiDwmFallbackSource::~GdiDwmFallbackSource() {
    releaseResources();
}

bool GdiDwmFallbackSource::initialize(const SourceConfig& config) {
    releaseResources();
    m_size = Size2i{};
    m_captureRect = RectI{};

    RECT monitorRect = {};
    m_targetWindow = static_cast<HWND>(config.targetWindow);
    m_hasValidFrame = false;
    m_bufferWidth = 0;
    m_bufferHeight = 0;
    m_contentOffsetX = 0;
    m_contentOffsetY = 0;
    if (m_targetWindow != nullptr) {
        // 单窗口录制：PrintWindow 必须按完整 GetWindowRect 尺寸渲染才能正确绘制客户区，
        // 再按 DWMWA_EXTENDED_FRAME_BOUNDS 相对 GetWindowRect 的偏移裁剪出无 DWM 阴影的输出
        if (!IsWindow(m_targetWindow)) {
            m_targetWindow = nullptr;
            return false;
        }
        RECT fullRect = {};
        if (!GetWindowRect(m_targetWindow, &fullRect)) {
            m_targetWindow = nullptr;
            return false;
        }
        RECT contentRect = {};
        if (!queryWindowBounds(m_targetWindow, contentRect)) {
            contentRect = fullRect;
        }
        m_bufferWidth = static_cast<int>(fullRect.right - fullRect.left);
        m_bufferHeight = static_cast<int>(fullRect.bottom - fullRect.top);
        if (m_bufferWidth <= 0 || m_bufferHeight <= 0) {
            m_targetWindow = nullptr;
            return false;
        }
        m_contentOffsetX = std::clamp(static_cast<int>(contentRect.left - fullRect.left), 0, m_bufferWidth - 1);
        m_contentOffsetY = std::clamp(static_cast<int>(contentRect.top - fullRect.top), 0, m_bufferHeight - 1);
        const int contentWidth =
            std::min(static_cast<int>(contentRect.right - contentRect.left), m_bufferWidth - m_contentOffsetX);
        const int contentHeight =
            std::min(static_cast<int>(contentRect.bottom - contentRect.top), m_bufferHeight - m_contentOffsetY);
        if (contentWidth <= 0 || contentHeight <= 0) {
            m_targetWindow = nullptr;
            return false;
        }
        m_captureRect.x = static_cast<int>(fullRect.left) + m_contentOffsetX;
        m_captureRect.y = static_cast<int>(fullRect.top) + m_contentOffsetY;
        m_captureRect.width = contentWidth;
        m_captureRect.height = contentHeight;
    } else if (config.region.width > 0 && config.region.height > 0) {
        m_captureRect = clampToVirtualDesktop(config.region);
    } else {
        MonitorSearch search;
        search.targetIndex = config.monitorIndex;
        EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&search));
        if (search.found) {
            monitorRect = search.rect;
        } else {
            const RectI desktop = virtualDesktopRect();
            monitorRect.left = desktop.x;
            monitorRect.top = desktop.y;
            monitorRect.right = desktop.x + desktop.width;
            monitorRect.bottom = desktop.y + desktop.height;
        }
        m_captureRect.x = monitorRect.left;
        m_captureRect.y = monitorRect.top;
        m_captureRect.width = monitorRect.right - monitorRect.left;
        m_captureRect.height = monitorRect.bottom - monitorRect.top;
    }

    if (m_captureRect.width <= 0 || m_captureRect.height <= 0) {
        return false;
    }

    // GDI 句柄线程归属：DC/DIB 延迟到采集线程首次 acquireFrame 时创建
    m_size.width = m_captureRect.width;
    m_size.height = m_captureRect.height;
    if (m_targetWindow == nullptr) {
        m_bufferWidth = m_size.width;
        m_bufferHeight = m_size.height;
        m_contentOffsetX = 0;
        m_contentOffsetY = 0;
    }
    m_initialized = true;
    return true;
}

bool GdiDwmFallbackSource::ensureThreadResources() {
    const DWORD currentThread = GetCurrentThreadId();
    if (m_resourceThreadId == currentThread && m_screenDc != nullptr && m_memDc != nullptr && m_dibBits != nullptr) {
        return true;
    }
    // 句柄属于其他线程（多为已退出的启动线程）时不可 ReleaseDC，只能放弃引用由系统回收
    m_screenDc = nullptr;
    m_memDc = nullptr;
    m_dib = nullptr;
    m_oldBitmap = nullptr;
    m_dibBits = nullptr;
    m_resourceThreadId = 0;

    m_screenDc = GetDC(nullptr);
    if (m_screenDc == nullptr) {
        return false;
    }
    m_memDc = CreateCompatibleDC(m_screenDc);
    if (m_memDc == nullptr) {
        ReleaseDC(nullptr, m_screenDc);
        m_screenDc = nullptr;
        return false;
    }
    if (!createBackBuffer(m_bufferWidth, m_bufferHeight)) {
        DeleteDC(m_memDc);
        m_memDc = nullptr;
        ReleaseDC(nullptr, m_screenDc);
        m_screenDc = nullptr;
        return false;
    }
    m_resourceThreadId = currentThread;
    return true;
}

bool GdiDwmFallbackSource::createBackBuffer(int width, int height) {
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    // 负高度 = 自顶向下 BGRA32，与 AV_PIX_FMT_BGRA 完全一致，杜绝倒立画面
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(m_memDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) {
        if (dib != nullptr) {
            DeleteObject(dib);
        }
        return false;
    }
    m_dib = dib;
    m_dibBits = bits;
    m_oldBitmap = static_cast<HBITMAP>(SelectObject(m_memDc, m_dib));
    return true;
}

bool GdiDwmFallbackSource::start() {
    m_running = m_initialized;
    return m_running;
}

void GdiDwmFallbackSource::stop() {
    m_running = false;
    // DC 必须在创建它的采集线程释放；启动线程调用 stop 时由采集线程收尾（见 RecorderEngine::recordingLoop）
    if (m_resourceThreadId != 0 && m_resourceThreadId == GetCurrentThreadId()) {
        releaseResources();
    }
}

bool GdiDwmFallbackSource::acquireFrame(VideoFrame& outFrame, int timeoutMs) {
    (void)timeoutMs;  // GDI 抓屏为同步调用，无超时语义
    if (!m_running) {
        return false;
    }
    if (!ensureThreadResources()) {
        return false;
    }
    if (m_targetWindow != nullptr) {
        if (!IsWindow(m_targetWindow)) {
            return false;
        }
        if (IsIconic(m_targetWindow)) {
            // 目标窗口最小化：保持上一帧，不黑屏不报错
            if (!m_hasValidFrame) {
                std::memset(m_dibBits, 0,
                            static_cast<std::size_t>(m_bufferWidth) * static_cast<std::size_t>(m_bufferHeight) * 4u);
            }
        } else {
            // 优先 PrintWindow(PW_RENDERFULLCONTENT)：支持 DWM/Chrome/Electron，且无视遮挡与窗口移动
            BOOL captured = PrintWindow(m_targetWindow, m_memDc, kPwRenderFullContent);
            if (!captured) {
                captured = PrintWindow(m_targetWindow, m_memDc, 0);
            }
            // 窗口模式绝不回退 BitBlt 抓前景桌面：否则会把遮挡窗口一并录进去；
            // 两种 PrintWindow 均失败时保持上一帧有效画面（从未成功过则保持黑帧）
            if (captured) {
                m_hasValidFrame = true;
            }
        }
    } else {
        // CAPTUREBLT 保证分层窗口（菜单/提示框）也被纳入采集；其重定向开销在 M2 通道 A 由 D3D11 零拷贝替代
        const BOOL blitted = BitBlt(m_memDc, 0, 0, m_size.width, m_size.height, m_screenDc, m_captureRect.x,
                                    m_captureRect.y, SRCCOPY);
        if (!blitted) {
            return false;
        }
        m_hasValidFrame = true;
    }

    const int outputStride = m_size.width * 4;
    const int bufferStride = m_bufferWidth * 4;
    const bool useCallerBuffer = outFrame.data[0] != nullptr && outFrame.linesize[0] >= outputStride &&
                                 outFrame.width == m_size.width && outFrame.height == m_size.height;
    auto* sourceBytes = static_cast<const std::uint8_t*>(m_dibBits);
    int sourceStride = bufferStride;
    if (m_targetWindow != nullptr) {
        // 窗口模式：跳过 DWM 阴影，取扩展边框在完整窗口 DIB 内的偏移作为输出起点
        sourceBytes += static_cast<std::size_t>(m_contentOffsetY) * static_cast<std::size_t>(bufferStride) +
                       static_cast<std::size_t>(m_contentOffsetX) * 4u;
    }

    outFrame.width = m_size.width;
    outFrame.height = m_size.height;
    outFrame.format = PixelFormat::Bgra32;
    outFrame.gpuTexture = nullptr;
    if (useCallerBuffer) {
        for (int row = 0; row < m_size.height; ++row) {
            std::memcpy(outFrame.data[0] + static_cast<std::size_t>(row) * static_cast<std::size_t>(outFrame.linesize[0]),
                        sourceBytes + static_cast<std::size_t>(row) * static_cast<std::size_t>(sourceStride),
                        static_cast<std::size_t>(outputStride));
        }
    } else {
        outFrame.data[0] = const_cast<std::uint8_t*>(sourceBytes);
        outFrame.linesize[0] = sourceStride;
    }
    return true;
}

bool GdiDwmFallbackSource::probeWindowNonBlack() {
    // 自建临时 DIB 试采一帧并步长采样：不依赖采集线程的 DC/DIB，也不留下跨线程 GDI 句柄
    if (!m_initialized || m_targetWindow == nullptr || IsWindow(m_targetWindow) == FALSE ||
        IsIconic(m_targetWindow) != FALSE) {
        return false;
    }
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        return false;
    }
    HDC memory = CreateCompatibleDC(screen);
    if (memory == nullptr) {
        ReleaseDC(nullptr, screen);
        return false;
    }
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = m_bufferWidth;
    info.bmiHeader.biHeight = -m_bufferHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib == nullptr || bits == nullptr) {
        if (dib != nullptr) {
            DeleteObject(dib);
        }
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return false;
    }
    HBITMAP oldBitmap = static_cast<HBITMAP>(SelectObject(memory, dib));

    // 首帧可能尚未刷新完成：最多试采 3 次（重试 2 次，间隔 15ms），
    // 任一次采到非全黑像素即放行第 2 层 PrintWindow 硬追踪，仅连续全黑才降级桌面跟随
    constexpr int kProbeAttempts = 3;
    constexpr DWORD kProbeRetryDelayMs = 15;
    const int stepX = std::max(1, m_size.width / 64);
    const int stepY = std::max(1, m_size.height / 64);
    bool nonBlack = false;
    for (int attempt = 0; attempt < kProbeAttempts && !nonBlack; ++attempt) {
        BOOL printed = PrintWindow(m_targetWindow, memory, kPwRenderFullContent);
        if (!printed) {
            printed = PrintWindow(m_targetWindow, memory, 0);
        }
        if (printed) {
            const auto* base = static_cast<const std::uint8_t*>(bits);
            for (int row = 0; row < m_size.height && !nonBlack; row += stepY) {
                const auto* rowBytes = base +
                                       static_cast<std::size_t>(m_contentOffsetY + row) *
                                           static_cast<std::size_t>(m_bufferWidth) * 4u +
                                       static_cast<std::size_t>(m_contentOffsetX) * 4u;
                for (int column = 0; column < m_size.width; column += stepX) {
                    const auto* pixel = rowBytes + static_cast<std::size_t>(column) * 4u;
                    if (pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 0) {
                        nonBlack = true;
                        break;
                    }
                }
            }
        }
        if (!nonBlack && attempt + 1 < kProbeAttempts) {
            Sleep(kProbeRetryDelayMs);
        }
    }

    SelectObject(memory, oldBitmap);
    DeleteObject(dib);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return nonBlack;
}

bool GdiDwmFallbackSource::initializeWindowRectFallback(const SourceConfig& config) {
    // Win7 最终兜底：窗口模式 GDI/DWM 抓取，跳过非黑探针，避免旧系统 PrintWindow 首帧延迟直接判死
    return config.targetWindow != nullptr && initialize(config);
}

void GdiDwmFallbackSource::releaseResources() {
    // DC/DIB 具有线程归属：只允许创建线程释放，跨线程直接放弃引用（进程退出由系统回收）
    const bool sameThread = m_resourceThreadId == 0 || m_resourceThreadId == GetCurrentThreadId();
    if (sameThread) {
        if (m_memDc != nullptr) {
            if (m_oldBitmap != nullptr) {
                SelectObject(m_memDc, m_oldBitmap);
                m_oldBitmap = nullptr;
            }
            if (m_dib != nullptr) {
                DeleteObject(m_dib);
                m_dib = nullptr;
            }
            DeleteDC(m_memDc);
            m_memDc = nullptr;
        }
        if (m_screenDc != nullptr) {
            ReleaseDC(nullptr, m_screenDc);
            m_screenDc = nullptr;
        }
    }
    m_screenDc = nullptr;
    m_memDc = nullptr;
    m_oldBitmap = nullptr;
    m_dib = nullptr;
    m_dibBits = nullptr;
    m_resourceThreadId = 0;
    m_targetWindow = nullptr;
    m_hasValidFrame = false;
    m_size = Size2i{};
    m_captureRect = RectI{};
    m_bufferWidth = 0;
    m_bufferHeight = 0;
    m_contentOffsetX = 0;
    m_contentOffsetY = 0;
    m_initialized = false;
    m_running = false;
}

}  // namespace wpsrecorder::core
