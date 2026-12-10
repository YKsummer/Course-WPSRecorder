// M1-S2 Step 3 单元测试：零 Qt 图层系统（图片水印脏标记、文字水印按需重绘、跨分辨率序列化）。

#include <gtest/gtest.h>
#include <windows.h>

#include <objbase.h>
#include <wincodec.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "layers/BaseVideoLayer.h"
#include "layers/CameraPipLayer.h"
#include "layers/CpuSurface.h"
#include "layers/CursorClickHighlightLayer.h"
#include "layers/ICompositorLayer.h"
#include "layers/ImageWatermarkLayer.h"
#include "layers/TextWatermarkLayer.h"

namespace {

using wpsrecorder::core::BaseVideoLayer;
using wpsrecorder::core::ColorRgba;
using wpsrecorder::core::CoreJson;
using wpsrecorder::core::CpuSurface;
using wpsrecorder::core::ICompositorLayer;
using wpsrecorder::core::ImageWatermarkLayer;
using wpsrecorder::core::RectF;
using wpsrecorder::core::RectI;
using wpsrecorder::core::TextWatermarkLayer;

std::wstring makeTempDir(const wchar_t* tag) {
    // 优先系统临时目录；受限环境下回退到测试可执行文件所在目录
    std::wstring bases[2];
    wchar_t tempPath[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempPath) != 0 && tempPath[0] != L'\0') {
        bases[0] = tempPath;
    }
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) != 0) {
        const std::wstring moduleFullPath(modulePath);
        const std::wstring::size_type slash = moduleFullPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            bases[1] = moduleFullPath.substr(0, slash + 1);
        }
    }

    wchar_t uniqueName[64] = {};
    swprintf_s(uniqueName, L"%s_%lu_%llu", tag, GetCurrentProcessId(),
               static_cast<unsigned long long>(GetTickCount64()));
    for (const std::wstring& base : bases) {
        if (base.empty()) {
            continue;
        }
        const std::wstring dir = base + uniqueName;
        if (CreateDirectoryW(dir.c_str(), nullptr)) {
            return dir;
        }
    }
    return std::wstring();
}

bool saveTestPng(const std::wstring& path, int width, int height, const std::vector<std::uint8_t>& bgra) {
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* properties = nullptr;
    bool success = false;
    do {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory)))) {
            break;
        }
        if (FAILED(factory->CreateStream(&stream))) {
            break;
        }
        if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
            break;
        }
        if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) {
            break;
        }
        if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
            break;
        }
        if (FAILED(encoder->CreateNewFrame(&frame, &properties))) {
            break;
        }
        if (FAILED(frame->Initialize(properties))) {
            break;
        }
        if (FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height)))) {
            break;
        }
        WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(frame->SetPixelFormat(&pixelFormat))) {
            break;
        }
        if (FAILED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width) * 4u,
                                      static_cast<UINT>(bgra.size()), const_cast<BYTE*>(bgra.data())))) {
            break;
        }
        if (FAILED(frame->Commit())) {
            break;
        }
        if (FAILED(encoder->Commit())) {
            break;
        }
        success = true;
    } while (false);

    if (properties != nullptr) {
        properties->Release();
    }
    if (frame != nullptr) {
        frame->Release();
    }
    if (encoder != nullptr) {
        encoder->Release();
    }
    if (stream != nullptr) {
        stream->Release();
    }
    if (factory != nullptr) {
        factory->Release();
    }
    return success;
}

