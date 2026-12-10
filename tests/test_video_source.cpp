// M1-S2 Step 2 单元测试：跨代视频源（DXGI / GDI-DWM / Null）与工厂降级路由。

#include <gtest/gtest.h>
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

#include "common/SystemProbe.h"
#include "source/DxgiFullScreenSource.h"
#include "source/DxgiWindowFollowSource.h"
#include "source/GdiDwmFallbackSource.h"
#include "source/NullVideoSource.h"
#include "source/VideoSourceFactory.h"
#include "source/WgcWindowSource.h"

namespace {

using wpsrecorder::core::AdapterLuid;
using wpsrecorder::core::DxgiFullScreenSource;
using wpsrecorder::core::DxgiWindowFollowSource;
using wpsrecorder::core::GdiDwmFallbackSource;
using wpsrecorder::core::NullVideoSource;
using wpsrecorder::core::RectI;
using wpsrecorder::core::SourceConfig;
using wpsrecorder::core::VideoFrame;
using wpsrecorder::core::VideoSourceFactory;
using wpsrecorder::core::VideoSourceKind;
using wpsrecorder::core::WgcWindowSource;

DWORD currentGdiObjectCount() {
    return GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
}

TEST(TSrc001Dxgi, ExposesGpuTextureAndAdapterLuid) {
    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin81OrGreater) {
        GTEST_SKIP() << "Win7 无 IDXGIOutput1，按设计走 GDI/DWM 降级通道";
    }

    SourceConfig config;
    DxgiFullScreenSource source;
    if (!source.initialize(config)) {
        GTEST_SKIP() << "当前会话不支持桌面复制（无头会话/远程桌面/基础显示驱动），由工厂自动降级 GDI";
    }
    ASSERT_TRUE(source.start());
    EXPECT_TRUE(source.supportsGpuTexture()) << "DXGI 源必须声明支持 GPU 纹理";
    const AdapterLuid luid = source.adapterLuid();
    EXPECT_TRUE(luid.isValid()) << "DXGI 源必须返回有效 AdapterLuid";
    EXPECT_GT(source.nativeSize().width, 0);
    EXPECT_GT(source.nativeSize().height, 0);

    VideoFrame frame;
    ASSERT_TRUE(source.acquireFrame(frame, 1000)) << "首帧采集失败（桌面可能长时间无变化）";
    EXPECT_EQ(frame.width, source.nativeSize().width);
    EXPECT_EQ(frame.height, source.nativeSize().height);
    EXPECT_NE(frame.data[0], nullptr);
    source.stop();
}

TEST(TSrc001Dxgi, CapturesSingleMonitorRegionViaGpuCrop) {
    // 区域录屏走 DXGI GPU 裁剪：staging 与输出帧尺寸等于选区，且采到的是选区内的真实像素
    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin81OrGreater) {
        GTEST_SKIP() << "Win7 无 IDXGIOutput1，区域采集按设计回退 GDI";
    }

    // 纯色置顶窗口覆盖选区，保证桌面有真实内容（仅指针帧会被 DXGI 源跳过）
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hbrBackground = CreateSolidBrush(RGB(30, 160, 220));
    windowClass.lpszClassName = L"WpsRecorderDxgiRegionTest";
    ASSERT_NE(RegisterClassExW(&windowClass), static_cast<ATOM>(0));
    HWND hwnd = CreateWindowExW(0, windowClass.lpszClassName, L"DxgiRegionTarget", WS_POPUP, 0, 0, 640, 480, nullptr,
                                nullptr, windowClass.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 640, 480, SWP_SHOWWINDOW);
    UpdateWindow(hwnd);

    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    SourceConfig config;
    config.region = RectI{40, 40, kWidth, kHeight};
    DxgiFullScreenSource source;
    if (!source.initialize(config)) {
        DestroyWindow(hwnd);
        UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
        DeleteObject(windowClass.hbrBackground);
        GTEST_SKIP() << "当前会话不支持桌面复制，或选区跨屏（工厂会回退 GDI/DWM）";
    }
    EXPECT_EQ(source.nativeSize().width, kWidth) << "区域模式 staging/输出尺寸必须等于选区";
    EXPECT_EQ(source.nativeSize().height, kHeight);
    ASSERT_TRUE(source.start());

    // 制造桌面变化：移动窗口迫使桌面提交新帧（AccumulatedFrames=0 的纯指针帧应被跳过）
    for (int step = 0; step < 3; ++step) {
        SetWindowPos(hwnd, HWND_TOPMOST, step * 4, 0, 640, 480, SWP_SHOWWINDOW);
        Sleep(80);
    }

    VideoFrame frame;
    const bool acquired = source.acquireFrame(frame, 3000);
    std::size_t coloredSamples = 0;
    if (acquired) {
        for (int row = 0; row < frame.height; row += 4) {
            const auto* rowBytes = frame.data[0] + static_cast<std::size_t>(row) * frame.linesize[0];
            for (int column = 0; column < frame.width; column += 4) {
                const auto* pixel = rowBytes + static_cast<std::size_t>(column) * 4;
                if (pixel[0] > 150 && pixel[1] > 80 && pixel[2] < 120) {
                    ++coloredSamples;
                }
            }
        }
    }
    source.stop();
    DestroyWindow(hwnd);
    UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    DeleteObject(windowClass.hbrBackground);

    ASSERT_TRUE(acquired) << "区域裁剪帧采集失败";
    EXPECT_EQ(frame.width, kWidth);
    EXPECT_EQ(frame.height, kHeight);
    ASSERT_NE(frame.data[0], nullptr);
    EXPECT_GT(coloredSamples, 0) << "DXGI GPU 裁剪输出不含选区内的窗口纯色，疑似 srcBox 偏移错误";
}

