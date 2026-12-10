// M1-S2 Step 1 单元测试：零 Qt 基础类型、轻量 JSON 与预分配帧池。

#include <gtest/gtest.h>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "common/CoreJson.h"
#include "common/CoreTypes.h"
#include "common/FramePool.h"

namespace {

using wpsrecorder::core::CoreJson;
using wpsrecorder::core::FramePool;
using wpsrecorder::core::PixelFormat;

TEST(TCoreFoundationJson, RoundTripsEscapesAndUnicode) {
    CoreJson root = CoreJson::makeObject();
    root.set("title", CoreJson("REC \"水印\"\n\t\\ / \x01"));
    root.set("count", CoreJson(42));
    root.set("ratio", CoreJson(0.125));
    root.set("enabled", CoreJson(true));
    root.set("missing", CoreJson());

    CoreJson bounds = CoreJson::makeArray();
    bounds.pushBack(CoreJson(0.25));
    bounds.pushBack(CoreJson(-3));
    root.set("bounds", bounds);

    const std::string text = root.stringify();
    CoreJson parsed;
    std::string error;
    ASSERT_TRUE(CoreJson::parse(text, parsed, &error)) << "解析失败: " << error;
    EXPECT_EQ(parsed, root);
    EXPECT_EQ(parsed.stringify(), text);
    EXPECT_EQ(parsed.find("title")->asString(), "REC \"水印\"\n\t\\ / \x01");
    EXPECT_EQ(parsed.find("count")->asInt64(), 42);
    EXPECT_DOUBLE_EQ(parsed.find("ratio")->asDouble(), 0.125);
    EXPECT_TRUE(parsed.find("enabled")->asBool());
    EXPECT_TRUE(parsed.find("missing")->isNull());
}

TEST(TCoreFoundationJson, PreservesDoublesRenderedAsInteger) {
    CoreJson value(3.0);
    const std::string text = value.stringify();
    EXPECT_NE(text.find('.'), std::string::npos) << "3.0 必须保留小数点，避免回读退化为整型";
    CoreJson parsed;
    ASSERT_TRUE(CoreJson::parse(text, parsed));
    EXPECT_TRUE(parsed.isDouble());
    EXPECT_DOUBLE_EQ(parsed.asDouble(), 3.0);
}

TEST(TCoreFoundationJson, RejectsMalformedDocuments) {
    const std::vector<std::string> invalidDocuments = {
        "",        "{",         "[1,]",      "01",        "\"unterminated",
        "tru",     "[1 2]",     "{\"a\" 1}", "{\"a\":}",  "\"\\x\"",
        "{} extra"};
    for (const std::string& document : invalidDocuments) {
        CoreJson parsed;
        std::string error;
        EXPECT_FALSE(CoreJson::parse(document, parsed, &error)) << "非法文档被误接受: " << document;
        EXPECT_FALSE(error.empty()) << "非法文档缺少错误描述: " << document;
    }
}

TEST(TCoreFoundationJson, ObjectOperationsKeepInsertionOrder) {
    CoreJson object = CoreJson::makeObject();
    object.set("z", CoreJson(1));
    object.set("a", CoreJson(2));
    object.set("z", CoreJson(3));
    ASSERT_EQ(object.size(), 2u);
    EXPECT_EQ(object.asObject()[0].first, "z");
    EXPECT_EQ(object.find("z")->asInt64(), 3);
    EXPECT_TRUE(object.remove("a"));
    EXPECT_FALSE(object.remove("a"));
    EXPECT_EQ(object.stringify(), "{\"z\":3}");
}

TEST(TCoreFoundationFramePool, ReusesStableBgraSlotAddresses) {
    FramePool pool;
    ASSERT_TRUE(pool.initialize(4, 1920, 1080, PixelFormat::Bgra32));
    ASSERT_EQ(pool.slotCount(), 4);
    EXPECT_EQ(pool.alignedStride(1920, PixelFormat::Bgra32), 1920 * 4);

    std::set<std::uint8_t*> firstCycle;
    std::set<std::uint8_t*> secondCycle;
    for (int frame = 0; frame < 16; ++frame) {
        wpsrecorder::core::VideoFrame* slot = pool.acquireSlot();
        ASSERT_NE(slot, nullptr) << "帧池槽位不应耗尽（已即时释放）";
        ASSERT_NE(slot->data[0], nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(slot->data[0]) % 32u, 0u) << "帧缓冲未按 32 字节对齐";
        EXPECT_EQ(slot->linesize[0], 1920 * 4);
        if (frame < 4) {
            firstCycle.insert(slot->data[0]);
        } else if (frame >= 12) {
            secondCycle.insert(slot->data[0]);
        }
        pool.releaseSlot(static_cast<int>(slot->poolSlotIndex));
    }
    EXPECT_EQ(firstCycle.size(), 4u) << "4 个槽位应轮转复用";
    EXPECT_EQ(firstCycle, secondCycle) << "槽位物理地址在复用期间必须恒定不变";
}

TEST(TCoreFoundationFramePool, ReportsExhaustionAndRecovers) {
    FramePool pool;
    ASSERT_TRUE(pool.initialize(2, 320, 240, PixelFormat::Bgra32));
    wpsrecorder::core::VideoFrame* first = pool.acquireSlot();
    wpsrecorder::core::VideoFrame* second = pool.acquireSlot();
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(first, second);
    EXPECT_EQ(pool.acquireSlot(), nullptr) << "槽位全占用时应返回 nullptr";
    pool.releaseSlot(static_cast<int>(first->poolSlotIndex));
    EXPECT_NE(pool.acquireSlot(), nullptr);
}

TEST(TCoreFoundationFramePool, LaysOutYuv420pPlanesWithAlignedStrides) {
    FramePool pool;
    ASSERT_TRUE(pool.initialize(2, 1922, 1082, PixelFormat::Yuv420p));
    wpsrecorder::core::VideoFrame* slot = pool.acquireSlot();
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->format, PixelFormat::Yuv420p);
    const int lumaStride = pool.alignedStride(1922, PixelFormat::Yuv420p);
    EXPECT_EQ(lumaStride, 1952);
    EXPECT_EQ(slot->linesize[0], lumaStride);
    EXPECT_EQ(slot->linesize[1], slot->linesize[2]);
    EXPECT_EQ(slot->data[1] - slot->data[0], static_cast<std::ptrdiff_t>(lumaStride) * 1082);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(slot->data[2]) % 32u, 0u);
    pool.releaseSlot(static_cast<int>(slot->poolSlotIndex));
}

}  // namespace
