#pragma once

#include <QDialog>
#include <QString>

#include <vector>

#include "common/CoreTypes.h"

class QComboBox;
class QPushButton;

namespace wpsrecorder::gui {

// 模态窗口选择对话框：枚举可见顶层窗口 + 刷新 + 抓屏方式说明；
// 废弃旧全屏高亮覆盖层，避免桌面残留红框。返回 DwmGetWindowAttribute 物理矩形。
class WindowPickerDialog : public QDialog {
    Q_OBJECT

public:
    explicit WindowPickerDialog(QWidget* parent = nullptr);

    wpsrecorder::core::RectI selectedRect() const { return m_selectedRect; }
    QString selectedTitle() const { return m_selectedTitle; }
    void* selectedWindow() const { return m_selectedHwnd; }

protected:
    void accept() override;

private:
    struct Candidate {
        void* hwnd = nullptr;
        wpsrecorder::core::RectI physicalRect;
        QString title;
    };

    void buildUi();
    void refreshWindows();

    QComboBox* m_captureModeCombo = nullptr;
    QComboBox* m_windowCombo = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QPushButton* m_okButton = nullptr;
    QPushButton* m_restartButton = nullptr;
    std::vector<Candidate> m_candidates;
    wpsrecorder::core::RectI m_selectedRect{};
    QString m_selectedTitle;
    void* m_selectedHwnd = nullptr;
};

}  // namespace wpsrecorder::gui