TEST(TSrc001Dxgi, Unrotates90And270PortraitCropCorrectly) {
    // 副屏竖屏旋转还原：合成横屏扫描纹理（每像素编码纹理坐标），
    // 验证 90/180/270 解旋后 dst(ox,oy) 精确对应桌面坐标 (cropX+ox, cropY+oy)
    constexpr int kTexWidth = 1920;
    constexpr int kTexHeight = 1080;
    std::vector<std::uint8_t> texture(static_cast<std::size_t>(kTexWidth) * kTexHeight * 4u);
    for (int ty = 0; ty < kTexHeight; ++ty) {
        for (int tx = 0; tx < kTexWidth; ++tx) {
            const std::size_t offset = (static_cast<std::size_t>(ty) * kTexWidth + tx) * 4u;
            texture[offset + 0] = static_cast<std::uint8_t>(tx & 0xFF);
            texture[offset + 1] = static_cast<std::uint8_t>(ty & 0xFF);
            texture[offset + 2] = static_cast<std::uint8_t>(((tx >> 8) & 0x0F) | (((ty >> 8) & 0x0F) << 4));
            texture[offset + 3] = 0xFF;
        }
    }
    const auto decodeX = [](const std::uint8_t* pixel) {
        return static_cast<int>(pixel[0]) | ((static_cast<int>(pixel[2]) & 0x0F) << 8);
    };
    const auto decodeY = [](const std::uint8_t* pixel) {
        return static_cast<int>(pixel[1]) | (((static_cast<int>(pixel[2]) >> 4) & 0x0F) << 8);
    };
    constexpr int kCropX = 100;
    constexpr int kCropY = 200;
    constexpr int kCropW = 640;
    constexpr int kCropH = 480;

    struct RotationCase {
        DXGI_MODE_ROTATION rotation = DXGI_MODE_ROTATION_IDENTITY;
        int desktopWidth = 0;
        int desktopHeight = 0;
        bool expectIdentityDueToDriver = false;
    };
    const RotationCase cases[] = {
        {DXGI_MODE_ROTATION_ROTATE90, 1080, 1920, false},
        {DXGI_MODE_ROTATION_ROTATE180, 1920, 1080, false},
        {DXGI_MODE_ROTATION_ROTATE270, 1080, 1920, false},
        // 已提前旋正的虚拟显示驱动：纹理宽高与桌面一致时按恒等处理
        {DXGI_MODE_ROTATION_ROTATE90, 1920, 1080, true},
    };

    for (const RotationCase& testCase : cases) {
        int boxX = 0, boxY = 0, boxW = 0, boxH = 0;
        DXGI_MODE_ROTATION effective = DXGI_MODE_ROTATION_IDENTITY;
        DxgiFullScreenSource::computeTextureCropBox(testCase.desktopWidth, testCase.desktopHeight, kTexWidth,
                                                    kTexHeight, testCase.rotation, kCropX, kCropY, kCropW, kCropH,
                                                    boxX, boxY, boxW, boxH, effective);
        if (testCase.expectIdentityDueToDriver) {
            ASSERT_EQ(effective, DXGI_MODE_ROTATION_IDENTITY) << "宽高一致时应回退恒等旋转";
        } else {
            ASSERT_EQ(effective, testCase.rotation);
        }
        ASSERT_GE(boxX, 0);
        ASSERT_GE(boxY, 0);
        ASSERT_LE(boxX + boxW, kTexWidth);
        ASSERT_LE(boxY + boxH, kTexHeight);

        std::vector<std::uint8_t> source(static_cast<std::size_t>(boxW) * boxH * 4u);
        for (int row = 0; row < boxH; ++row) {
            const std::size_t srcOffset = (static_cast<std::size_t>(boxY + row) * kTexWidth + boxX) * 4u;
            std::memcpy(source.data() + static_cast<std::size_t>(row) * boxW * 4u, texture.data() + srcOffset,
                        static_cast<std::size_t>(boxW) * 4u);
        }
        std::vector<std::uint8_t> output(static_cast<std::size_t>(kCropW) * kCropH * 4u, 0);
        DxgiFullScreenSource::copyAndUnrotateBgra(source.data(), boxW * 4, boxW, boxH, effective, output.data(),
                                                  kCropW * 4, kCropW, kCropH);

        int mismatches = 0;
        for (int oy = 0; oy < kCropH && mismatches == 0; ++oy) {
            for (int ox = 0; ox < kCropW; ++ox) {
                const std::uint8_t* pixel = output.data() + (static_cast<std::size_t>(oy) * kCropW + ox) * 4u;
                const int desktopX = kCropX + ox;
                const int desktopY = kCropY + oy;
                int expectedTx = desktopX;
                int expectedTy = desktopY;
                if (!testCase.expectIdentityDueToDriver) {
                    switch (testCase.rotation) {
                        case DXGI_MODE_ROTATION_ROTATE90:
                            expectedTx = desktopY;
                            expectedTy = kTexHeight - 1 - desktopX;
                            break;
                        case DXGI_MODE_ROTATION_ROTATE180:
                            expectedTx = kTexWidth - 1 - desktopX;
                            expectedTy = kTexHeight - 1 - desktopY;
                            break;
                        case DXGI_MODE_ROTATION_ROTATE270:
                            expectedTx = kTexWidth - 1 - desktopY;
                            expectedTy = desktopX;
                            break;
                        default:
                            break;
                    }
                }
                if (decodeX(pixel) != expectedTx || decodeY(pixel) != expectedTy) {
                    ++mismatches;
                    ADD_FAILURE() << "rotation=" << static_cast<int>(testCase.rotation) << " dst(" << ox << "," << oy
                                  << ") 解码纹理坐标 (" << decodeX(pixel) << "," << decodeY(pixel) << ") != 期望 ("
                                  << expectedTx << "," << expectedTy << ")";
                    break;
                }
            }
        }
        EXPECT_EQ(mismatches, 0);
    }
}