struct ComApartment {
    ComApartment() {
        m_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    }
    ~ComApartment() {
        if (m_initialized) {
            CoUninitialize();
        }
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

    bool m_initialized = false;
};

TEST(TLyr001Image, ReusesCachedBitmapUntilDirty) {
    ComApartment apartment;
    const std::wstring dir = makeTempDir(L"wpsrec_core_layer");
    ASSERT_FALSE(dir.empty());
    const std::wstring pngPath = dir + L"\\watermark.png";

    constexpr int kImageWidth = 64;
    constexpr int kImageHeight = 48;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kImageWidth) * kImageHeight * 4u, 0);
    for (int index = 0; index < kImageWidth * kImageHeight; ++index) {
        pixels[static_cast<std::size_t>(index) * 4u + 0] = 40;
        pixels[static_cast<std::size_t>(index) * 4u + 1] = 120;
        pixels[static_cast<std::size_t>(index) * 4u + 2] = 220;
        pixels[static_cast<std::size_t>(index) * 4u + 3] = 255;
    }
    ASSERT_TRUE(saveTestPng(pngPath, kImageWidth, kImageHeight, pixels));

    ImageWatermarkLayer layer("image-watermark");
    layer.setNormalizedBounds(RectF{0.60f, 0.60f, 0.20f, 0.20f});
    ASSERT_TRUE(layer.loadFromFile(pngPath)) << "WIC 解码测试 PNG 失败";
    EXPECT_EQ(layer.imageSize().width, kImageWidth);
    EXPECT_EQ(layer.imageSize().height, kImageHeight);

    std::vector<std::uint8_t> canvasPixels(static_cast<std::size_t>(640) * 360 * 4u, 0);
    CpuSurface canvas;
    canvas.bgraData = canvasPixels.data();
    canvas.width = 640;
    canvas.height = 360;
    canvas.stride = 640 * 4;

    for (int frame = 1; frame <= 60; ++frame) {
        canvas.clear(ColorRgba{0, 0, 0, 255});
        ASSERT_TRUE(layer.renderCpu(canvas, static_cast<std::int64_t>(frame) * 16));
    }
    EXPECT_EQ(layer.uploadOrRasterCount(), 1u) << "属性未变的 60 帧必须复用同一缓存位图";

    layer.setOpacity(0.5f);  // 触发 markDirty
    canvas.clear(ColorRgba{0, 0, 0, 255});
    ASSERT_TRUE(layer.renderCpu(canvas, 61 * 16));
    EXPECT_EQ(layer.uploadOrRasterCount(), 2u) << "属性变更后必须且仅重新生成一次缓存";

    DeleteFileW(pngPath.c_str());
    RemoveDirectoryW(dir.c_str());
}

TEST(TLyr002Text, RasterizesOnlyWhenSecondChanges) {
    TextWatermarkLayer layer("text-watermark");
    layer.setTextTemplate("REC {TIME}");
    layer.setTextColor(ColorRgba{255, 60, 60, 255});
    layer.setNormalizedBounds(RectF{0.04f, 0.04f, 0.36f, 0.10f});

    std::vector<std::uint8_t> canvasPixels(static_cast<std::size_t>(640) * 360 * 4u, 0);
    CpuSurface canvas;
    canvas.bgraData = canvasPixels.data();
    canvas.width = 640;
    canvas.height = 360;
    canvas.stride = 640 * 4;

    EXPECT_EQ(layer.expandText(0), "REC 00:00:00");
    EXPECT_EQ(layer.expandText(999), "REC 00:00:00");
    EXPECT_EQ(layer.expandText(1000), "REC 00:00:01");

    for (int frame = 0; frame < 60; ++frame) {
        canvas.clear(ColorRgba{0, 0, 0, 255});
        ASSERT_TRUE(layer.renderCpu(canvas, static_cast<std::int64_t>(frame) * 16));
    }
    EXPECT_EQ(layer.rasterCount(), 1u) << "同一秒内 60 帧严禁重复光栅化";

    for (int frame = 0; frame < 60; ++frame) {
        canvas.clear(ColorRgba{0, 0, 0, 255});
        ASSERT_TRUE(layer.renderCpu(canvas, 1000 + static_cast<std::int64_t>(frame) * 16));
    }
    EXPECT_EQ(layer.rasterCount(), 2u) << "秒数跳变后必须重新光栅化一次";
    EXPECT_GT(layer.rasterSize().width, 0);
    EXPECT_GT(layer.rasterSize().height, 0);
}

