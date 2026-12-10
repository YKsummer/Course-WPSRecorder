// M1-S4 水印历史资产库单元测试：T-STR-001 ~ T-STR-006
// 对应设计文档 v12 第 7.2.1 节与移交文档_13 第 2 部分 Step 1。

#include <gtest/gtest.h>
#include <windows.h>

#include <chrono>
#include <string>
#include <vector>

#include "storage/WatermarkHistoryManager.h"
#include "test_fixtures.h"

namespace {

using wpsrecorder::core::ImageWatermarkPreset;
using wpsrecorder::core::TextWatermarkPreset;
using wpsrecorder::core::WatermarkHistoryManager;

std::wstring HistoryFilePath(const std::wstring& directory) {
    return directory + L"\\watermark_history.json";
}

bool WriteRawFile(const std::wstring& path, const std::string& content) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(handle, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == static_cast<DWORD>(content.size());
}

// T-STR-001：文字预设持久化 + 按 createdAt 倒序加载 + 字段无损往返
TEST(TStr001WatermarkHistory, TextPresetPersistsAndLoadsNewestFirst) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str001");
    ASSERT_FALSE(directory.empty());

    std::string newerId;
    {
        WatermarkHistoryManager manager(directory);
        TextWatermarkPreset older;
        older.text = "REC {TIME}";
        older.createdAt = 1000;

        TextWatermarkPreset newer;
        newer.text = "课堂录制 {DATE}";
        newer.fontFamily = "Microsoft YaHei";
        newer.fontSize = 36;
        newer.textColor = {10, 20, 30, 200};
        newer.bgColor = {40, 50, 60, 128};
        newer.normalizedBounds = {0.1f, 0.2f, 0.3f, 0.4f};
        newer.createdAt = 2000;

        ASSERT_FALSE(manager.addText(older).empty()) << manager.lastError();
        newerId = manager.addText(newer);
        ASSERT_FALSE(newerId.empty()) << manager.lastError();
        ASSERT_EQ(manager.textPresets().size(), 2u);
        EXPECT_EQ(manager.textPresets().front().text, "课堂录制 {DATE}");
    }

    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.textPresets().size(), 2u);
    const TextWatermarkPreset& first = reloaded.textPresets().front();
    EXPECT_EQ(first.id, newerId);
    EXPECT_EQ(first.text, "课堂录制 {DATE}");
    EXPECT_EQ(first.fontFamily, "Microsoft YaHei");
    EXPECT_EQ(first.fontSize, 36);
    EXPECT_EQ(first.textColor.r, 10);
    EXPECT_EQ(first.textColor.g, 20);
    EXPECT_EQ(first.textColor.b, 30);
    EXPECT_EQ(first.textColor.a, 200);
    EXPECT_EQ(first.bgColor.a, 128);
    EXPECT_NEAR(first.normalizedBounds.x, 0.1f, 1e-6f);
    EXPECT_NEAR(first.normalizedBounds.height, 0.4f, 1e-6f);
    EXPECT_EQ(first.createdAt, 2000);
    EXPECT_EQ(reloaded.textPresets().back().text, "REC {TIME}");

    wpsrecorder::test::removeFlatDirectory(directory);
}

// T-STR-002：图片预设持久化（本地 PNG 经安全句柄校验可正常加载）
TEST(TStr002WatermarkHistory, ImagePresetPersistsWithBoundsAndOpacity) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str002");
    ASSERT_FALSE(directory.empty());
    const std::wstring imagePath = directory + L"\\watermark.png";
    {
        wpsrecorder::test::ScopedComApartment apartment;
        const auto pixels = wpsrecorder::test::makeSolidBgra(16, 16, 0, 0, 255, 255);
        ASSERT_TRUE(wpsrecorder::test::saveBgraPng(imagePath, 16, 16, pixels));
    }

    std::string imageId;
    {
        WatermarkHistoryManager manager(directory);
        ImageWatermarkPreset preset;
        preset.imagePath = imagePath;
        preset.opacity = 0.65;
        preset.normalizedBounds = {0.7f, 0.1f, 0.2f, 0.15f};
        preset.createdAt = 3000;
        imageId = manager.addImage(preset);
        ASSERT_FALSE(imageId.empty()) << manager.lastError();
        ASSERT_EQ(manager.imagePresets().size(), 1u);
        EXPECT_FALSE(manager.imagePresets().front().isAssetMissing);
        EXPECT_FALSE(manager.imagePresets().front().isSecurityBlocked);
    }

    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.imagePresets().size(), 1u);
    const ImageWatermarkPreset& loaded = reloaded.imagePresets().front();
    EXPECT_EQ(loaded.id, imageId);
    EXPECT_EQ(loaded.imagePath, imagePath);
    EXPECT_NEAR(loaded.opacity, 0.65, 1e-9);
    EXPECT_NEAR(loaded.normalizedBounds.x, 0.7f, 1e-6f);
    EXPECT_FALSE(loaded.isAssetMissing);
    EXPECT_FALSE(loaded.isSecurityBlocked);

    wpsrecorder::test::removeFlatDirectory(directory);
}