TEST(TSrc001Dxgi, FactoryFallsBackToGdiOnWin7OrForcedMode) {
    SourceConfig config;
    config.forceGdiFallback = true;
    auto forced = VideoSourceFactory::create(config, false);
    ASSERT_NE(forced, nullptr);
    EXPECT_EQ(VideoSourceFactory::kindOf(forced.get()), VideoSourceKind::GdiFallback)
        << "forceGdiFallback 必须强制走 GDI 通道";

    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin81OrGreater) {
        SourceConfig autoConfig;
        auto automatic = VideoSourceFactory::create(autoConfig, false);
        ASSERT_NE(automatic, nullptr);
        EXPECT_EQ(VideoSourceFactory::kindOf(automatic.get()), VideoSourceKind::GdiFallback)
            << "Win7 环境必须自动回退 GDI";
    }
}

// 静止桌面：极短超时下首帧必须由 GDI 兜底立即产出，而不是等待 500ms 或返回空帧
TEST(TDxgi003StaticDesktopFirstFrame, ShortTimeoutStillYieldsRealBgraFrame) {
    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin81OrGreater) {
        GTEST_SKIP() << "Win7 无 IDXGIOutput1，按设计走 GDI 源";
    }
    SourceConfig config;
    config.region = RectI{0, 0, 320, 240};
    DxgiFullScreenSource source;
    if (!source.initialize(config)) {
        GTEST_SKIP() << "当前环境无法创建 DXGI 桌面复制（独占全屏/远程桌面等）";
    }
    ASSERT_TRUE(source.start());
    VideoFrame frame;
    const ULONGLONG begin = GetTickCount64();
    const bool acquired = source.acquireFrame(frame, 10);
    const ULONGLONG elapsed = GetTickCount64() - begin;
    source.stop();

    ASSERT_TRUE(acquired) << "静止桌面首帧必须立即产出";
    EXPECT_EQ(frame.format, wpsrecorder::core::PixelFormat::Bgra32);
    EXPECT_NE(frame.data[0], nullptr);
    EXPECT_EQ(frame.width, 320);
    EXPECT_EQ(frame.height, 240);
    EXPECT_LT(elapsed, 500u) << "不得退化为长时间空等";
}