TEST(TLyr006Serialization, KeepsNormalizedBoundsAcrossResolutions) {
    BaseVideoLayer baseVideo("base-video");
    baseVideo.setZOrder(0);
    baseVideo.setNormalizedBounds(RectF{0.0f, 0.0f, 1.0f, 1.0f});

    ImageWatermarkLayer imageLayer("image-watermark");
    imageLayer.setZOrder(10);
    imageLayer.setNormalizedBounds(RectF{0.7123f, 0.6917f, 0.2411f, 0.2773f});
    imageLayer.setOpacity(0.83f);

    TextWatermarkLayer textTop("text-top");
    textTop.setZOrder(20);
    textTop.setNormalizedBounds(RectF{0.0217f, 0.0329f, 0.3613f, 0.0811f});
    textTop.setTextTemplate("REC {TIME}");

    TextWatermarkLayer textBottom("text-bottom");
    textBottom.setZOrder(30);
    textBottom.setNormalizedBounds(RectF{0.3333f, 0.5f, 0.4f, 0.0977f});
    textBottom.setTextTemplate("exams.wps.cn  {DATE}");

    std::vector<std::unique_ptr<ICompositorLayer>> originals;
    originals.push_back(std::make_unique<BaseVideoLayer>(baseVideo));
    originals.push_back(std::make_unique<ImageWatermarkLayer>(imageLayer));
    originals.push_back(std::make_unique<TextWatermarkLayer>(textTop));
    originals.push_back(std::make_unique<TextWatermarkLayer>(textBottom));

    std::vector<std::unique_ptr<ICompositorLayer>> restored;
    restored.push_back(std::make_unique<BaseVideoLayer>());
    restored.push_back(std::make_unique<ImageWatermarkLayer>());
    restored.push_back(std::make_unique<TextWatermarkLayer>());
    restored.push_back(std::make_unique<TextWatermarkLayer>());

    for (std::size_t index = 0; index < originals.size(); ++index) {
        const CoreJson json = originals[index]->serialize();
        CoreJson reparsed;
        std::string error;
        ASSERT_TRUE(CoreJson::parse(json.stringify(), reparsed, &error)) << "序列化结果无法解析: " << error;
        ASSERT_TRUE(restored[index]->deserialize(reparsed)) << "图层反序列化失败: " << originals[index]->layerId();

        const RectF expected = originals[index]->normalizedBounds();
        const RectF actual = restored[index]->normalizedBounds();
        EXPECT_NEAR(actual.x, expected.x, 1e-6f);
        EXPECT_NEAR(actual.y, expected.y, 1e-6f);
        EXPECT_NEAR(actual.width, expected.width, 1e-6f);
        EXPECT_NEAR(actual.height, expected.height, 1e-6f);
        EXPECT_EQ(restored[index]->zOrder(), originals[index]->zOrder());
        EXPECT_EQ(restored[index]->layerType(), originals[index]->layerType());
    }

    // 同一归一化矩形在 1280x720 与 3840x2160 下的像素矩形必须严格等比例
    for (const auto& layer : restored) {
        const RectF bounds = layer->normalizedBounds();
        const RectI at720 = wpsrecorder::core::normalizedRectToPixels(bounds, 1280, 720);
        const RectI at2160 = wpsrecorder::core::normalizedRectToPixels(bounds, 3840, 2160);
        EXPECT_LE(std::abs(at2160.x - at720.x * 3), 1);
        EXPECT_LE(std::abs(at2160.y - at720.y * 3), 1);
        EXPECT_LE(std::abs(at2160.width - at720.width * 3), 1);
        EXPECT_LE(std::abs(at2160.height - at720.height * 3), 1);
    }
}

