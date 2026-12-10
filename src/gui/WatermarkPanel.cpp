#include "WatermarkPanel.h"

#include <QAbstractItemView>
#include <QColorDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

#include "GuiUtils.h"

namespace wpsrecorder::gui {
namespace {

constexpr std::uint64_t kMaxImageBytes = 10ull * 1024ull * 1024ull;

QString styleSheetForDialog() {
    return QStringLiteral(
        "QDialog, QWidget#tabPage { background-color: #1E222B; color: #E2E8F0; }"
        "QTabWidget::pane { background-color: #1E222B; border: 1px solid #2F3746; border-radius: 6px; top: -1px; }"
        "QTabBar::tab { background-color: #252A35; color: #C3CDDB; padding: 7px 16px;"
        " border: 1px solid #2F3746; border-bottom: none;"
        " border-top-left-radius: 4px; border-top-right-radius: 4px; margin-right: 2px; }"
        "QTabBar::tab:selected { background-color: #2E7CF6; color: #FFFFFF; border-color: #2E7CF6;"
        " font-weight: bold; }"
        "QLabel { color: #E2E8F0; background-color: transparent; }"
        "QGroupBox { color: #D7DEEA; border: 1px solid #353E4F; border-radius: 6px; margin-top: 12px;"
        " padding-top: 12px; background-color: #1A1E26; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 10px;"
        " padding: 0 6px; color: #D7DEEA; background-color: #1E222B; }"
        "QLineEdit, QSpinBox, QDoubleSpinBox { background-color: #12161D; color: #F1F5F9;"
        " border: 1px solid #3A4354; border-radius: 4px; padding: 4px 8px; selection-background-color: #2E7CF6; }"
        "QLineEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus { border-color: #4C8DF5; }"
        "QSpinBox::up-button, QSpinBox::down-button { background-color: #242A35; border: none; width: 18px; }"
        "QSpinBox::up-button:hover, QSpinBox::down-button:hover { background-color: #364052; }"
        "QListWidget { background-color: #12161D; color: #E2E8F0; border: 1px solid #353E4F;"
        " border-radius: 4px; outline: none; }"
        "QListWidget::item { color: #E2E8F0; padding: 6px 8px; }"
        "QListWidget::item:selected { background-color: #274472; color: #FFFFFF; }"
        "QListWidget::item:disabled { color: #A6B2C4; }"
        "QPushButton { background-color: #2A303C; color: #F1F5F9; border: 1px solid #3F495C;"
        " border-radius: 4px; padding: 5px 12px; }"
        "QPushButton:hover { background-color: #364052; }"
        "QPushButton:pressed { background-color: #232934; }"
        "QPushButton:disabled { background-color: #202530; color: #8B97A8; border-color: #2A303C; }"
        "QPushButton#primaryAction { background-color: #2F6FDE; border-color: #2F6FDE; color: #FFFFFF; }"
        "QPushButton#primaryAction:hover { background-color: #3C82F6; }"
        "#panelStatus { color: #F5B942; }"
        "#historyMeta { color: #B8C4D4; }"
        "#historyInvalid { color: #F0656B; }");
}

}  // namespace

WatermarkPanel::WatermarkPanel(QWidget* parent) : QDialog(parent) {
    setWindowTitle(QStringLiteral("辅助工具 · 水印与历史资产库"));
    setModal(false);
    resize(620, 520);
    // QWidget 子类需显式启用样式化背景，QSS 中的深色背景才会生效
    setAttribute(Qt::WA_StyledBackground, true);
    // 必须在创建 QTabWidget 之前设置，确保子页从创建起即继承深色主题
    setStyleSheet(styleSheetForDialog());

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(18, 16, 18, 14);
    root->setSpacing(10);

    auto* tabs = new QTabWidget(this);
    tabs->addTab(createTextTab(), QStringLiteral("文字水印"));
    tabs->addTab(createImageTab(), QStringLiteral("图片水印"));
    root->addWidget(tabs, 1);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("panelStatus"));
    m_status->setWordWrap(true);
    root->addWidget(m_status);

    auto* closeButton = new QPushButton(QStringLiteral("关闭"), this);
    auto* footer = new QHBoxLayout();
    footer->addStretch(1);
    footer->addWidget(closeButton);
    root->addLayout(footer);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::close);

    m_history.load();
    refreshHistory();
    updateColorButtons();
    updateOpacityLabel();
}