TEST(TSrc004Gdi, CapturesRegionWithExactSizeAndZeroHandleLeak) {
    const DWORD handlesBefore = currentGdiObjectCount();
    {
        SourceConfig config;
        config.region = RectI{40, 40, 320, 240};
        config.forceGdiFallback = true;
        GdiDwmFallbackSource source;
        ASSERT_TRUE(source.initialize(config));
        EXPECT_EQ(source.nativeSize().width, 320);
        EXPECT_EQ(source.nativeSize().height, 240);
        ASSERT_TRUE(source.start());

        // GDI DC/DIB 在采集线程首次 acquire 时惰性创建：先取一帧预热，再验证逐帧零新增
        VideoFrame warmup;
        ASSERT_TRUE(source.acquireFrame(warmup, 0));
        const DWORD handlesAfterInit = currentGdiObjectCount();
        for (int index = 0; index < 90; ++index) {
            VideoFrame frame;
            ASSERT_TRUE(source.acquireFrame(frame, 0)) << "第 " << index << " 帧采集失败";
            EXPECT_EQ(frame.width, 320);
            EXPECT_EQ(frame.height, 240);
            EXPECT_EQ(frame.linesize[0], 320 * 4) << "自顶向下 BGRA 行宽必须等于 width*4";
            ASSERT_NE(frame.data[0], nullptr);
        }
        EXPECT_EQ(currentGdiObjectCount(), handlesAfterInit) << "逐帧采集期间严禁新建任何 GDI 对象";
        source.stop();
    }
    EXPECT_EQ(currentGdiObjectCount(), handlesBefore) << "采集 90 帧前后 GDI 对象计数差值必须为 0";
}

TEST(TSrc004Gdi, CapturesRegionPixelsMatchingDesktop) {
    // 区域采集回归：输出必须与桌面同一物理矩形的真实像素一致，杜绝“尺寸对但全黑”
    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    const RectI region{0, 0, kWidth, kHeight};

    SourceConfig config;
    config.region = region;
    config.forceGdiFallback = true;
    GdiDwmFallbackSource source;
    ASSERT_TRUE(source.initialize(config));
    ASSERT_TRUE(source.start());
    VideoFrame frame;
    ASSERT_TRUE(source.acquireFrame(frame, 0));
    ASSERT_EQ(frame.width, kWidth);
    ASSERT_EQ(frame.height, kHeight);
    ASSERT_NE(frame.data[0], nullptr);

    HDC screen = GetDC(nullptr);
    ASSERT_NE(screen, nullptr);
    HDC memory = CreateCompatibleDC(screen);
    ASSERT_NE(memory, nullptr);
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = kWidth;
    info.bmiHeader.biHeight = -kHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    ASSERT_NE(dib, nullptr);
    ASSERT_NE(bits, nullptr);
    HBITMAP old = static_cast<HBITMAP>(SelectObject(memory, dib));
    ASSERT_TRUE(BitBlt(memory, 0, 0, kWidth, kHeight, screen, region.x, region.y, SRCCOPY | CAPTUREBLT));

    const auto* reference = static_cast<const std::uint8_t*>(bits);
    const auto* captured = frame.data[0];
    std::size_t nonZeroBytes = 0;
    std::size_t differingPixels = 0;
    for (int row = 0; row < kHeight; ++row) {
        const auto* referenceRow = reference + static_cast<std::size_t>(row) * kWidth * 4;
        const auto* capturedRow = captured + static_cast<std::size_t>(row) * frame.linesize[0];
        for (int column = 0; column < kWidth; ++column) {
            const std::size_t offset = static_cast<std::size_t>(column) * 4;
            if (referenceRow[offset] != 0 || referenceRow[offset + 1] != 0 || referenceRow[offset + 2] != 0) {
                ++nonZeroBytes;
            }
            if (referenceRow[offset] != capturedRow[offset] || referenceRow[offset + 1] != capturedRow[offset + 1] ||
                referenceRow[offset + 2] != capturedRow[offset + 2]) {
                ++differingPixels;
            }
        }
    }
    const double totalPixels = static_cast<double>(kWidth) * kHeight;
    SelectObject(memory, old);
    DeleteObject(dib);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    source.stop();

    ASSERT_GT(nonZeroBytes, 0) << "桌面参考区域本身全黑（无头会话），无法判定";
    EXPECT_LT(static_cast<double>(differingPixels) / totalPixels, 0.02)
        << "区域采集像素与桌面参考不一致，疑似 BitBlt 源偏移/裁剪错误";
}

TEST(TSrc004Gdi, CapturesRegionFromWorkerThreadNotBlack) {
    // 回归：GDI 句柄线程归属 —— 初始化在主线程、采集在工作线程时必须仍然采到真实像素（不得黑屏）
    SourceConfig config;
    config.region = RectI{0, 0, 320, 240};
    config.forceGdiFallback = true;
    GdiDwmFallbackSource source;
    ASSERT_TRUE(source.initialize(config));
    ASSERT_TRUE(source.start());

    bool acquired = false;
    int width = 0;
    int height = 0;
    std::size_t nonZeroSamples = 0;
    std::thread worker([&]() {
        VideoFrame frame;
        acquired = source.acquireFrame(frame, 0);
        if (acquired) {
            width = frame.width;
            height = frame.height;
            const std::size_t bytes =
                static_cast<std::size_t>(frame.linesize[0]) * static_cast<std::size_t>(frame.height);
            for (std::size_t offset = 0; offset < bytes; offset += 1013) {
                if (frame.data[0][offset] != 0) {
                    ++nonZeroSamples;
                }
            }
        }
        source.stop();  // 必须在采集线程释放 DC/DIB
    });
    worker.join();

    EXPECT_TRUE(acquired) << "跨线程采集返回失败（DC 句柄跨线程失效）";
    EXPECT_EQ(width, 320);
    EXPECT_EQ(height, 240);
    EXPECT_GT(nonZeroSamples, 0) << "跨线程采集到全黑缓冲";
}