// TCam001：无物理摄像头的模拟源 + 圆形遮罩 + 水平镜像（纯 CPU 确定性验证）
TEST(TCam001CameraPip, SimulatedFrameUnderCircleMaskAndMirror) {
    constexpr int kCanvasSize = 200;
    std::vector<std::uint8_t> canvasPixels(static_cast<std::size_t>(kCanvasSize) * kCanvasSize * 4u, 0);
    CpuSurface canvas;
    canvas.bgraData = canvasPixels.data();
    canvas.width = kCanvasSize;
    canvas.height = kCanvasSize;
    canvas.stride = kCanvasSize * 4;

    wpsrecorder::core::CameraPipConfig config;
    config.enabled = true;
    config.mode = wpsrecorder::core::CameraSourceMode::SimulatedDemo;
    config.maskShape = wpsrecorder::core::CameraMaskShape::Circle;
    config.borderWidthPx = 3;
    config.normalizedBounds = RectF{0.25f, 0.25f, 0.5f, 0.5f};  // 100×100 居中
    wpsrecorder::core::CameraPipLayer layer(config);

    canvas.clear(ColorRgba{10, 12, 14, 255});
    ASSERT_TRUE(layer.renderCpu(canvas, 0));
    const auto pixelAt = [&canvasPixels](int x, int y) {
        const std::size_t offset = (static_cast<std::size_t>(y) * kCanvasSize + static_cast<std::size_t>(x)) * 4u;
        return std::array<int, 3>{canvasPixels[offset + 2], canvasPixels[offset + 1], canvasPixels[offset]};
    };
    // 圆心（50,50 局部）必须被摄像头画面覆盖：与底色显著性差异
    const auto center = pixelAt(100, 100);
    EXPECT_GT(std::abs(center[0] - 10) + std::abs(center[1] - 12) + std::abs(center[2] - 14), 30)
        << "圆形遮罩中心必须绘制模拟摄像头画面";
    // 四角在遮罩外：保持底图原色，一个像素都不许覆盖
    for (const auto& corner : {pixelAt(0, 0), pixelAt(kCanvasSize - 1, 0), pixelAt(0, kCanvasSize - 1),
                               pixelAt(kCanvasSize - 1, kCanvasSize - 1)}) {
        EXPECT_EQ(corner[0], 10);
        EXPECT_EQ(corner[1], 12);
        EXPECT_EQ(corner[2], 14);
    }

    // 镜像：同一 ptsMs 下，开启镜像后的 (x,y) 必须等于未镜像时以中心轴（全局 x=99.5）对称的点
    std::vector<std::uint8_t> mirroredPixels(static_cast<std::size_t>(kCanvasSize) * kCanvasSize * 4u, 0);
    CpuSurface mirrored;
    mirrored.bgraData = mirroredPixels.data();
    mirrored.width = kCanvasSize;
    mirrored.height = kCanvasSize;
    mirrored.stride = kCanvasSize * 4;
    mirrored.clear(ColorRgba{10, 12, 14, 255});
    config.mirrorHorizontal = true;
    layer.setConfig(config);
    ASSERT_TRUE(layer.renderCpu(mirrored, 0));

    int compared = 0;
    int mismatched = 0;
    for (int y = 25; y < 125; ++y) {
        for (int x = 25; x < 100; ++x) {
            const int mirrorX = 199 - x;
            const std::size_t left = (static_cast<std::size_t>(y) * kCanvasSize + static_cast<std::size_t>(x)) * 4u;
            const std::size_t right =
                (static_cast<std::size_t>(y) * kCanvasSize + static_cast<std::size_t>(mirrorX)) * 4u;
            ++compared;
            if (mirroredPixels[left] != canvasPixels[right] ||
                mirroredPixels[left + 1] != canvasPixels[right + 1] ||
                mirroredPixels[left + 2] != canvasPixels[right + 2]) {
                ++mismatched;
            }
        }
    }
    EXPECT_GT(compared, 0);
    // 逐像素镜像必须严格成立（同一 ptsMs 的确定性帧），仅允许 0 差异
    EXPECT_EQ(mismatched, 0) << "mirrorHorizontal 必须逐像素水平翻转";
}

