#include "HotkeyLineEdit.h"

#include <QAction>
#include <QKeyEvent>
#include <QToolButton>

namespace wpsrecorder::gui {
namespace {

bool isPureModifierKey(int key) {
    switch (key) {
        case Qt::Key_Control:
        case Qt::Key_Shift:
        case Qt::Key_Alt:
        case Qt::Key_Meta:
        case Qt::Key_AltGr:
        case Qt::Key_CapsLock:
        case Qt::Key_NumLock:
        case Qt::Key_ScrollLock:
            return true;
        default:
            return false;
    }
}

}  // namespace

HotkeyLineEdit::HotkeyLineEdit(QWidget* parent) : QLineEdit(parent) {
    setReadOnly(true);
    setPlaceholderText(QStringLiteral("点击后按下组合键（Esc 清空）"));
    setAlignment(Qt::AlignCenter);
    setMinimumWidth(190);

    auto* clearAction = addAction(QIcon(QStringLiteral(":/icons/close.svg")), QLineEdit::TrailingPosition);
    clearAction->setToolTip(QStringLiteral("清空并禁用该热键"));
    connect(clearAction, &QAction::triggered, this, [this]() { clearBinding(); });
}

void HotkeyLineEdit::setBinding(const HotkeyBinding& binding) {
    m_binding = binding;
    refreshText();
}

void HotkeyLineEdit::clearBinding() {
    m_binding = HotkeyBinding{};
    refreshText();
    showConflict(HotkeyConflictLevel::None, QString());
    emit bindingEdited();
}

void HotkeyLineEdit::refreshText() {
    setText(QString::fromStdWString(m_binding.toDisplayString()));
}

void HotkeyLineEdit::showConflict(HotkeyConflictLevel level, const QString& message) {
    switch (level) {
        case HotkeyConflictLevel::InternalActionConflict:
        case HotkeyConflictLevel::SystemReservedBlocked:
            setStyleSheet(QStringLiteral("QLineEdit { border: 1px solid #E5484D; color: #FF8A8F; }"));
            setToolTip(message);
            break;
        case HotkeyConflictLevel::ExternalAppOccupied:
            setStyleSheet(QStringLiteral("QLineEdit { border: 1px solid #F5B942; color: #F5B942; }"));
            setToolTip(message);
            break;
        default:
            setStyleSheet(QString());
            setToolTip(QString());
            break;
    }
}

void HotkeyLineEdit::focusInEvent(QFocusEvent* event) {
    QLineEdit::focusInEvent(event);
    selectAll();
}

void HotkeyLineEdit::keyPressEvent(QKeyEvent* event) {
    const int key = event->key();
    if (key == Qt::Key_Tab || key == Qt::Key_Backtab) {
        QLineEdit::keyPressEvent(event);  // 保持对话框内焦点切换
        return;
    }
    if (key == Qt::Key_Escape) {
        clearBinding();
        return;
    }
    if (isPureModifierKey(key)) {
        return;  // 孤立修饰键不产生绑定
    }

    HotkeyBinding candidate;
    candidate.ctrl = event->modifiers().testFlag(Qt::ControlModifier);
    candidate.alt = event->modifiers().testFlag(Qt::AltModifier);
    candidate.shift = event->modifiers().testFlag(Qt::ShiftModifier);
    candidate.win = event->modifiers().testFlag(Qt::MetaModifier);
    candidate.virtualKey = static_cast<unsigned int>(event->nativeVirtualKey());
    if (candidate.virtualKey == 0) {
        candidate.virtualKey = static_cast<unsigned int>(key);
    }

    std::wstring reason;
    if (!HotkeyConflictArbiter::isLegalBinding(candidate, &reason)) {
        showConflict(HotkeyConflictLevel::SystemReservedBlocked, QString::fromStdWString(reason));
        return;
    }

    m_binding = candidate;
    refreshText();
    showConflict(HotkeyConflictLevel::None, QString());
    emit bindingEdited();
}

}  // namespace wpsrecorder::gui