QWidget* WatermarkPanel::createTextTab() {
    auto* tab = new QWidget();
    tab->setObjectName(QStringLiteral("tabPage"));
    tab->setAttribute(Qt::WA_StyledBackground, true);
    tab->setAutoFillBackground(true);
    tab->setStyleSheet(styleSheetForDialog());
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(4, 10, 4, 4);
    layout->setSpacing(10);

    auto* form = new QFormLayout();
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_textEdit = new QLineEdit(QStringLiteral("REC {TIME}"), tab);
    m_textEdit->setPlaceholderText(QStringLiteral("支持 {TIME} 与 {DATE} 动态变量"));
    m_fontSizeSpin = new QSpinBox(tab);
    m_fontSizeSpin->setRange(8, 200);
    m_fontSizeSpin->setValue(28);
    m_fontSizeSpin->setSuffix(QStringLiteral(" px"));

    m_textColorButton = new QPushButton(QStringLiteral("文字颜色…"), tab);
    m_backgroundColorButton = new QPushButton(QStringLiteral("底框颜色…"), tab);
    form->addRow(QStringLiteral("文本内容"), m_textEdit);
    form->addRow(QStringLiteral("字号"), m_fontSizeSpin);
    form->addRow(QStringLiteral("文字颜色"), m_textColorButton);
    form->addRow(QStringLiteral("底框颜色"), m_backgroundColorButton);
    layout->addLayout(form);

    auto* actions = new QHBoxLayout();
    auto* applyButton = new QPushButton(QStringLiteral("添加至当前场景"), tab);
    applyButton->setObjectName(QStringLiteral("primaryAction"));
    auto* saveButton = new QPushButton(QStringLiteral("保存到历史"), tab);
    actions->addWidget(applyButton);
    actions->addWidget(saveButton);
    actions->addStretch(1);
    layout->addLayout(actions);

    auto* historyBox = new QGroupBox(QStringLiteral("文字水印历史（按创建时间倒序）"), tab);
    auto* historyLayout = new QVBoxLayout(historyBox);
    m_textHistoryList = new QListWidget(historyBox);
    m_textHistoryList->setSelectionMode(QAbstractItemView::NoSelection);
    historyLayout->addWidget(m_textHistoryList);
    layout->addWidget(historyBox, 1);

    connect(applyButton, &QPushButton::clicked, this, &WatermarkPanel::applyTextToScene);
    connect(saveButton, &QPushButton::clicked, this, &WatermarkPanel::saveTextToHistory);
    connect(m_textColorButton, &QPushButton::clicked, this, &WatermarkPanel::pickTextColor);
    connect(m_backgroundColorButton, &QPushButton::clicked, this, &WatermarkPanel::pickBackgroundColor);
    return tab;
}

QWidget* WatermarkPanel::createImageTab() {
    auto* tab = new QWidget();
    tab->setObjectName(QStringLiteral("tabPage"));
    tab->setAttribute(Qt::WA_StyledBackground, true);
    tab->setAutoFillBackground(true);
    tab->setStyleSheet(styleSheetForDialog());
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(4, 10, 4, 4);
    layout->setSpacing(10);

    auto* form = new QFormLayout();
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    auto* pathRow = new QHBoxLayout();
    m_imagePathEdit = new QLineEdit(tab);
    m_imagePathEdit->setReadOnly(true);
    m_imagePathEdit->setPlaceholderText(QStringLiteral("选择 PNG / JPG / SVG（≤ 10 MB，≤ 4096×4096）"));
    auto* browseButton = new QPushButton(QStringLiteral("浏览…"), tab);
    pathRow->addWidget(m_imagePathEdit, 1);
    pathRow->addWidget(browseButton);

    auto* opacityRow = new QHBoxLayout();
    m_opacitySlider = new QSlider(Qt::Horizontal, tab);
    m_opacitySlider->setRange(0, 100);  // UI 语义：百分比越高越透明
    m_opacitySlider->setValue(0);       // 默认 0%（完全不透明），新添加水印清晰可见
    m_opacitySlider->setToolTip(QStringLiteral("透明度：0% 完全不透明，100% 全透明"));
    m_opacityLabel = new QLabel(tab);
    m_opacityLabel->setMinimumWidth(48);
    opacityRow->addWidget(m_opacitySlider, 1);
    opacityRow->addWidget(m_opacityLabel);

    form->addRow(QStringLiteral("图片文件"), pathRow);
    form->addRow(QStringLiteral("透明度"), opacityRow);
    layout->addLayout(form);

    auto* actions = new QHBoxLayout();
    auto* applyButton = new QPushButton(QStringLiteral("添加至当前场景"), tab);
    applyButton->setObjectName(QStringLiteral("primaryAction"));
    auto* saveButton = new QPushButton(QStringLiteral("保存到历史"), tab);
    actions->addWidget(applyButton);
    actions->addWidget(saveButton);
    actions->addStretch(1);
    layout->addLayout(actions);

    auto* historyBox = new QGroupBox(QStringLiteral("图片水印历史（原图失效时标记资源已失效）"), tab);
    auto* historyLayout = new QVBoxLayout(historyBox);
    m_imageHistoryList = new QListWidget(historyBox);
    m_imageHistoryList->setSelectionMode(QAbstractItemView::NoSelection);
    historyLayout->addWidget(m_imageHistoryList);
    layout->addWidget(historyBox, 1);

    connect(browseButton, &QPushButton::clicked, this, &WatermarkPanel::pickImageFile);
    connect(applyButton, &QPushButton::clicked, this, &WatermarkPanel::applyImageToScene);
    connect(saveButton, &QPushButton::clicked, this, &WatermarkPanel::saveImageToHistory);
    connect(m_opacitySlider, &QSlider::valueChanged, this, [this](int value) {
        updateOpacityLabel();
        emit imageTransparencyEdited(value);
    });
    return tab;
}

