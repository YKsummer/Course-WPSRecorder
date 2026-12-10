#pragma once

#include <QComboBox>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QListView>
#include <QMouseEvent>
#include <QScreen>

#include <algorithm>

namespace wpsrecorder::gui {

// 主控台统一深色下拉框：
// 1. 独立 QListView + 强制向下弹出，杜绝 Fusion 的“中拉/上拉”与遮盖输入框；
// 2. 弹层宽度不小于组合框，行高与配色由主控台 QSS 接管；
// 3. 记录弹层关闭时刻，快速连点第二次时立即收起而不重弹或被吞事件。
class DropdownComboBox : public QComboBox {
public:
    explicit DropdownComboBox(QWidget* parent = nullptr) : QComboBox(parent) {
        auto* listView = new QListView(this);
        listView->setUniformItemSizes(true);
        listView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        listView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        listView->setFrameShape(QFrame::NoFrame);
        setView(listView);
        setMaxVisibleItems(10);
    }

    void showPopup() override {
        QComboBox::showPopup();
        if (QWidget* popup = view() ? view()->window() : nullptr) {
            const QPoint below = mapToGlobal(QPoint(0, height() + 3));
            QRect popupRect(below, QSize(std::max(width(), popup->width()), popup->height()));
            if (QScreen* screen = QGuiApplication::screenAt(below)) {
                const QRect avail = screen->availableGeometry();
                if (popupRect.right() > avail.right()) {
                    popupRect.moveRight(avail.right() - 4);
                }
                if (popupRect.left() < avail.left()) {
                    popupRect.moveLeft(avail.left() + 4);
                }
                if (popupRect.bottom() > avail.bottom()) {
                    const int availBelow = avail.bottom() - below.y() - 4;
                    if (availBelow >= 96) {
                        popupRect.setHeight(availBelow);
                    } else {
                        popupRect.moveBottom(mapToGlobal(QPoint(0, -3)).y());
                    }
                }
            }
            popup->setGeometry(popupRect);
        }
    }

    void hidePopup() override {
        QComboBox::hidePopup();
        m_lastHideTimer.restart();
    }

protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && m_lastHideTimer.isValid() && m_lastHideTimer.elapsed() < 180) {
            // 刚刚因点击组合框自身收起了弹窗：消费本次事件，防止再次重弹或吞点
            m_lastHideTimer.invalidate();
            event->accept();
            return;
        }
        QComboBox::mousePressEvent(event);
    }

private:
    QElapsedTimer m_lastHideTimer;
};

}  // namespace wpsrecorder::gui
