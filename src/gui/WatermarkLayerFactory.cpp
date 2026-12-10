#include "WatermarkLayerFactory.h"

#include <windows.h>

#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QPainter>
#include <QSvgRenderer>

#include <atomic>

#include "GuiUtils.h"
#include "layers/ImageWatermarkLayer.h"
#include "layers/TextWatermarkLayer.h"

namespace wpsrecorder::gui {
namespace {

constexpr int kMaxSvgDimension = 4096;

QString svgCacheDirectory() {
    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (localAppData.isEmpty()) {
        return QString();
    }
    const QString directory = localAppData + QStringLiteral("/WPSRecorder/cache");
    QDir().mkpath(directory);
    return directory;
}

// SVG 矢量水印：按 defaultSize 光栅化（钳位 4096x4096），缓存为 PNG 供 WIC 解码图层使用
QString rasterizeSvg(const QString& svgPath, QString* error) {
    QSvgRenderer renderer(svgPath);
    if (!renderer.isValid()) {
        if (error != nullptr) {
            *error = QStringLiteral("SVG 水印解析失败");
        }
        return QString();
    }
    QSize size = renderer.defaultSize();
    if (!size.isValid() || size.width() <= 0 || size.height() <= 0) {
        size = QSize(256, 256);
    }
    if (size.width() > kMaxSvgDimension || size.height() > kMaxSvgDimension) {
        if (error != nullptr) {
            *error = QStringLiteral("SVG 视口超过 4096x4096 安全上限");
        }
        return QString();
    }

    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    renderer.render(&painter);
    painter.end();

    const QString cacheDir = svgCacheDirectory();
    if (cacheDir.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("无法定位 SVG 光栅化缓存目录");
        }
        return QString();
    }
    static std::atomic<unsigned> counter{0};
    const QString pngPath =
        cacheDir + QStringLiteral("/watermark_%1_%2.png").arg(GetCurrentProcessId()).arg(counter.fetch_add(1));
    if (!image.save(pngPath, "PNG")) {
        if (error != nullptr) {
            *error = QStringLiteral("SVG 光栅化结果写入失败");
        }
        return QString();
    }
    return pngPath;
}

}  // namespace

std::shared_ptr<core::ICompositorLayer> createTextWatermarkLayer(const core::TextWatermarkPreset& preset, int zOrder) {
    auto layer = std::make_shared<core::TextWatermarkLayer>(preset.id.empty() ? "text-watermark" : preset.id);
    layer->setTextTemplate(preset.text);
    layer->setFontSize(preset.fontSize);
    layer->setTextColor(preset.textColor);
    layer->setBackgroundColor(preset.bgColor);
    layer->setNormalizedBounds(preset.normalizedBounds);
    layer->setZOrder(zOrder);
    layer->setVisible(true);
    return layer;
}

std::shared_ptr<core::ICompositorLayer> createImageWatermarkLayer(const core::ImageWatermarkPreset& preset,
                                                                   int zOrder, QString* error) {
    QString loadPath = fromWide(preset.imagePath);
    if (loadPath.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("图片水印路径为空");
        }
        return nullptr;
    }
    if (loadPath.endsWith(QStringLiteral(".svg"), Qt::CaseInsensitive)) {
        loadPath = rasterizeSvg(loadPath, error);
        if (loadPath.isEmpty()) {
            return nullptr;
        }
    }

    auto layer = std::make_shared<core::ImageWatermarkLayer>(preset.id.empty() ? "image-watermark" : preset.id);
    if (!layer->loadFromFile(toWide(loadPath))) {
        if (error != nullptr) {
            *error = QStringLiteral("图片水印加载失败（格式/大小/安全校验未通过）");
        }
        return nullptr;
    }
    layer->setOpacity(static_cast<float>(preset.opacity));
    layer->setNormalizedBounds(preset.normalizedBounds);
    layer->setZOrder(zOrder);
    layer->setVisible(true);
    return layer;
}

}  // namespace wpsrecorder::gui
