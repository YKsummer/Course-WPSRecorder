#pragma once

#include <QLineEdit>

#include "HotkeyConflictArbiter.h"

namespace wpsrecorder::gui {

// 自定义按键捕获器：过滤孤立修饰键、拦截 Tab（交还焦点）与 Esc（清空禁用）
class HotkeyLineEdit : public QLineEdit {
    Q_OBJECT

public:
    explicit HotkeyLineEdit(QWidget* parent = nullptr);

    const HotkeyBinding& binding() const { return m_binding; }
    void setBinding(const HotkeyBinding& binding);
    void clearBinding();

    void showConflict(HotkeyConflictLevel level, const QString& message);

signals:
    void bindingEdited();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;

private:
    void refreshText();

    HotkeyBinding m_binding;
};

}  // namespace wpsrecorder::gui