// T-STR-003：原图被删除后加载自动标记 isAssetMissing（UI 展示“资源已失效”）
TEST(TStr003WatermarkHistory, MissingImageMarksAssetMissing) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str003");
    ASSERT_FALSE(directory.empty());
    const std::wstring imagePath = directory + L"\\gone.png";
    {
        wpsrecorder::test::ScopedComApartment apartment;
        const auto pixels = wpsrecorder::test::makeSolidBgra(8, 8, 0, 255, 0, 255);
        ASSERT_TRUE(wpsrecorder::test::saveBgraPng(imagePath, 8, 8, pixels));
    }

    {
        WatermarkHistoryManager manager(directory);
        ImageWatermarkPreset preset;
        preset.imagePath = imagePath;
        ASSERT_FALSE(manager.addImage(preset).empty()) << manager.lastError();
    }
    // 沙箱环境会把删除重定向到回收站（原文件仍在），改用重命名模拟“原图已不存在”
    ASSERT_NE(MoveFileExW(imagePath.c_str(), (imagePath + L".moved").c_str(), 0), FALSE);

    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.imagePresets().size(), 1u);
    EXPECT_TRUE(reloaded.imagePresets().front().isAssetMissing);
    EXPECT_FALSE(reloaded.imagePresets().front().isSecurityBlocked);

    wpsrecorder::test::removeFlatDirectory(directory);
}

// T-STR-004：按 id 删除指定历史记录并同步落盘
TEST(TStr004WatermarkHistory, RemoveByIdDeletesOnlyTargetPreset) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str004");
    ASSERT_FALSE(directory.empty());

    std::string keepId;
    std::string removeId;
    {
        WatermarkHistoryManager manager(directory);
        TextWatermarkPreset first;
        first.text = "保留模板";
        first.createdAt = 10;
        TextWatermarkPreset second;
        second.text = "待删模板";
        second.createdAt = 20;
        keepId = manager.addText(first);
        removeId = manager.addText(second);
        ASSERT_FALSE(keepId.empty());
        ASSERT_FALSE(removeId.empty());
        ASSERT_TRUE(manager.removeById(removeId)) << manager.lastError();
        EXPECT_EQ(manager.textPresets().size(), 1u);
        EXPECT_FALSE(manager.removeById(removeId));  // 已不存在
    }

    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.textPresets().size(), 1u);
    EXPECT_EQ(reloaded.textPresets().front().id, keepId);

    wpsrecorder::test::removeFlatDirectory(directory);
}

// T-STR-005：损坏 JSON 自动备份 + 回退空历史 + 后续读写恢复正常，绝不崩溃
TEST(TStr005WatermarkHistory, CorruptJsonIsBackedUpAndFallsBackToEmptyHistory) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str005");
    ASSERT_FALSE(directory.empty());
    ASSERT_TRUE(WriteRawFile(HistoryFilePath(directory), "{\"textWatermarks\": [ 这不是合法 JSON"));

    WatermarkHistoryManager manager(directory);
    EXPECT_FALSE(manager.load());
    EXPECT_TRUE(manager.textPresets().empty());
    EXPECT_TRUE(manager.imagePresets().empty());
    ASSERT_FALSE(manager.lastCorruptBackupPath().empty());
    EXPECT_NE(GetFileAttributesW(manager.lastCorruptBackupPath().c_str()), INVALID_FILE_ATTRIBUTES);
    // 原文件已被移走，后续保存可正常重建
    EXPECT_EQ(GetFileAttributesW(HistoryFilePath(directory).c_str()), INVALID_FILE_ATTRIBUTES);

    TextWatermarkPreset preset;
    preset.text = "损坏后重建 {TIME}";
    ASSERT_FALSE(manager.addText(preset).empty()) << manager.lastError();

    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.textPresets().size(), 1u);
    EXPECT_EQ(reloaded.textPresets().front().text, "损坏后重建 {TIME}");

    wpsrecorder::test::removeFlatDirectory(directory);
}

// T-STR-006：UNC / 设备路径安全拦截，零网络访问且不阻塞加载
TEST(TStr006WatermarkHistory, UncImagePathIsSecurityBlockedWithoutNetworkAccess) {
    const std::wstring directory = wpsrecorder::test::makeUniqueTempDir(L"wps_str006");
    ASSERT_FALSE(directory.empty());

    {
        WatermarkHistoryManager manager(directory);
        ImageWatermarkPreset uncPreset;
        uncPreset.imagePath = L"\\\\evil\\share\\a.png";
        uncPreset.createdAt = 100;
        ASSERT_FALSE(manager.addImage(uncPreset).empty()) << manager.lastError();

        ImageWatermarkPreset devicePreset;
        devicePreset.imagePath = L"\\\\.\\PhysicalDrive0";
        devicePreset.createdAt = 200;
        ASSERT_FALSE(manager.addImage(devicePreset).empty()) << manager.lastError();
        EXPECT_TRUE(manager.imagePresets().front().isSecurityBlocked);
    }

    const auto start = std::chrono::steady_clock::now();
    WatermarkHistoryManager reloaded(directory);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();

    ASSERT_EQ(reloaded.imagePresets().size(), 2u);
    for (const ImageWatermarkPreset& preset : reloaded.imagePresets()) {
        EXPECT_TRUE(preset.isSecurityBlocked) << "危险路径必须前置拦截";
        EXPECT_TRUE(preset.isAssetMissing);
    }
    // SMB 访问会带来秒级阻塞；前置黑名单命中后必须是纯内存判定
    EXPECT_LT(elapsedMs, 200);

    wpsrecorder::test::removeFlatDirectory(directory);
}

