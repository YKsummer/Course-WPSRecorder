#include "WindowPicker.h"

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>

#include <iterator>
#include <utility>

#include "MainWindow.h"
#include "WindowPrivilege.h"
#include "common/DynamicApiLoader.h"
#include "common/SystemProbe.h"

namespace wpsrecorder::gui {
namespace {

constexpr DWORD kDwmwaExtendedFrameBounds = 9;
constexpr DWORD kDwmwaCloaked = 14;

using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);

DwmGetWindowAttributeFn dwmGetWindowAttribute() {
    static const DwmGetWindowAttributeFn cached =
        wpsrecorder::common::DynamicApiLoader::resolve<DwmGetWindowAttributeFn>(L"dwmapi.dll",
                                                                               "DwmGetWindowAttribute");
    return cached;
}

bool windowPhysicalRect(HWND hwnd, RECT& outRect) {
    const DwmGetWindowAttributeFn getter = dwmGetWindowAttribute();
    if (getter != nullptr) {
        RECT bounds = {};
        if (SUCCEEDED(getter(hwnd, kDwmwaExtendedFrameBounds, &bounds, sizeof(bounds))) &&
            bounds.right > bounds.left && bounds.bottom > bounds.top) {
            outRect = bounds;
            return true;
        }
    }
    return GetWindowRect(hwnd, &outRect) != FALSE;
}

bool isCloaked(HWND hwnd) {
    const DwmGetWindowAttributeFn getter = dwmGetWindowAttribute();
    if (getter == nullptr) {
        return false;
    }
    DWORD cloaked = 0;
    return SUCCEEDED(getter(hwnd, kDwmwaCloaked, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

struct RawCandidate {
    void* hwnd = nullptr;
    wpsrecorder::core::RectI rect;
    QString title;
};

struct EnumContext {
    std::vector<RawCandidate>* candidates = nullptr;
};

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM parameter) {
    auto* context = reinterpret_cast<EnumContext*>(parameter);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || hwnd == GetShellWindow()) {
        return TRUE;
    }
    const LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == GetCurrentProcessId()) {
        return TRUE;
    }
    wchar_t title[512] = {};
    if (GetWindowTextW(hwnd, title, static_cast<int>(std::size(title))) == 0) {
        return TRUE;
    }
    if (isCloaked(hwnd)) {
        return TRUE;
    }
    RECT rect = {};
    if (!windowPhysicalRect(hwnd, rect)) {
        return TRUE;
    }
    const int width = static_cast<int>(rect.right - rect.left);
    const int height = static_cast<int>(rect.bottom - rect.top);
    if (width <= 8 || height <= 8) {
        return TRUE;
    }
    wpsrecorder::core::RectI physical;
    physical.x = static_cast<int>(rect.left);
    physical.y = static_cast<int>(rect.top);
    physical.width = width;
    physical.height = height;
    RawCandidate candidate;
    candidate.hwnd = hwnd;
    candidate.rect = physical;
    candidate.title = QString::fromWCharArray(title);
    context->candidates->push_back(std::move(candidate));
    return TRUE;
}

}  // namespace

WindowPickerDialog::WindowPickerDialog(QWidget* parent) : QDialog(parent) {
    setWindowTitle(QStringLiteral("选择录制窗口"));
    setModal(true);
    setAttribute(Qt::WA_StyledBackground, true);
    buildUi();
    refreshWindows();
}

