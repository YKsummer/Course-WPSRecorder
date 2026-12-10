// M1-S2 Step 4 单元测试：通道 B 离屏合成器（预分配槽位复用、休眠与销毁）。

#include <gtest/gtest.h>
#include <windows.h>

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "compositor/SceneCompositor.h"
#include "layers/ImageWatermarkLayer.h"
#include "layers/TextWatermarkLayer.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::core::ImageWatermarkLayer;
using wpsrecorder::core::PixelFormat;
using wpsrecorder::core::RectF;
using wpsrecorder::core::SceneCompositor;
using wpsrecorder::core::Size2i;
using wpsrecorder::core::TextWatermarkLayer;
using wpsrecorder::core::VideoFrame;

TEST(TCmp003Compositor, ReusesPreallocatedYuvSlotsAcrossHundredFrames) {
    wpsrecorder::test::ScopedComApartment apartment;
    const std::wstring dir = wpsrecorder::test::makeUniqueTempDir(L"wpsrec_cmp");
    ASSERT_FALSE(dir.empty());
    const std::wstring pngPath = dir + L"\\watermark.png";
    const std::vector<std::uint8_t> imagePixels = wpsrecorder::test::makeSolidBgra(80, 60, 30, 160, 240, 220);
    ASSERT_TRUE(wpsrecorder::test::saveBgraPng(pngPath, 80, 60, imagePixels));

    SceneCompositor compositor;
    ASSERT_TRUE(compositor.initialize(Size2i{1920, 1080}));
    ASSERT_TRUE(compositor.isActive());

    auto imageLayer = std::make_shared<ImageWatermarkLayer>("cmp-image");
    imageLayer->setZOrder(10);
    imageLayer->setNormalizedBounds(RectF{0.70f, 0.70f, 0.22f, 0.22f});
    ASSERT_TRUE(imageLayer->loadFromFile(pngPath));

    auto textLayer = std::make_shared<TextWatermarkLayer>("cmp-text");
    textLayer->setZOrder(20);
    textLayer->setNormalizedBounds(RectF{0.03f, 0.03f, 0.40f, 0.09f});
    textLayer->setTextTemplate("REC {TIME}");

    compositor.setLayers({textLayer, imageLayer});
    const auto layers = compositor.layers();
    ASSERT_EQ(layers.size(), 2u);
    EXPECT_EQ(layers[0]->zOrder(), 10) << "图层快照必须按 zOrder 升序排列";
    EXPECT_EQ(layers[1]->zOrder(), 20);

    std::vector<std::uint8_t> basePixels = wpsrecorder::test::makeSolidBgra(1280, 720, 18, 36, 54, 255);
    VideoFrame baseFrame;
    baseFrame.width = 1280;
    baseFrame.height = 720;
    baseFrame.format = PixelFormat::Bgra32;
    baseFrame.data[0] = basePixels.data();
    baseFrame.linesize[0] = 1280 * 4;

    std::set<std::uint8_t*> yPlanePointers;
    for (int frameIndex = 0; frameIndex < 100; ++frameIndex) {
        VideoFrame output;
        ASSERT_TRUE(compositor.composeFrame(&baseFrame, static_cast<std::int64_t>(frameIndex) * 33, output))
            << "第 " << frameIndex << " 帧合成失败";
        ASSERT_NE(output.data[0], nullptr);
        ASSERT_NE(output.data[1], nullptr);
        ASSERT_NE(output.data[2], nullptr);
        EXPECT_EQ(output.width, 1920);
        EXPECT_EQ(output.height, 1080);
        EXPECT_EQ(output.format, PixelFormat::Yuv420p);
        EXPECT_EQ(output.ptsMs, static_cast<std::int64_t>(frameIndex) * 33);
        yPlanePointers.insert(output.data[0]);
        compositor.releaseOutputFrame(output);
    }

    EXPECT_LE(yPlanePointers.size(), static_cast<std::size_t>(compositor.outputPool().slotCount()))
        << "100 帧期间输出 Y 平面地址集合不得超出预分配槽位数";
    std::set<std::uint8_t*> poolAddresses;
    for (int slot = 0; slot < compositor.outputPool().slotCount(); ++slot) {
        poolAddresses.insert(compositor.outputPool().frameAt(slot).data[0]);
    }
    for (std::uint8_t* pointer : yPlanePointers) {
        EXPECT_EQ(poolAddresses.count(pointer), 1u) << "输出 Y 平面地址必须来自预分配帧池";
    }

    DeleteFileW(pngPath.c_str());
    RemoveDirectoryW(dir.c_str());
}

TEST(TCmp006Lifecycle, DormantBeforeInitAndDestroyedAfterStop) {
    SceneCompositor compositor;
    EXPECT_FALSE(compositor.isActive());
    EXPECT_EQ(compositor.workerThreadCount(), 0);
    EXPECT_FALSE(compositor.canvasPool().isReady()) << "休眠态不得分配 BGRA 画布池";
    EXPECT_FALSE(compositor.outputPool().isReady()) << "休眠态不得分配 YUV 输出池";

    VideoFrame output;
    EXPECT_FALSE(compositor.composeFrame(nullptr, 0, output)) << "未初始化时严禁合成";

    ASSERT_TRUE(compositor.initialize(Size2i{1281, 721}));
    EXPECT_TRUE(compositor.isActive());
    EXPECT_EQ(compositor.outputSize().width, 1280) << "输出宽度必须对齐到偶数";
    EXPECT_EQ(compositor.outputSize().height, 720) << "输出高度必须对齐到偶数";
    EXPECT_TRUE(compositor.canvasPool().isReady());
    EXPECT_TRUE(compositor.outputPool().isReady());
    EXPECT_EQ(compositor.workerThreadCount(), 0) << "通道 B 不创建后台工作线程";

    compositor.stop();
    EXPECT_FALSE(compositor.isActive());
    EXPECT_FALSE(compositor.canvasPool().isReady()) << "stop 后必须彻底释放画布池";
    EXPECT_FALSE(compositor.outputPool().isReady()) << "stop 后必须彻底释放输出池";
    EXPECT_EQ(compositor.workerThreadCount(), 0);
}

TEST(TCmp003Compositor, ComposesWithoutBaseVideoForPureLayerScene) {
    wpsrecorder::test::ScopedComApartment apartment;
    SceneCompositor compositor;
    ASSERT_TRUE(compositor.initialize(Size2i{640, 360}));

    auto textLayer = std::make_shared<TextWatermarkLayer>("only-text");
    textLayer->setNormalizedBounds(RectF{0.1f, 0.1f, 0.5f, 0.2f});
    compositor.setLayers({textLayer});

    VideoFrame output;
    ASSERT_TRUE(compositor.composeFrame(nullptr, 1500, output));
    EXPECT_EQ(output.width, 640);
    EXPECT_EQ(output.height, 360);
    EXPECT_EQ(output.ptsMs, 1500);
    compositor.releaseOutputFrame(output);
}

}  // namespace