// TWm005：透明度百分比 [0..100] 与渲染不透明度双向转换严格互逆（0% 不透明、100% 全透明）
TEST(TWm005TransparencyConversion, PercentMapsToOpacityBidirectionally) {
    using wpsrecorder::core::opacityToTransparencyPercent;
    using wpsrecorder::core::transparencyPercentToOpacity;

    EXPECT_FLOAT_EQ(transparencyPercentToOpacity(0), 1.0f);
    EXPECT_NEAR(transparencyPercentToOpacity(80), 0.2f, 1e-6f);
    EXPECT_FLOAT_EQ(transparencyPercentToOpacity(100), 0.0f);
    EXPECT_EQ(opacityToTransparencyPercent(1.0f), 0);
    EXPECT_EQ(opacityToTransparencyPercent(0.2f), 80);
    EXPECT_EQ(opacityToTransparencyPercent(0.0f), 100);

    for (int percent = 0; percent <= 100; ++percent) {
        const float opacity = transparencyPercentToOpacity(percent);
        EXPECT_EQ(opacityToTransparencyPercent(opacity), percent) << "percent=" << percent;
    }
    // 越界输入按 [0,100] / [0,1] 钳位，不产生反向透明度
    EXPECT_FLOAT_EQ(transparencyPercentToOpacity(-10), 1.0f);
    EXPECT_FLOAT_EQ(transparencyPercentToOpacity(140), 0.0f);
    EXPECT_EQ(opacityToTransparencyPercent(1.6f), 0);
    EXPECT_EQ(opacityToTransparencyPercent(-0.4f), 100);
}

// TWmHist006：全新尚未创建的嵌套目录也能保存文字 + 图片历史，并重建对象完整读回
TEST(TWmHist006FreshNestedDir, SavesAndReloadsIntoNonExistentNestedDirectories) {
    const std::wstring base = wpsrecorder::test::makeUniqueTempDir(L"wps_wm006");
    ASSERT_FALSE(base.empty());
    const std::wstring level1 = base + L"\\level1";
    const std::wstring nested = level1 + L"\\level2";
    ASSERT_EQ(GetFileAttributesW(level1.c_str()), INVALID_FILE_ATTRIBUTES) << "前置：嵌套目录必须尚不存在";

    const std::wstring imagePath = base + L"\\nested_source.png";
    {
        wpsrecorder::test::ScopedComApartment apartment;
        const auto pixels = wpsrecorder::test::makeSolidBgra(16, 16, 0, 128, 255, 255);
        ASSERT_TRUE(wpsrecorder::test::saveBgraPng(imagePath, 16, 16, pixels));
    }

    std::string textId;
    std::string imageId;
    {
        WatermarkHistoryManager manager(nested);
        TextWatermarkPreset text;
        text.text = "嵌套目录 {DATE}";
        textId = manager.addText(text);
        ASSERT_FALSE(textId.empty()) << manager.lastError();

        ImageWatermarkPreset image;
        image.imagePath = imagePath;
        image.opacity = 0.4;
        imageId = manager.addImage(image);
        ASSERT_FALSE(imageId.empty()) << manager.lastError();
    }
    EXPECT_NE(GetFileAttributesW((nested + L"\\watermark_history.json").c_str()), INVALID_FILE_ATTRIBUTES)
        << "历史文件必须真实落地到全新嵌套目录";

    WatermarkHistoryManager reloaded(nested);
    ASSERT_TRUE(reloaded.load()) << reloaded.lastError();
    ASSERT_EQ(reloaded.textPresets().size(), 1u);
    ASSERT_EQ(reloaded.imagePresets().size(), 1u);
    EXPECT_EQ(reloaded.textPresets().front().id, textId);
    EXPECT_EQ(reloaded.imagePresets().front().id, imageId);
    EXPECT_NEAR(reloaded.imagePresets().front().opacity, 0.4, 1e-9);
    EXPECT_FALSE(reloaded.imagePresets().front().isAssetMissing);
    EXPECT_FALSE(reloaded.imagePresets().front().isSecurityBlocked);

    DeleteFileW((nested + L"\\watermark_history.json").c_str());
    DeleteFileW(imagePath.c_str());
    RemoveDirectoryW(nested.c_str());
    RemoveDirectoryW(level1.c_str());
    RemoveDirectoryW(base.c_str());
}

}  // namespace