// TCam002：验证无边框（borderWidthPx=0）不绘描边，纯白/纯黑边框渲染准确
TEST(TCam002NoBorderAndWhiteBlackBorder, RendersNoBorderWhiteAndBlackBordersAccurately) {
    constexpr int kCanvasSize = 200;
    const auto renderAndInspectEdge = [&](int borderWidth, ColorRgba borderColor) {
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kCanvasSize) * kCanvasSize * 4u, 0);
        CpuSurface canvas;
        canvas.bgraData = pixels.data();
        canvas.width = kCanvasSize;
        canvas.height = kCanvasSize;
        canvas.stride = kCanvasSize * 4;
        canvas.clear(ColorRgba{80, 90, 100, 255});

        wpsrecorder::core::CameraPipConfig cfg;
        cfg.enabled = true;
        cfg.mode = wpsrecorder::core::CameraSourceMode::SimulatedDemo;
        cfg.maskShape = wpsrecorder::core::CameraMaskShape::RoundedRect;
        cfg.borderWidthPx = borderWidth;
        cfg.borderColor = borderColor;
        cfg.normalizedBounds = RectF{0.25f, 0.25f, 0.5f, 0.5f};  // [50..150, 50..150]
        wpsrecorder::core::CameraPipLayer layer(cfg);
        EXPECT_TRUE(layer.renderCpu(canvas, 0));
        // 取顶部中线向内 1px 的描边采样点 (x=100, y=51)
        const std::size_t off = (static_cast<std::size_t>(51) * kCanvasSize + 100u) * 4u;
        return ColorRgba{pixels[off + 2], pixels[off + 1], pixels[off], pixels[off + 3]};
    };

    const ColorRgba whiteEdge = renderAndInspectEdge(3, ColorRgba{255, 255, 255, 255});
    EXPECT_GE(whiteEdge.r, 240);
    EXPECT_GE(whiteEdge.g, 240);
    EXPECT_GE(whiteEdge.b, 240);

    const ColorRgba blackEdge = renderAndInspectEdge(3, ColorRgba{15, 18, 24, 255});
    EXPECT_LE(blackEdge.r, 25);
    EXPECT_LE(blackEdge.g, 28);
    EXPECT_LE(blackEdge.b, 34);

    // 无边框：即使给一个亮红色 borderColor，borderWidthPx=0 时边缘必须是摄像头画面色而非红边
    const ColorRgba noBorderEdge = renderAndInspectEdge(0, ColorRgba{255, 0, 0, 255});
    EXPECT_LT(noBorderEdge.r, 200) << "无边框模式不得绘制任何边框像素";
    EXPECT_NE(noBorderEdge.r, whiteEdge.r);
}

// TCur001：点击脉冲在 100ms 处可见，400ms 后自动消散
TEST(TCur001ClickHighlight, PulseVisibleThenExpires) {
    constexpr int kCanvasW = 320;
    constexpr int kCanvasH = 180;
    std::vector<std::uint8_t> canvasPixels(static_cast<std::size_t>(kCanvasW) * kCanvasH * 4u, 0);
    CpuSurface canvas;
    canvas.bgraData = canvasPixels.data();
    canvas.width = kCanvasW;
    canvas.height = kCanvasH;
    canvas.stride = kCanvasW * 4;

    wpsrecorder::core::CursorClickHighlightLayer layer;
    layer.setDrawCursor(false);  // 本用例仅验证点击圆环脉冲过期，排除宿主机实时光标坐标干扰
    layer.setSourceDesktopRect(0, 0, kCanvasW, kCanvasH);
    layer.setHighlightStyle(ColorRgba{59, 130, 246, 220}, 38);
    layer.triggerPulseAtNormalized(0.5f, 0.5f, 0);
    ASSERT_EQ(layer.activePulseCount(), 1u);

    canvas.clear(ColorRgba{0, 0, 0, 255});
    ASSERT_TRUE(layer.renderCpu(canvas, 100)) << "100ms 处必须仍在绘制扩散圆环";
    bool ringVisible = false;
    for (int radius = 6; radius <= 40 && !ringVisible; ++radius) {
        const std::size_t offset =
            (static_cast<std::size_t>(kCanvasH / 2) * kCanvasW + static_cast<std::size_t>(kCanvasW / 2 + radius)) * 4u;
        ringVisible = canvasPixels[offset] > 8 || canvasPixels[offset + 1] > 8 || canvasPixels[offset + 2] > 8;
    }
    EXPECT_TRUE(ringVisible) << "圆环像素必须可见";

    EXPECT_FALSE(layer.renderCpu(canvas, 400)) << "400ms 后脉冲必须过期消散";
    EXPECT_EQ(layer.activePulseCount(), 0u);
}