void WatermarkPanel::setImageTransparencyPercent(int transparencyPercent) {
    if (m_opacitySlider == nullptr) {
        return;
    }
    const int clamped = std::clamp(transparencyPercent, 0, 100);
    if (m_opacitySlider->value() == clamped) {
        return;
    }
    const QSignalBlocker blocker(m_opacitySlider);
    m_opacitySlider->setValue(clamped);
    updateOpacityLabel();
}

void WatermarkPanel::setStatus(const QString& message, bool isError) {
    m_status->setText(message);
    m_status->setStyleSheet(isError ? QStringLiteral("color: #E5484D;") : QStringLiteral("color: #4CC38A;"));
}

void WatermarkPanel::updateColorButtons() {
    const auto swatch = [](const core::ColorRgba& color) {
        // 按“合成到深色底”后的亮度自动选择黑/白文字，避免深色色块上黑字看不清
        const double alpha = std::clamp(color.a / 255.0, 0.0, 1.0);
        const double red = color.r * alpha + 30.0 * (1.0 - alpha);
        const double green = color.g * alpha + 34.0 * (1.0 - alpha);
        const double blue = color.b * alpha + 43.0 * (1.0 - alpha);
        const double luminance = 0.299 * red + 0.587 * green + 0.114 * blue;
        const QString textColor = luminance > 150.0 ? QStringLiteral("#1E222B") : QStringLiteral("#FFFFFF");
        return QStringLiteral(
                   "background-color: rgba(%1,%2,%3,%4); color: %5; border: 1px solid #4A5261; border-radius: 4px;")
            .arg(color.r)
            .arg(color.g)
            .arg(color.b)
            .arg(QString::number(color.a / 255.0, 'f', 2))
            .arg(textColor);
    };
    m_textColorButton->setStyleSheet(swatch(m_textColor));
    m_backgroundColorButton->setStyleSheet(swatch(m_backgroundColor));
    m_textColorButton->setText(QStringLiteral("文字颜色…"));
    m_backgroundColorButton->setText(QStringLiteral("底框颜色…"));
}

void WatermarkPanel::updateOpacityLabel() {
    if (m_opacitySlider != nullptr && m_opacityLabel != nullptr) {
        m_opacityLabel->setText(QStringLiteral("%1%").arg(m_opacitySlider->value()));
    }
}

void WatermarkPanel::pickTextColor() {
    const QColor chosen =
        QColorDialog::getColor(toQColor(m_textColor), this, QStringLiteral("选择文字颜色"), QColorDialog::ShowAlphaChannel);
    if (chosen.isValid()) {
        m_textColor = toColorRgba(chosen);
        updateColorButtons();
    }
}

void WatermarkPanel::pickBackgroundColor() {
    const QColor chosen = QColorDialog::getColor(toQColor(m_backgroundColor), this, QStringLiteral("选择底框颜色"),
                                                 QColorDialog::ShowAlphaChannel);
    if (chosen.isValid()) {
        m_backgroundColor = toColorRgba(chosen);
        updateColorButtons();
    }
}

