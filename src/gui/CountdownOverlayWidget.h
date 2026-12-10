#pragma once

#include <QWidget>

class QTimer;

namespace wpsrecorder::gui {

// 录制倒计时遮罩：屏幕居中的 160×160 无焦点浮窗，显示 3/5 秒大数字，
// 到点发 countdownFinished()，Esc 取消发 countdownCancelled()。排除录屏捕获。
class CountdownOverlayWidget : public QWidget {
    Q_OBJECT

public:
    explicit CountdownOverlayWidget(QWidget* parent = nullptr);

    void startCountdown(int seconds);
    void cancel();
    bool isRunning() const { return m_remaining > 0; }

signals:
    void countdownFinished();
    void countdownCancelled();

protected:
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void onTick();
    void pollEscapeKey();

    QTimer* m_timer = nullptr;
    QTimer* m_escPollTimer = nullptr;
    bool m_prevEscDown = false;
    int m_remaining = 0;
};

}  // namespace wpsrecorder::gui
