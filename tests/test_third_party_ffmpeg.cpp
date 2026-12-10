// T-DEP-001：FFmpeg 6.x（Win7 ABI）第三方依赖链接、运行与软编可用性冒烟用例。

#include <gtest/gtest.h>

#if defined(WPSRECORDER_FFMPEG_USABLE)

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libswscale/swscale.h>
}

// T-DEP-001：核心库版本号可读、libx264 可查且能实际打开编码上下文（证明 DLL 加载与运行期初始化正常）
TEST(TDep001Ffmpeg, LinksCoreLibrariesAndOpensLibx264) {
    EXPECT_GT(avformat_version(), 0u) << "avformat 版本号读取失败";
    EXPECT_GT(avcodec_version(), 0u) << "avcodec 版本号读取失败";
    EXPECT_GT(swscale_version(), 0u) << "swscale 版本号读取失败";

    const AVCodec* const x264 = avcodec_find_encoder_by_name("libx264");
    ASSERT_NE(x264, nullptr) << "FFmpeg 未包含 libx264 软编编码器";
    EXPECT_EQ(x264->type, AVMEDIA_TYPE_VIDEO);

    AVCodecContext* context = avcodec_alloc_context3(x264);
    ASSERT_NE(context, nullptr) << "avcodec_alloc_context3 失败";
    context->width = 64;
    context->height = 64;
    context->pix_fmt = AV_PIX_FMT_YUV420P;
    context->time_base = AVRational{1, 30};
    const int openResult = avcodec_open2(context, x264, nullptr);
    EXPECT_EQ(openResult, 0) << "libx264 编码上下文打开失败，错误码 " << openResult;
    avcodec_free_context(&context);
}

#else

// 依赖缺失时显式跳过（不破坏纯 common 构建），由 CMake 打印 WPSRECORDER_FFMPEG_USABLE=OFF
TEST(TDep001Ffmpeg, SkippedWhenThirdPartyMissing) {
    GTEST_SKIP() << "src/third_party/ffmpeg 未就位，跳过 FFmpeg 链接冒烟";
}

#endif
