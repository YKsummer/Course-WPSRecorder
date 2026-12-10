#include "ScreenGeometry.h"

#include <windows.h>

#include <QGuiApplication>
#include <QCursor>
#include <QScreen>
#include <QString>

#include <algorithm>

namespace wpsrecorder::gui {
namespace {

struct MonitorSearch {
    QString deviceName;
    RECT physicalRect = {};
    bool found = false;
    POINT testPoint = {};
    bool byPoint = false;
    bool pointFound = false;
};

BOOL CALLBACK monitorEnumProc(HMONITOR monitor, HDC, LPRECT, LPARAM parameter) {
    auto* search = reinterpret_cast<MonitorSearch*>(parameter);
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    const QString deviceName = QString::fromWCharArray(info.szDevice);
    if (search->byPoint) {
        const RECT& rect = info.rcMonitor;
        if (search->testPoint.x >= rect.left && search->testPoint.x < rect.right &&
            search->testPoint.y >= rect.top && search->testPoint.y < rect.bottom) {
            search->physicalRect = rect;
            search->deviceName = deviceName;
            search->pointFound = true;
            search->found = true;
            return FALSE;
        }
        return TRUE;
    }
    if (!search->deviceName.isEmpty() && deviceName.compare(search->deviceName, Qt::CaseInsensitive) == 0) {
        search->physicalRect = info.rcMonitor;
        search->found = true;
        return FALSE;
    }
    return TRUE;
}

QScreen* screenByName(const QString& name) {
    for (QScreen* screen : QGuiApplication::screens()) {
        if (screen->name().compare(name, Qt::CaseInsensitive) == 0) {
            return screen;
        }
    }
    return nullptr;
}

}  // namespace

QRect virtualDesktopLogicalGeometry() {
    QRect geometry;
    for (QScreen* screen : QGuiApplication::screens()) {
        geometry = geometry.united(screen->geometry());
    }
    if (geometry.isEmpty()) {
        geometry = QRect(0, 0, 1920, 1080);
    }
    return geometry;
}

core::RectI logicalToPhysicalRect(const QRect& logicalGlobalRect) {
    core::RectI result;
    if (logicalGlobalRect.width() <= 0 || logicalGlobalRect.height() <= 0) {
        return result;
    }

    QScreen* screen = QGuiApplication::screenAt(logicalGlobalRect.center());
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    if (screen == nullptr) {
        return result;
    }

    MonitorSearch search;
    search.deviceName = screen->name();
    EnumDisplayMonitors(nullptr, nullptr, monitorEnumProc, reinterpret_cast<LPARAM>(&search));

    const QRect screenGeometry = screen->geometry();
    const qreal dpr = std::max<qreal>(1.0, screen->devicePixelRatio());
    const QPoint relativeLogical = logicalGlobalRect.topLeft() - screenGeometry.topLeft();

    if (search.found) {
        // 相对所在屏幕左上角的逻辑偏移 × DPR + 该屏真实物理原点（修复多屏原点误乘）
        result.x = static_cast<int>(search.physicalRect.left) + qRound(relativeLogical.x() * dpr);
        result.y = static_cast<int>(search.physicalRect.top) + qRound(relativeLogical.y() * dpr);
    } else {
        result.x = qRound(logicalGlobalRect.x() * dpr);
        result.y = qRound(logicalGlobalRect.y() * dpr);
    }
    result.width = qRound(logicalGlobalRect.width() * dpr);
    result.height = qRound(logicalGlobalRect.height() * dpr);
    return result;
}

QRect physicalToLogicalRect(const core::RectI& physicalRect) {
    if (physicalRect.width <= 0 || physicalRect.height <= 0) {
        return QRect();
    }
    MonitorSearch search;
    search.byPoint = true;
    search.testPoint.x = physicalRect.x + physicalRect.width / 2;
    search.testPoint.y = physicalRect.y + physicalRect.height / 2;
    EnumDisplayMonitors(nullptr, nullptr, monitorEnumProc, reinterpret_cast<LPARAM>(&search));

    QScreen* screen = search.found ? screenByName(search.deviceName) : nullptr;
    if (screen == nullptr) {
        screen = QGuiApplication::screenAt(QCursor::pos());
    }
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    if (screen == nullptr) {
        return QRect(physicalRect.x, physicalRect.y, physicalRect.width, physicalRect.height);
    }

    const qreal dpr = std::max<qreal>(1.0, screen->devicePixelRatio());
    const QRect screenGeometry = screen->geometry();
    const QPoint origin = search.found ? QPoint(static_cast<int>(search.physicalRect.left),
                                                static_cast<int>(search.physicalRect.top))
                                       : QPoint(qRound(screenGeometry.x() * dpr), qRound(screenGeometry.y() * dpr));
    const QPoint relativePhysical =
        QPoint(physicalRect.x, physicalRect.y) - origin;
    return QRect(screenGeometry.topLeft() + QPoint(qRound(relativePhysical.x() / dpr),
                                                   qRound(relativePhysical.y() / dpr)),
                 QSize(qRound(physicalRect.width / dpr), qRound(physicalRect.height / dpr)));
}

}  // namespace wpsrecorder::gui