void WindowPickerDialog::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(20, 18, 20, 16);
    root->setSpacing(10);

    auto* guide = new QLabel(
        QStringLiteral("1. 打开需要录制的应用\n2. 点击“选择窗口”挑选目标应用\n3. 点击“确定”锁定窗口"),
        this);
    guide->setWordWrap(true);
    guide->setObjectName(QStringLiteral("dialogHint"));
    root->addWidget(guide);

    auto* note = new QLabel(QStringLiteral("注意：录制过程中请勿最小化或关闭目标窗口，否则画面会停留在最后一帧。"), this);
    note->setWordWrap(true);
    note->setObjectName(QStringLiteral("dialogNote"));
    root->addWidget(note);

    auto* captureLayout = new QHBoxLayout();
    captureLayout->addWidget(new QLabel(QStringLiteral("抓屏方式："), this));
    m_captureModeCombo = new QComboBox(this);
    m_captureModeCombo->addItem(QStringLiteral("GDI/DWM 兼容模式"), 0);
    m_captureModeCombo->addItem(QStringLiteral("WGC 模式（支持后台与遮挡窗口）"), 1);
    // Win10 1903+/Win11 默认 WGC；Win7/旧版 Win10 禁用 WGC 并默认 GDI/DWM 兼容模式
    const bool wgcSupported = wpsrecorder::common::SystemProbe::detectOsVersion().isWin10_1903OrGreater;
    if (auto* model = qobject_cast<QStandardItemModel*>(m_captureModeCombo->model())) {
        if (QStandardItem* item = model->item(1)) {
            item->setEnabled(wgcSupported);
        }
    }
    m_captureModeCombo->setCurrentIndex(wgcSupported ? 1 : 0);
    captureLayout->addWidget(m_captureModeCombo, 1);
    root->addLayout(captureLayout);

    auto* windowLayout = new QHBoxLayout();
    windowLayout->addWidget(new QLabel(QStringLiteral("选择窗口："), this));
    m_windowCombo = new QComboBox(this);
    windowLayout->addWidget(m_windowCombo, 1);
    m_refreshButton = new QPushButton(QStringLiteral("⟳"), this);
    m_refreshButton->setToolTip(QStringLiteral("刷新窗口列表"));
    m_refreshButton->setFixedWidth(34);
    windowLayout->addWidget(m_refreshButton);
    root->addLayout(windowLayout);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_okButton = buttons->button(QDialogButtonBox::Ok);
    m_okButton->setText(QStringLiteral("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(buttons, &QDialogButtonBox::accepted, this, &WindowPickerDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_refreshButton, &QPushButton::clicked, this, [this]() { refreshWindows(); });
    connect(m_windowCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) { m_okButton->setEnabled(index >= 0); });

    // 普通权限下的一键提权入口：仅在未提权时显示，与“确定/取消”同排左侧
    auto* bottomRow = new QHBoxLayout();
    bottomRow->setContentsMargins(0, 0, 0, 0);
    m_restartButton = new QPushButton(QStringLiteral("以管理员身份重启"), this);
    m_restartButton->setToolTip(QStringLiteral("以管理员权限重启本程序，启用防遮挡硬追踪"));
    m_restartButton->setVisible(!isCurrentProcessElevated());
    connect(m_restartButton, &QPushButton::clicked, this, [this]() {
        QWidget* owner = parentWidget();
        restartAsAdministrator(this, m_restartButton, [this, owner]() {
            done(QDialog::Rejected);
            // 关闭本对话框后回到主事件循环再强制退出，避免在嵌套 exec() 内 quit 失效
            QTimer::singleShot(0, owner, [owner]() {
                if (auto* mainWindow = qobject_cast<MainWindow*>(owner)) {
                    mainWindow->forceQuitForRestart();
                } else {
                    QCoreApplication::exit(0);
                }
            });
        });
    });
    bottomRow->addWidget(m_restartButton);
    bottomRow->addStretch(1);
    bottomRow->addWidget(buttons);
    root->addLayout(bottomRow);

    setStyleSheet(QStringLiteral(
        "QDialog { background-color: #1E222B; color: #D7DEEA; }"
        "QComboBox { background-color: #12161D; border: 1px solid #2A303C; border-radius: 4px; padding: 5px 8px; }"
        "QPushButton { background-color: #2A303C; border: none; border-radius: 4px; padding: 5px 12px;"
        " color: #E7EDF7; }"
        "QPushButton:hover { background-color: #34404F; }"
        "#dialogHint { color: #C8D2E0; }"
        "#dialogNote { color: #F5B942; }"));
    resize(560, 320);
}

void WindowPickerDialog::refreshWindows() {
    m_candidates.clear();
    std::vector<RawCandidate> raw;
    EnumContext context;
    context.candidates = &raw;
    EnumWindows(enumWindowsProc, reinterpret_cast<LPARAM>(&context));
    m_candidates.reserve(raw.size());
    for (const RawCandidate& item : raw) {
        Candidate candidate;
        candidate.hwnd = item.hwnd;
        candidate.physicalRect = item.rect;
        candidate.title = item.title;
        m_candidates.push_back(std::move(candidate));
    }
    const QSignalBlocker blocker(m_windowCombo);
    m_windowCombo->clear();
    for (const Candidate& candidate : m_candidates) {
        m_windowCombo->addItem(QStringLiteral("%1（%2 × %3）")
                                   .arg(candidate.title)
                                   .arg(candidate.physicalRect.width)
                                   .arg(candidate.physicalRect.height));
    }
    if (!m_candidates.empty()) {
        m_windowCombo->setCurrentIndex(0);
    }
    m_okButton->setEnabled(!m_candidates.empty());
}

void WindowPickerDialog::accept() {
    const int index = m_windowCombo->currentIndex();
    if (index < 0 || index >= static_cast<int>(m_candidates.size())) {
        return;
    }
    const Candidate& candidate = m_candidates[static_cast<std::size_t>(index)];
    m_selectedHwnd = candidate.hwnd;
    m_selectedRect = candidate.physicalRect;
    m_selectedTitle = candidate.title;
    QDialog::accept();
}

}  // namespace wpsrecorder::gui