void WatermarkPanel::pickImageFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("选择图片水印"), QString(),
        QStringLiteral("图片文件 (*.png *.jpg *.jpeg *.svg);;所有文件 (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    const QFileInfo info(path);
    if (info.size() > static_cast<qint64>(kMaxImageBytes)) {
        setStatus(QStringLiteral("图片超过 10 MB 安全上限"), true);
        return;
    }
    m_imagePathEdit->setText(QDir::toNativeSeparators(path));
    setStatus(QStringLiteral("已选择：%1").arg(info.fileName()), false);
}

core::TextWatermarkPreset WatermarkPanel::collectTextPreset() const {
    core::TextWatermarkPreset preset;
    preset.text = m_textEdit->text().trimmed().toStdString();
    preset.fontSize = m_fontSizeSpin->value();
    preset.textColor = m_textColor;
    preset.bgColor = m_backgroundColor;
    return preset;
}

core::ImageWatermarkPreset WatermarkPanel::collectImagePreset() const {
    core::ImageWatermarkPreset preset;
    preset.imagePath = toWide(QDir::fromNativeSeparators(m_imagePathEdit->text()));
    preset.opacity = core::transparencyPercentToOpacity(m_opacitySlider->value());
    return preset;
}

void WatermarkPanel::applyTextToScene() {
    const core::TextWatermarkPreset preset = collectTextPreset();
    if (preset.text.empty()) {
        setStatus(QStringLiteral("文本内容不能为空"), true);
        return;
    }
    emit textWatermarkRequested(preset);
    setStatus(QStringLiteral("已添加文字水印到当前场景"), false);
}

void WatermarkPanel::saveTextToHistory() {
    core::TextWatermarkPreset preset = collectTextPreset();
    if (preset.text.empty()) {
        setStatus(QStringLiteral("文本内容不能为空"), true);
        return;
    }
    const std::string id = m_history.addText(preset);
    if (id.empty()) {
        setStatus(QStringLiteral("保存失败：%1").arg(QString::fromStdString(m_history.lastError())), true);
        return;
    }
    refreshTextHistory();
    setStatus(QStringLiteral("已保存到文字水印历史"), false);
}

void WatermarkPanel::applyImageToScene() {
    const core::ImageWatermarkPreset preset = collectImagePreset();
    if (preset.imagePath.empty()) {
        setStatus(QStringLiteral("请先选择图片文件"), true);
        return;
    }
    emit imageWatermarkRequested(preset);
    setStatus(QStringLiteral("已添加图片水印到当前场景"), false);
}

void WatermarkPanel::saveImageToHistory() {
    core::ImageWatermarkPreset preset = collectImagePreset();
    if (preset.imagePath.empty()) {
        setStatus(QStringLiteral("请先选择图片文件"), true);
        return;
    }
    const std::string id = m_history.addImage(preset);
    if (id.empty()) {
        setStatus(QStringLiteral("保存失败：%1").arg(QString::fromStdString(m_history.lastError())), true);
        return;
    }
    refreshImageHistory();
    setStatus(QStringLiteral("已保存到图片水印历史"), false);
}

void WatermarkPanel::refreshHistory() {
    refreshTextHistory();
    refreshImageHistory();
}

void WatermarkPanel::refreshTextHistory() {
    if (m_textHistoryList == nullptr) {
        return;
    }
    m_textHistoryList->clear();
    for (const core::TextWatermarkPreset& preset : m_history.textPresets()) {
        auto* row = new QWidget(m_textHistoryList);
        row->setMinimumHeight(38);
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(8, 4, 8, 4);
        layout->setSpacing(8);

        auto* text = new QLabel(QString::fromStdString(preset.text), row);
        auto* meta = new QLabel(QStringLiteral("%1 px").arg(preset.fontSize), row);
        meta->setObjectName(QStringLiteral("historyMeta"));
        layout->addWidget(text, 1);
        layout->addWidget(meta);

        auto* applyButton = new QPushButton(QStringLiteral("应用"), row);
        auto* deleteButton = new QPushButton(QStringLiteral("删除"), row);
        applyButton->setFixedHeight(26);
        deleteButton->setFixedHeight(26);
        // 显式收敛内边距：全局 5px 12px 会撑爆 26px 行高，导致底部被裁切
        applyButton->setStyleSheet(QStringLiteral("padding: 2px 10px;"));
        deleteButton->setStyleSheet(QStringLiteral("padding: 2px 10px;"));
        layout->addWidget(applyButton);
        layout->addWidget(deleteButton);

        const core::TextWatermarkPreset snapshot = preset;
        connect(applyButton, &QPushButton::clicked, this, [this, snapshot]() {
            emit textWatermarkRequested(snapshot);
            setStatus(QStringLiteral("已应用历史文字水印"), false);
        });
        const std::string id = preset.id;
        connect(deleteButton, &QPushButton::clicked, this, [this, id]() {
            if (!m_history.removeById(id)) {
                setStatus(QStringLiteral("删除失败：%1").arg(QString::fromStdString(m_history.lastError())), true);
                return;
            }
            refreshTextHistory();
            setStatus(QStringLiteral("已删除文字水印历史"), false);
        });

        auto* item = new QListWidgetItem(m_textHistoryList);
        // 固定行高必须大于按钮 26px + 上下边距 8px，杜绝底部裁切
        item->setSizeHint(QSize(0, 42));
        m_textHistoryList->setItemWidget(item, row);
    }
    if (m_history.textPresets().empty()) {
        auto* item = new QListWidgetItem(QStringLiteral("暂无文字水印历史"), m_textHistoryList);
        item->setFlags(Qt::NoItemFlags);
        item->setForeground(QColor(0xA6, 0xB2, 0xC4));
    }
}