TEST(TSrc004Gdi, CapturesTargetWindowViaPrintWindowNotBlack) {
    // 窗口模式：SourceConfig::targetWindow 应锁定 HWND 并通过 PrintWindow 采到窗口真实内容
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hbrBackground = CreateSolidBrush(RGB(30, 160, 220));
    windowClass.lpszClassName = L"WpsRecorderWindowCaptureTest";
    const ATOM atom = RegisterClassExW(&windowClass);
    ASSERT_NE(atom, static_cast<ATOM>(0));
    HWND hwnd = CreateWindowExW(0, windowClass.lpszClassName, L"CaptureTarget", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                120, 120, 360, 260, nullptr, nullptr, windowClass.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    SourceConfig config;
    config.targetWindow = hwnd;
    config.forceGdiFallback = true;
    GdiDwmFallbackSource source;
    ASSERT_TRUE(source.initialize(config));
    EXPECT_GT(source.nativeSize().width, 0);
    EXPECT_GT(source.nativeSize().height, 0);
    ASSERT_TRUE(source.start());
    VideoFrame frame;
    ASSERT_TRUE(source.acquireFrame(frame, 0));

    std::size_t coloredSamples = 0;
    for (int row = 0; row < frame.height; row += 4) {
        const auto* rowBytes = frame.data[0] + static_cast<std::size_t>(row) * frame.linesize[0];
        for (int column = 0; column < frame.width; column += 4) {
            const auto* pixel = rowBytes + static_cast<std::size_t>(column) * 4;
            if (pixel[0] > 150 && pixel[1] > 80 && pixel[2] < 120) {
                ++coloredSamples;
            }
        }
    }
    source.stop();
    DestroyWindow(hwnd);
    UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    DeleteObject(windowClass.hbrBackground);
    EXPECT_GT(coloredSamples, 0) << "PrintWindow 采集目标窗口为全黑或颜色不符";
}

TEST(TSrc004WindowFollow, FollowsMovingWindowAndProducesNonBlackFrame) {
    // DXGI 窗口跟随兜底：普通权限下从桌面复制裁剪窗口真实像素，窗口移动后仍持续跟随
    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin81OrGreater) {
        GTEST_SKIP() << "Win7 无桌面复制，按设计走 GDI 窗口矩形兜底";
    }

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = DefWindowProcW;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hbrBackground = CreateSolidBrush(RGB(30, 160, 220));
    windowClass.lpszClassName = L"WpsRecorderFollowTarget";
    ASSERT_NE(RegisterClassExW(&windowClass), static_cast<ATOM>(0));
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, windowClass.lpszClassName, L"FollowTarget", WS_POPUP, 200, 200, 480,
                                360, nullptr, nullptr, windowClass.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);
    SetWindowPos(hwnd, HWND_TOPMOST, 200, 200, 480, 360, SWP_SHOWWINDOW);
    UpdateWindow(hwnd);
    Sleep(120);

    SourceConfig config;
    config.targetWindow = hwnd;
    DxgiWindowFollowSource source;
    if (!source.initialize(config)) {
        DestroyWindow(hwnd);
        UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
        DeleteObject(windowClass.hbrBackground);
        GTEST_SKIP() << "当前会话不支持桌面复制（无头会话/远程桌面/基础显示驱动），工厂会回退 GDI";
    }
    EXPECT_GT(source.nativeSize().width, 0);
    EXPECT_GT(source.nativeSize().height, 0);
    EXPECT_FALSE(source.supportsGpuTexture()) << "跟随源输出 CPU 画布，不得声明 GPU 纹理";
    ASSERT_TRUE(source.start());

    const auto countTargetSamples = [](const VideoFrame& frame) {
        std::size_t samples = 0;
        for (int row = 0; row < frame.height; row += 4) {
            const auto* rowBytes = frame.data[0] + static_cast<std::size_t>(row) * frame.linesize[0];
            for (int column = 0; column < frame.width; column += 4) {
                const auto* pixel = rowBytes + static_cast<std::size_t>(column) * 4;
                if (pixel[0] > 150 && pixel[1] > 80 && pixel[2] < 120) {
                    ++samples;
                }
            }
        }
        return samples;
    };

    // 移动窗口制造桌面提交，循环等待首帧进入桌面复制队列
    VideoFrame frame;
    bool acquired = false;
    for (int attempt = 0; attempt < 6 && !acquired; ++attempt) {
        SetWindowPos(hwnd, HWND_TOPMOST, 200 + attempt * 8, 200, 480, 360, SWP_SHOWWINDOW);
        acquired = source.acquireFrame(frame, 500);
    }
    ASSERT_TRUE(acquired) << "桌面复制窗口跟随首帧采集失败";
    EXPECT_EQ(frame.width, source.nativeSize().width);
    EXPECT_EQ(frame.height, source.nativeSize().height);
    EXPECT_GT(countTargetSamples(frame), 0) << "跟随输出未包含目标窗口纯色像素";

    // 移动窗口：必须跟随到新位置继续裁剪窗口自身像素，而不是锁定初始矩形
    SetWindowPos(hwnd, HWND_TOPMOST, 360, 300, 480, 360, SWP_SHOWWINDOW);
    Sleep(150);
    VideoFrame moved;
    bool movedAcquired = false;
    for (int attempt = 0; attempt < 6 && !movedAcquired; ++attempt) {
        movedAcquired = source.acquireFrame(moved, 500);
    }
    const std::size_t movedSamples = movedAcquired ? countTargetSamples(moved) : 0;
    source.stop();
    DestroyWindow(hwnd);
    UnregisterClassW(windowClass.lpszClassName, windowClass.hInstance);
    DeleteObject(windowClass.hbrBackground);

    ASSERT_TRUE(movedAcquired) << "窗口移动后跟随采集失败";
    EXPECT_EQ(moved.width, frame.width) << "输出画布尺寸必须全程恒定";
    EXPECT_GT(movedSamples, 0) << "窗口移动后跟随输出丢失目标窗口像素";
}