// TCur002：真实系统鼠标指针光栅化（彩色箭头 + 单色 I-beam）、零 GDI 句柄泄漏与双开关解耦
TEST(TCur002CursorRenderAndPrimaryMonitorRect, RendersCursorWithoutGdiLeakAndDecouplesClickRing) {
    constexpr int kCanvasW = 240;
    constexpr int kCanvasH = 180;
    std::vector<std::uint8_t> canvasPixels(static_cast<std::size_t>(kCanvasW) * kCanvasH * 4u, 0);
    CpuSurface canvas;
    canvas.bgraData = canvasPixels.data();
    canvas.width = kCanvasW;
    canvas.height = kCanvasH;
    canvas.stride = kCanvasW * 4;

    wpsrecorder::core::CursorClickHighlightLayer layer;
    layer.setSourceDesktopRect(0, 0, kCanvasW, kCanvasH);
    layer.setDrawCursor(true);
    layer.setClickHighlightEnabled(false);

    // 关闭点击高亮时，注入脉冲不会绘制圆环
    layer.triggerPulseAtNormalized(0.25f, 0.25f, 0);
    canvas.clear(ColorRgba{20, 30, 40, 255});
    HCURSOR arrow = ::LoadCursorW(nullptr, IDC_ARROW);
    ASSERT_NE(arrow, nullptr);
    const DWORD gdiBefore = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    ASSERT_TRUE(layer.renderCursorHandleAt(canvas, arrow, 120, 90));
    int changedArrowPixels = 0;
    for (int y = 70; y < 140; ++y) {
        for (int x = 100; x < 170; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * kCanvasW + static_cast<std::size_t>(x)) * 4u;
            if (canvasPixels[off] != 40 || canvasPixels[off + 1] != 30 || canvasPixels[off + 2] != 20) {
                ++changedArrowPixels;
            }
        }
    }
    EXPECT_GT(changedArrowPixels, 15) << "系统箭头光标必须在画布上产生清晰可见像素";

    // 单色 XOR I-beam 光标反复切换 50 次：必须可见且 GDI 句柄零泄漏
    HCURSOR ibeam = ::LoadCursorW(nullptr, IDC_IBEAM);
    ASSERT_NE(ibeam, nullptr);
    for (int iter = 0; iter < 50; ++iter) {
        canvas.clear(ColorRgba{20, 30, 40, 255});
        ASSERT_TRUE(layer.renderCursorHandleAt(canvas, (iter % 2 == 0) ? ibeam : arrow, 120, 90));
    }
    const DWORD gdiAfter = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
    EXPECT_EQ(gdiAfter, gdiBefore) << "光标缓存切换绝不允许泄漏 GDI 句柄";

    // 确认关闭 clickHighlight 时不绘点击圆环
    canvas.clear(ColorRgba{20, 30, 40, 255});
    layer.setDrawCursor(false);
    EXPECT_FALSE(layer.renderCpu(canvas, 100)) << "关闭点击高亮且关闭光标时不得绘制任何圆环";
}

}  // namespace