void WatermarkPanel::refreshImageHistory() {
    if (m_imageHistoryList == nullptr) {
        return;
    }
    m_imageHistoryList->clear();
    for (const core::ImageWatermarkPreset& preset : m_history.imagePresets()) {
        auto* row = new QWidget(m_imageHistoryList);
        row->setMinimumHeight(38);
        auto* layout = new QHBoxLayout(row);
        layout->setContentsMargins(8, 4, 8, 4);
        layout->setSpacing(8);

        const QString fileName = QFileInfo(fromWide(preset.imagePath)).fileName();
        auto* name = new QLabel(fileName.isEmpty() ? QStringLiteral("(未知路径)") : fileName, row);
        layout->addWidget(name, 1);

        auto* meta = new QLabel(
            QStringLiteral("透明度 %1%").arg(core::opacityToTransparencyPercent(static_cast<float>(preset.opacity))),
            row);
        meta->setObjectName(QStringLiteral("historyMeta"));
        layout->addWidget(meta);

        if (preset.isSecurityBlocked || preset.isAssetMissing) {
            auto* invalid = new QLabel(preset.isSecurityBlocked ? QStringLiteral("路径被安全拦截")
                                                                : QStringLiteral("资源已失效"),
                                       row);
            invalid->setObjectName(QStringLiteral("historyInvalid"));
            layout->addWidget(invalid);
        }

        auto* applyButton = new QPushButton(QStringLiteral("应用"), row);
        auto* deleteButton = new QPushButton(QStringLiteral("删除"), row);
        applyButton->setFixedHeight(26);
        deleteButton->setFixedHeight(26);
        applyButton->setStyleSheet(QStringLiteral("padding: 2px 10px;"));
        deleteButton->setStyleSheet(QStringLiteral("padding: 2px 10px;"));
        layout->addWidget(applyButton);
        layout->addWidget(deleteButton);

        const core::ImageWatermarkPreset snapshot = preset;
        connect(applyButton, &QPushButton::clicked, this, [this, snapshot]() {
            if (snapshot.isAssetMissing || snapshot.isSecurityBlocked) {
                setStatus(QStringLiteral("该历史记录的原图已失效，无法应用"), true);
                return;
            }
            emit imageWatermarkRequested(snapshot);
            setStatus(QStringLiteral("已应用历史图片水印"), false);
        });
        const std::string id = preset.id;
        connect(deleteButton, &QPushButton::clicked, this, [this, id]() {
            if (!m_history.removeById(id)) {
                setStatus(QStringLiteral("删除失败：%1").arg(QString::fromStdString(m_history.lastError())), true);
                return;
            }
            refreshImageHistory();
            setStatus(QStringLiteral("已删除图片水印历史"), false);
        });

        auto* item = new QListWidgetItem(m_imageHistoryList);
        // 固定行高必须大于按钮 26px + 上下边距 8px，杜绝底部裁切
        item->setSizeHint(QSize(0, 42));
        m_imageHistoryList->setItemWidget(item, row);
    }
    if (m_history.imagePresets().empty()) {
        auto* item = new QListWidgetItem(QStringLiteral("暂无图片水印历史"), m_imageHistoryList);
        item->setFlags(Qt::NoItemFlags);
        item->setForeground(QColor(0xA6, 0xB2, 0xC4));
    }
}

}  // namespace wpsrecorder::gui