TEST(TSrc001Wgc, CapturesOccludedWindowContent) {
    // 窗口模式真捕获：WGC 必须在目标窗口被其它置顶窗口完全遮挡时仍采到自身内容
    const auto osVersion = wpsrecorder::common::SystemProbe::detectOsVersion();
    if (!osVersion.isWin10_1903OrGreater) {
        GTEST_SKIP() << "Win10 1903 以下无 Windows.Graphics.Capture，按设计回退 GDI/DWM";
    }

    WNDCLASSEXW targetClass = {};
    targetClass.cbSize = sizeof(targetClass);
    targetClass.lpfnWndProc = DefWindowProcW;
    targetClass.hInstance = GetModuleHandleW(nullptr);
    targetClass.hbrBackground = CreateSolidBrush(RGB(30, 160, 220));
    targetClass.lpszClassName = L"WpsRecorderWgcTarget";
    ASSERT_NE(RegisterClassExW(&targetClass), static_cast<ATOM>(0));
    HWND target = CreateWindowExW(0, targetClass.lpszClassName, L"WgcTarget", WS_POPUP, 80, 80, 480, 360, nullptr,
                                  nullptr, targetClass.hInstance, nullptr);
    ASSERT_NE(target, nullptr);
    SetWindowPos(target, HWND_TOPMOST, 80, 80, 480, 360, SWP_SHOWWINDOW);
    UpdateWindow(target);
    Sleep(150);

    SourceConfig config;
    config.targetWindow = target;
    WgcWindowSource source;
    if (!source.initialize(config)) {
        DestroyWindow(target);
        UnregisterClassW(targetClass.lpszClassName, targetClass.hInstance);
        DeleteObject(targetClass.hbrBackground);
        GTEST_SKIP() << "当前系统/会话不支持 WGC（远程桌面、捕获策略禁用或 API 缺失），工厂会回退 GDI/DWM";
    }
    EXPECT_GT(source.nativeSize().width, 0);
    EXPECT_GT(source.nativeSize().height, 0);
    ASSERT_TRUE(source.start());
    VideoFrame warmup;
    source.acquireFrame(warmup, 500);  // 预热：等待首帧进入帧池

    // 全屏纯色置顶遮挡窗口：若回退成 BitBlt 抓桌面，画面会变成遮挡色
    WNDCLASSEXW coverClass = {};
    coverClass.cbSize = sizeof(coverClass);
    coverClass.lpfnWndProc = DefWindowProcW;
    coverClass.hInstance = GetModuleHandleW(nullptr);
    coverClass.hbrBackground = CreateSolidBrush(RGB(220, 40, 40));
    coverClass.lpszClassName = L"WpsRecorderWgcCover";
    ASSERT_NE(RegisterClassExW(&coverClass), static_cast<ATOM>(0));
    HWND cover = CreateWindowExW(0, coverClass.lpszClassName, L"WgcCover", WS_POPUP, 0, 0, 1600, 1000, nullptr,
                                 nullptr, coverClass.hInstance, nullptr);
    ASSERT_NE(cover, nullptr);
    SetWindowPos(cover, HWND_TOPMOST, 0, 0, 1600, 1000, SWP_SHOWWINDOW);
    UpdateWindow(cover);
    Sleep(300);

    VideoFrame frame;
    const bool acquired = source.acquireFrame(frame, 3000);
    std::size_t targetSamples = 0;
    std::size_t coverSamples = 0;
    if (acquired) {
        for (int row = 0; row < frame.height; row += 4) {
            const auto* rowBytes = frame.data[0] + static_cast<std::size_t>(row) * frame.linesize[0];
            for (int column = 0; column < frame.width; column += 4) {
                const auto* pixel = rowBytes + static_cast<std::size_t>(column) * 4;
                if (pixel[0] > 150 && pixel[1] > 80 && pixel[2] < 120) {
                    ++targetSamples;
                } else if (pixel[2] > 150 && pixel[1] < 120 && pixel[0] < 120) {
                    ++coverSamples;
                }
            }
        }
    }
    source.stop();
    DestroyWindow(cover);
    DestroyWindow(target);
    UnregisterClassW(coverClass.lpszClassName, coverClass.hInstance);
    UnregisterClassW(targetClass.lpszClassName, targetClass.hInstance);
    DeleteObject(coverClass.hbrBackground);
    DeleteObject(targetClass.hbrBackground);

    ASSERT_TRUE(acquired) << "WGC 遮挡场景采集失败";
    EXPECT_GT(targetSamples, 0) << "WGC 输出未包含目标窗口自身内容";
    EXPECT_EQ(coverSamples, 0) << "WGC 输出混入了前景遮挡窗口像素（疑似回退到抓桌面）";
}

