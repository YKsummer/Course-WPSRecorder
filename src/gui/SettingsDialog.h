#pragma once

#include <QDialog>

#include <array>

#include "CloseBehavior.h"
#include "HotkeyConflictArbiter.h"

class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QCheckBox;

namespace wpsrecorder::gui {

class DropdownComboBox;
class HotkeyLineEdit;

// 全局快捷键与关闭行为设置：三级冲突可视化标红 / 一键交换 / 琥珀色强制覆盖
class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    SettingsDialog(const HotkeyBindings& bindings, CloseBehavior behavior, bool minimizeMainOnRecord,
                   bool showFloatingBall, const QString& outputDirectory, int captureFps, int audioSampleRate,
                   int encoderPreference, int videoBitrateKbps, int countdownSec, bool recordCursor,
                   bool clickHighlight, int clickHighlightColor, int clickHighlightRadius,
                   const QString& screenshotFormat, QWidget* parent = nullptr);

    HotkeyBindings bindings() const { return m_bindings; }
    CloseBehavior closeBehavior() const;
    bool minimizeMainOnRecord() const;
    bool showFloatingBall() const;
    QString outputDirectory() const;
    int captureFps() const;
    int audioSampleRate() const;
    int encoderPreference() const;
    int videoBitrateKbps() const;
    int countdownSec() const;
    bool recordCursorEnabled() const;
    bool clickHighlightEnabled() const;
    int clickHighlightColor() const;
    int clickHighlightRadius() const;
    QString screenshotFormat() const;

protected:
    void accept() override;

private:
    void buildUi(const HotkeyBindings& bindings, CloseBehavior behavior, bool minimizeMainOnRecord,
                 bool showFloatingBall, const QString& outputDirectory, int captureFps, int audioSampleRate,
                 int encoderPreference, int videoBitrateKbps, int countdownSec, bool recordCursor,
                 bool clickHighlight, int clickHighlightColor, int clickHighlightRadius,
                 const QString& screenshotFormat);
    void validateAll();
    int findInternalConflict(int index) const;
    void swapWithConflict(int index);

    std::array<HotkeyLineEdit*, kHotkeyActionCount> m_edits{};
    std::array<QLabel*, kHotkeyActionCount> m_statuses{};
    std::array<QPushButton*, kHotkeyActionCount> m_swapButtons{};
    QLabel* m_summary = nullptr;
    QRadioButton* m_quitRadio = nullptr;
    QRadioButton* m_ballRadio = nullptr;
    QCheckBox* m_minimizeOnRecordCheck = nullptr;
    QCheckBox* m_showFloatingBallCheck = nullptr;
    QLineEdit* m_outputDirEdit = nullptr;
    DropdownComboBox* m_fpsCombo = nullptr;
    DropdownComboBox* m_audioRateCombo = nullptr;
    DropdownComboBox* m_encoderCombo = nullptr;
    DropdownComboBox* m_videoBitrateCombo = nullptr;
    DropdownComboBox* m_countdownCombo = nullptr;
    DropdownComboBox* m_screenshotFormatCombo = nullptr;
    QCheckBox* m_recordCursorCheck = nullptr;
    QCheckBox* m_clickHighlightCheck = nullptr;
    DropdownComboBox* m_clickColorCombo = nullptr;
    DropdownComboBox* m_clickRadiusCombo = nullptr;
    HotkeyBindings m_bindings;
};

}  // namespace wpsrecorder::gui
