#include "CountdownOverlayWidget.h"

#include <windows.h>

#include <QFont>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QScreen>
#include <QTimer>

namespace wpsrecorder::gui {
namespace {

constexpr int kOverlaySize = 160;

void applyExcludeFromCapture(HWND hwnd) {
    if (hwnd == nullptr) {
        return;
    }
    using SetWindowDisplayAffinityFn = BOOL(WINAPI*)(HWND, DWORD);
    const HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr) {
        return;
    }
    const auto setAffinity =
        reinterpret_cast<SetWindowDisplayAffinityFn>(::GetProcAddress(user32, "SetWindowDisplayAffinity"));
    if (setAffinity != nullptr) {
        constexpr DWORD kWdaExcludeFromCapture = 0x00000011;
        setAffinity(hwnd, kWdaExcludeFromCapture);  // 低版本系统失败不影响倒计时
    }
}

}  // namespace

CountdownOverlayWidget::CountdownOverlayWidget(QWidget* parent)
    : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool |
                           Qt::WindowDoesNotAcceptFocus) {
    setObjectName(QStringLiteral("countdownOverlay"));
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setAttribute(Qt::WA_QuitOnClose, false);
    setFixedSize(kOverlaySize, kOverlaySize);
    m_timer = new QTimer(this);
    m_timer->setInterval(1000);
    connect(m_timer, &QTimer::timeout, this, &CountdownOverlayWidget::onTick);
    // 无焦点浮窗收不到 keyPressEvent，仅在倒计时进行期间启动 40ms Esc 轮询，待机零运行
    m_escPollTimer = new QTimer(this);
    m_escPollTimer->setInterval(40);
    connect(m_escPollTimer, &QTimer::timeout, this, &CountdownOverlayWidget::pollEscapeKey);
    applyExcludeFromCapture(reinterpret_cast<HWND>(winId()));
}

void CountdownOverlayWidget::startCountdown(int seconds) {
    if (m_remaining > 0) {
        return;  // 已在倒计时：忽略重复触发
    }
    if (seconds <= 0) {
        emit countdownFinished();
        return;
    }
    m_remaining = seconds;
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect available = screen->availableGeometry();
        move(available.center() - QPoint(kOverlaySize / 2, kOverlaySize / 2));
    }
    show();
    raise();
    update();
    m_prevEscDown = (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    m_timer->start();
    m_escPollTimer->start();
}

void CountdownOverlayWidget::cancel() {
    if (m_remaining <= 0) {
        return;
    }
    m_timer->stop();
    if (m_escPollTimer != nullptr) {
        m_escPollTimer->stop();
    }
    m_remaining = 0;
    hide();
    emit countdownCancelled();
}

void CountdownOverlayWidget::onTick() {
    --m_remaining;
    if (m_remaining <= 0) {
        m_timer->stop();
        if (m_escPollTimer != nullptr) {
            m_escPollTimer->stop();
        }
        m_remaining = 0;
        hide();
        emit countdownFinished();
        return;
    }
    update();
}

void CountdownOverlayWidget::pollEscapeKey() {
    if (m_remaining <= 0) {
        if (m_escPollTimer != nullptr) {
            m_escPollTimer->stop();
        }
        return;
    }
    const bool escDown = (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    const bool pressed = escDown && !m_prevEscDown;
    m_prevEscDown = escDown;
    if (pressed) {
        cancel();
    }
}

void CountdownOverlayWidget::paintEvent(QPaintEvent* event) {
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QRectF panel = QRectF(rect()).adjusted(6.0, 6.0, -6.0, -6.0);
    painter.setBrush(QColor(24, 29, 38, 225));
    painter.setPen(QPen(QColor(0x3B, 0x82, 0xF6), 2.0));
    painter.drawRoundedRect(panel, 18.0, 18.0);

    QFont numberFont = font();
    numberFont.setPixelSize(64);
    numberFont.setBold(true);
    painter.setFont(numberFont);
    painter.setPen(QColor(0xFF, 0xFF, 0xFF));
    const QRect numberRect(0, static_cast<int>(panel.top()) + 14, kOverlaySize,
                           static_cast<int>(panel.height()) - 40);
    painter.drawText(numberRect, Qt::AlignCenter, QString::number(m_remaining));

    QFont hintFont = font();
    hintFont.setPixelSize(12);
    painter.setFont(hintFont);
    painter.setPen(QColor(0xB3, 0xBE, 0xCD));
    const QRect hintRect(0, static_cast<int>(panel.bottom()) - 30, kOverlaySize, 20);
    painter.drawText(hintRect, Qt::AlignCenter, QStringLiteral("即将开始录制（Esc 取消）"));
}

void CountdownOverlayWidget::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        cancel();
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

}  // namespace wpsrecorder::gui