TEST(TSrc004Gdi, CapturesFullMonitorAndReportsNativeSize) {
    SourceConfig config;
    config.monitorIndex = 0;
    GdiDwmFallbackSource source;
    ASSERT_TRUE(source.initialize(config));
    const auto size = source.nativeSize();
    EXPECT_GT(size.width, 0);
    EXPECT_GT(size.height, 0);
    EXPECT_FALSE(source.supportsGpuTexture());

    ASSERT_TRUE(source.start());
    VideoFrame frame;
    ASSERT_TRUE(source.acquireFrame(frame, 0));
    EXPECT_EQ(frame.width, size.width);
    EXPECT_EQ(frame.height, size.height);
    EXPECT_EQ(frame.linesize[0], size.width * 4);
    EXPECT_NE(frame.data[0], nullptr);
    source.stop();
}

TEST(TSrc006Null, CreatesNoGdiHandlesAndProducesNoFrames) {
    const DWORD handlesBefore = currentGdiObjectCount();
    {
        NullVideoSource source;
        SourceConfig config;
        ASSERT_TRUE(source.initialize(config));
        ASSERT_TRUE(source.start());
        EXPECT_EQ(source.nativeSize().width, 0);
        EXPECT_EQ(source.nativeSize().height, 0);
        EXPECT_FALSE(source.supportsGpuTexture());
        EXPECT_FALSE(source.adapterLuid().isValid());

        VideoFrame frame;
        EXPECT_FALSE(source.acquireFrame(frame, 10)) << "空视频源不得产出视频帧";
        EXPECT_EQ(frame.data[0], nullptr);
        source.stop();
    }
    EXPECT_EQ(currentGdiObjectCount(), handlesBefore);

    SourceConfig config;
    auto audioOnly = VideoSourceFactory::create(config, true);
    ASSERT_NE(audioOnly, nullptr);
    EXPECT_EQ(VideoSourceFactory::kindOf(audioOnly.get()), VideoSourceKind::Null);
}

// THdr001：IEEE754 half → float 解码（0 / 1 / 2 / -2 / 次正规 / Inf）
TEST(THdr001HalfDecode, DecodesCommonHalfValues) {
    EXPECT_FLOAT_EQ(DxgiFullScreenSource::halfToFloat(0x0000), 0.0f);
    EXPECT_FLOAT_EQ(DxgiFullScreenSource::halfToFloat(0x3C00), 1.0f);
    EXPECT_FLOAT_EQ(DxgiFullScreenSource::halfToFloat(0x4000), 2.0f);
    EXPECT_FLOAT_EQ(DxgiFullScreenSource::halfToFloat(0xC000), -2.0f);
    EXPECT_NEAR(DxgiFullScreenSource::halfToFloat(0x3555), 0.33325195f, 1e-6f);
    EXPECT_TRUE(std::isinf(DxgiFullScreenSource::halfToFloat(0x7C00)));
}

