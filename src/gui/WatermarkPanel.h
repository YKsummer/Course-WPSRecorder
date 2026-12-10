#pragma once

#include <QDialog>

#include "storage/WatermarkHistoryManager.h"

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QSlider;
class QSpinBox;

namespace wpsrecorder::gui {

// 水印配置与历史资产库面板：文字/图片水印添加、保存到历史、一键应用与删除
class WatermarkPanel : public QDialog {
    Q_OBJECT

public:
    explicit WatermarkPanel(QWidget* parent = nullptr);

    // 预览画布滚轮微调透明度后，把面板滑块同步到同一数值（静默，不触发反向事件）
    void setImageTransparencyPercent(int transparencyPercent);

signals:
    void textWatermarkRequested(const wpsrecorder::core::TextWatermarkPreset& preset);
    void imageWatermarkRequested(const wpsrecorder::core::ImageWatermarkPreset& preset);
    // 用户在面板拖动透明度滑块：主控台据此同步预览画布当前选中的图片水印图层
    void imageTransparencyEdited(int transparencyPercent);

private:
    QWidget* createTextTab();
    QWidget* createImageTab();
    void refreshHistory();
    void refreshTextHistory();
    void refreshImageHistory();

    void pickTextColor();
    void pickBackgroundColor();
    void pickImageFile();
    void applyTextToScene();
    void saveTextToHistory();
    void applyImageToScene();
    void saveImageToHistory();
    void setStatus(const QString& message, bool isError);

    core::TextWatermarkPreset collectTextPreset() const;
    core::ImageWatermarkPreset collectImagePreset() const;
    void updateColorButtons();
    void updateOpacityLabel();

    core::WatermarkHistoryManager m_history;
    QLineEdit* m_textEdit = nullptr;
    QSpinBox* m_fontSizeSpin = nullptr;
    QPushButton* m_textColorButton = nullptr;
    QPushButton* m_backgroundColorButton = nullptr;
    QListWidget* m_textHistoryList = nullptr;

    QLineEdit* m_imagePathEdit = nullptr;
    QSlider* m_opacitySlider = nullptr;
    QLabel* m_opacityLabel = nullptr;
    QListWidget* m_imageHistoryList = nullptr;

    QLabel* m_status = nullptr;
    core::ColorRgba m_textColor{255, 255, 255, 217};  // 默认透明度 15%
    core::ColorRgba m_backgroundColor{0, 0, 0, 128};
};

}  // namespace wpsrecorder::gui