// THdr002：ACES Filmic + sRGB OETF 压缩高光，SDR 白点归一化不硬截断
TEST(THdr002ToneMapping, CompressesHighlightsWithoutHardClipping) {
    const float scale = 80.0f / 200.0f;  // 200nits SDR 白点
    EXPECT_EQ(DxgiFullScreenSource::toneMapScRgbToSrgbByte(0.0f, scale), 0);
    const int sdrWhite = DxgiFullScreenSource::toneMapScRgbToSrgbByte(1.0f, scale);
    EXPECT_GT(sdrWhite, 150);
    EXPECT_LT(sdrWhite, 230);
    const int highlight = DxgiFullScreenSource::toneMapScRgbToSrgbByte(5.0f, scale);
    EXPECT_GT(highlight, sdrWhite);
    EXPECT_LT(highlight, 255) << "高光必须被曲线压缩而非截断成纯白";
    EXPECT_LT(DxgiFullScreenSource::toneMapScRgbToSrgbByte(0.2f, scale), sdrWhite) << "亮度必须单调递增";
}

// THdr003：scRGB FP16（RGBA half）→ sRGB BGRA32 通道顺序与 Alpha 正确
TEST(THdr003Fp16Convert, WritesBgraChannelOrder) {
    // 2×1 像素：像素 0 纯红，像素 1 纯蓝（scRGB 线性 1.0 = 80nits）
    const std::uint16_t fp16[8] = {0x3C00, 0x0000, 0x0000, 0x3C00, 0x0000, 0x0000, 0x3C00, 0x3C00};
    std::uint8_t out[8] = {};
    DxgiFullScreenSource::convertScRgbFp16ToBgra8(fp16, 16, 2, 1, 200.0f, out, 8);
    EXPECT_EQ(out[0], 0);    // B
    EXPECT_EQ(out[1], 0);    // G
    EXPECT_GT(out[2], 150);  // R
    EXPECT_EQ(out[3], 255);  // A
    EXPECT_GT(out[4], 150);  // B
    EXPECT_EQ(out[5], 0);    // G
    EXPECT_EQ(out[6], 0);    // R
    EXPECT_EQ(out[7], 255);  // A
}

// THdr004：64 KB 预计算 LUT 与直接浮点换算逐值一致（最大误差 ≤ 1，8bit 完全等价）
TEST(THdr004LutMatchesDirectMath, PrecomputedTableMatchesDirectConversion) {
    const float nits = 200.0f;
    const float scale = 80.0f / nits;
    DxgiFullScreenSource source;
    source.ensureHdrLut(nits);

    constexpr int kPixels = 65536;
    std::vector<std::uint16_t> src(static_cast<std::size_t>(kPixels) * 4u, 0);
    for (int index = 0; index < kPixels; ++index) {
        const auto half = static_cast<std::uint16_t>(index);
        src[static_cast<std::size_t>(index) * 4u + 0] = half;
        src[static_cast<std::size_t>(index) * 4u + 1] = half;
        src[static_cast<std::size_t>(index) * 4u + 2] = half;
        src[static_cast<std::size_t>(index) * 4u + 3] = 0x3C00u;  // alpha 不参与查表
    }
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(kPixels) * 4u, 0);
    source.convertFp16RowToBgra(src.data(), dst.data(), kPixels);

    int worst = 0;
    for (int index = 0; index < kPixels; ++index) {
        const float linear = DxgiFullScreenSource::halfToFloat(static_cast<std::uint16_t>(index));
        if (!std::isfinite(linear)) {
            continue;  // Inf/NaN 走 LUT 的显式 0 兜底，直接公式本身无定义
        }
        const int expected = DxgiFullScreenSource::toneMapScRgbToSrgbByte(linear, scale);
        for (int channel = 0; channel < 3; ++channel) {
            const int diff = static_cast<int>(dst[static_cast<std::size_t>(index) * 4u + channel]) - expected;
            const int absDiff = diff < 0 ? -diff : diff;
            if (absDiff > worst) {
                worst = absDiff;
            }
        }
        EXPECT_EQ(dst[static_cast<std::size_t>(index) * 4u + 3], 255);
    }
    EXPECT_LE(worst, 1) << "LUT 与直接浮点换算必须 8bit 等价";
    // 极端值兜底：负 half 与 0 一律输出 0（HLG 溢出/无效像素不产生亮斑）
    const std::uint16_t negatives[4] = {0xC000u, 0x8000u, 0x0000u, 0xBC00u};
    std::uint8_t negativeOut[4] = {255, 255, 255, 255};
    source.convertFp16RowToBgra(negatives, negativeOut, 1);
    EXPECT_EQ(negativeOut[0], 0);
    EXPECT_EQ(negativeOut[1], 0);
    EXPECT_EQ(negativeOut[2], 0);
    EXPECT_EQ(negativeOut[3], 255);
}

}  // namespace
