#include "SettingsDialog.h"

#include <windows.h>

#include <shellapi.h>

#include <QCheckBox>
#include <QColor>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPalette>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>

#include "DropdownComboBox.h"
#include "HotkeyLineEdit.h"
#include "MainWindow.h"
#include "WindowPrivilege.h"

namespace wpsrecorder::gui {
namespace {

QString conflictText(const HotkeyValidationResult& result) {
    switch (result.level) {
        case HotkeyConflictLevel::InternalActionConflict:
            return QStringLiteral("与【%1】冲突").arg(QString::fromStdWString(result.conflictTargetName));
        case HotkeyConflictLevel::SystemReservedBlocked:
            return QStringLiteral("不可用：%1").arg(QString::fromStdWString(result.conflictTargetName));
        case HotkeyConflictLevel::ExternalAppOccupied:
            return QStringLiteral("已被%1占用（可强制使用）").arg(QString::fromStdWString(result.conflictTargetName));
        default:
            return QString();
    }
}

}  // namespace

SettingsDialog::SettingsDialog(const HotkeyBindings& bindings, CloseBehavior behavior, bool minimizeMainOnRecord,
                               bool showFloatingBall, const QString& outputDirectory, int captureFps,
                               int audioSampleRate, int encoderPreference, int videoBitrateKbps, int countdownSec,
                               bool recordCursor, bool clickHighlight, int clickHighlightColor,
                               int clickHighlightRadius, const QString& screenshotFormat, QWidget* parent)
    : QDialog(parent), m_bindings(bindings) {
    setWindowTitle(QStringLiteral("设置 · 热键、录制参数与输出"));
    setModal(true);
    setAttribute(Qt::WA_StyledBackground, true);
    buildUi(bindings, behavior, minimizeMainOnRecord, showFloatingBall, outputDirectory, captureFps,
            audioSampleRate, encoderPreference, videoBitrateKbps, countdownSec, recordCursor, clickHighlight,
            clickHighlightColor, clickHighlightRadius, screenshotFormat);
    validateAll();
}

void SettingsDialog::buildUi(const HotkeyBindings& bindings, CloseBehavior behavior, bool minimizeMainOnRecord,
                             bool showFloatingBall, const QString& outputDirectory, int captureFps,
                             int audioSampleRate, int encoderPreference, int videoBitrateKbps, int countdownSec,
                             bool recordCursor, bool clickHighlight, int clickHighlightColor,
                             int clickHighlightRadius, const QString& screenshotFormat) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(18, 14, 18, 14);
    root->setSpacing(10);

    // 宽版双栏 ~4:3 布局（左栏：快捷键/目录/权限；右栏：录制截屏参数/主控台与悬浮球行为）
    auto* columns = new QHBoxLayout();
    columns->setSpacing(14);
    auto* leftCol = new QVBoxLayout();
    leftCol->setSpacing(10);
    auto* rightCol = new QVBoxLayout();
    rightCol->setSpacing(10);

    // -------------------- 左栏 1：全局快捷键 --------------------
    auto* hotkeyBox = new QGroupBox(QStringLiteral("全局快捷键"), this);
    auto* hotkeyWrap = new QVBoxLayout(hotkeyBox);
    hotkeyWrap->setContentsMargins(10, 10, 10, 8);
    hotkeyWrap->setSpacing(6);

    auto* hint = new QLabel(
        QStringLiteral("点击输入框后按下组合键（除 F1~F12 外需含修饰键，Esc 清空）。"), hotkeyBox);
    hint->setWordWrap(true);
    hint->setObjectName(QStringLiteral("dialogHint"));
    hotkeyWrap->addWidget(hint);

    auto* grid = new QGridLayout();
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(4);
    grid->setColumnStretch(3, 1);

    for (int index = 0; index < kHotkeyActionCount; ++index) {
        const auto action = static_cast<HotkeyAction>(index);
        auto* nameLabel = new QLabel(QString::fromStdWString(HotkeyConflictArbiter::actionDisplayName(action)),
                                     hotkeyBox);
        auto* edit = new HotkeyLineEdit(hotkeyBox);
        edit->setBinding(bindings[static_cast<std::size_t>(index)]);
        auto* status = new QLabel(hotkeyBox);
        status->setObjectName(QStringLiteral("hotkeyStatus"));
        auto* swap = new QPushButton(QStringLiteral("交换"), hotkeyBox);
        swap->setVisible(false);
        swap->setFixedHeight(24);

        grid->addWidget(nameLabel, index, 0);
        grid->addWidget(edit, index, 1);
        grid->addWidget(swap, index, 2);
        grid->addWidget(status, index, 3);

        m_edits[static_cast<std::size_t>(index)] = edit;
        m_statuses[static_cast<std::size_t>(index)] = status;
        m_swapButtons[static_cast<std::size_t>(index)] = swap;

        connect(edit, &HotkeyLineEdit::bindingEdited, this, [this]() { validateAll(); });
        connect(swap, &QPushButton::clicked, this, [this, index]() { swapWithConflict(index); });
    }
    hotkeyWrap->addLayout(grid);
    leftCol->addWidget(hotkeyBox);

    // -------------------- 右栏 1：录制与截屏参数 --------------------
    auto* profileBox = new QGroupBox(QStringLiteral("录制与截屏参数"), this);
    auto* profileGrid = new QGridLayout(profileBox);
    profileGrid->setContentsMargins(10, 10, 10, 8);
    profileGrid->setHorizontalSpacing(10);
    profileGrid->setVerticalSpacing(7);
    profileGrid->setColumnStretch(1, 1);

    m_fpsCombo = new DropdownComboBox(profileBox);
    m_fpsCombo->addItem(QStringLiteral("15 fps（超小体积）"), 15);
    m_fpsCombo->addItem(QStringLiteral("24 fps（电影感）"), 24);
    m_fpsCombo->addItem(QStringLiteral("30 fps（推荐）"), 30);
    m_fpsCombo->addItem(QStringLiteral("45 fps"), 45);
    m_fpsCombo->addItem(QStringLiteral("60 fps（高流畅）"), 60);
    m_fpsCombo->addItem(QStringLiteral("120 fps（高刷实验）"), 120);
    const int fpsIndex = m_fpsCombo->findData(captureFps);
    m_fpsCombo->setCurrentIndex(fpsIndex >= 0 ? fpsIndex : 0);

    m_audioRateCombo = new DropdownComboBox(profileBox);
    m_audioRateCombo->addItem(QStringLiteral("48000 Hz（推荐）"), 48000);
    m_audioRateCombo->addItem(QStringLiteral("44100 Hz"), 44100);
    const int rateIndex = m_audioRateCombo->findData(audioSampleRate);
    m_audioRateCombo->setCurrentIndex(rateIndex >= 0 ? rateIndex : 0);

    m_encoderCombo = new DropdownComboBox(profileBox);
    m_encoderCombo->addItem(QStringLiteral("自动选择（优先硬件加速）"), 0);
    m_encoderCombo->addItem(QStringLiteral("NVIDIA NVENC（硬件）"), 1);
    m_encoderCombo->addItem(QStringLiteral("Intel QSV（硬件）"), 2);
    m_encoderCombo->addItem(QStringLiteral("AMD AMF（硬件）"), 3);
    m_encoderCombo->addItem(QStringLiteral("软件编码 libx264（兼容）"), 4);
    const int encoderIndex = m_encoderCombo->findData(encoderPreference);
    m_encoderCombo->setCurrentIndex(encoderIndex >= 0 ? encoderIndex : 0);

    m_videoBitrateCombo = new DropdownComboBox(profileBox);
    m_videoBitrateCombo->addItem(QStringLiteral("自动（推荐）"), 0);
    m_videoBitrateCombo->addItem(QStringLiteral("2500 kbps（标清省流）"), 2500);
    m_videoBitrateCombo->addItem(QStringLiteral("5000 kbps（高清标准）"), 5000);
    m_videoBitrateCombo->addItem(QStringLiteral("10000 kbps（超清高画质）"), 10000);
    m_videoBitrateCombo->addItem(QStringLiteral("20000 kbps（极致原画）"), 20000);
    const int bitrateIndex = m_videoBitrateCombo->findData(videoBitrateKbps);
    m_videoBitrateCombo->setCurrentIndex(bitrateIndex >= 0 ? bitrateIndex : 0);

    m_countdownCombo = new DropdownComboBox(profileBox);
    m_countdownCombo->addItem(QStringLiteral("关闭"), 0);
    m_countdownCombo->addItem(QStringLiteral("3 秒"), 3);
    m_countdownCombo->addItem(QStringLiteral("5 秒"), 5);
    const int countdownIndex = m_countdownCombo->findData(countdownSec);
    m_countdownCombo->setCurrentIndex(countdownIndex >= 0 ? countdownIndex : 0);

    m_screenshotFormatCombo = new DropdownComboBox(profileBox);
    m_screenshotFormatCombo->addItem(QStringLiteral("PNG（无损推荐）"), QStringLiteral("PNG"));
    m_screenshotFormatCombo->addItem(QStringLiteral("JPG（小体积）"), QStringLiteral("JPG"));
    m_screenshotFormatCombo->addItem(QStringLiteral("BMP（原始位图）"), QStringLiteral("BMP"));
    const int shotFmtIndex = m_screenshotFormatCombo->findData(screenshotFormat.trimmed().toUpper());
    m_screenshotFormatCombo->setCurrentIndex(shotFmtIndex >= 0 ? shotFmtIndex : 0);

    m_recordCursorCheck = new QCheckBox(QStringLiteral("录制鼠标指针"), profileBox);
    m_recordCursorCheck->setChecked(recordCursor);

    m_clickHighlightCheck = new QCheckBox(QStringLiteral("鼠标点击高亮"), profileBox);
    m_clickHighlightCheck->setChecked(clickHighlight);
    m_clickColorCombo = new DropdownComboBox(profileBox);
    m_clickColorCombo->addItem(QStringLiteral("科技蓝"), 0);
    m_clickColorCombo->addItem(QStringLiteral("珊瑚红"), 1);
    m_clickColorCombo->addItem(QStringLiteral("琥珀金"), 2);
    m_clickColorCombo->addItem(QStringLiteral("翠绿"), 3);
    const int colorIndex = m_clickColorCombo->findData(clickHighlightColor);
    m_clickColorCombo->setCurrentIndex(colorIndex >= 0 ? colorIndex : 0);
    m_clickRadiusCombo = new DropdownComboBox(profileBox);
    m_clickRadiusCombo->addItem(QStringLiteral("28px"), 28);
    m_clickRadiusCombo->addItem(QStringLiteral("38px"), 38);
    m_clickRadiusCombo->addItem(QStringLiteral("48px"), 48);
    const int radiusIndex = m_clickRadiusCombo->findData(clickHighlightRadius);
    m_clickRadiusCombo->setCurrentIndex(radiusIndex >= 0 ? radiusIndex : 1);

    const auto syncHighlightControls = [this]() {
        const bool enabled = m_clickHighlightCheck->isChecked();
        m_clickColorCombo->setEnabled(enabled);
        m_clickRadiusCombo->setEnabled(enabled);
    };
    connect(m_clickHighlightCheck, &QCheckBox::toggled, this, [syncHighlightControls](bool) { syncHighlightControls(); });
    syncHighlightControls();

    const auto addProfileRow = [profileBox, profileGrid](int row, const QString& labelText,
                                                         DropdownComboBox* combo) {
        auto* label = new QLabel(labelText, profileBox);
        profileGrid->addWidget(label, row, 0);
        profileGrid->addWidget(combo, row, 1);
    };
    addProfileRow(0, QStringLiteral("视频帧率"), m_fpsCombo);
    addProfileRow(1, QStringLiteral("音频采样率"), m_audioRateCombo);
    addProfileRow(2, QStringLiteral("视频编码器"), m_encoderCombo);
    addProfileRow(3, QStringLiteral("视频码率"), m_videoBitrateCombo);
    addProfileRow(4, QStringLiteral("录制倒计时"), m_countdownCombo);
    addProfileRow(5, QStringLiteral("截屏保存格式"), m_screenshotFormatCombo);

    auto* cursorCheckRow = new QWidget(profileBox);
    auto* cursorCheckLayout = new QHBoxLayout(cursorCheckRow);
    cursorCheckLayout->setContentsMargins(0, 0, 0, 0);
    cursorCheckLayout->setSpacing(14);
    cursorCheckLayout->addWidget(m_recordCursorCheck);
    cursorCheckLayout->addWidget(m_clickHighlightCheck);
    cursorCheckLayout->addStretch(1);
    auto* cursorLabel = new QLabel(QStringLiteral("鼠标指针"), profileBox);
    profileGrid->addWidget(cursorLabel, 6, 0);
    profileGrid->addWidget(cursorCheckRow, 6, 1);

    auto* highlightStyleRow = new QWidget(profileBox);
    auto* highlightStyleLayout = new QHBoxLayout(highlightStyleRow);
    highlightStyleLayout->setContentsMargins(0, 0, 0, 0);
    highlightStyleLayout->setSpacing(8);
    highlightStyleLayout->addWidget(m_clickColorCombo, 1);
    highlightStyleLayout->addWidget(m_clickRadiusCombo);
    auto* highlightLabel = new QLabel(QStringLiteral("点击高亮样式"), profileBox);
    profileGrid->addWidget(highlightLabel, 7, 0);
    profileGrid->addWidget(highlightStyleRow, 7, 1);

    auto* profileHint = new QLabel(
        QStringLiteral("硬编不可用自动回退 libx264；码率选“自动”走 CRF，指定码率对软/硬编生效。"),
        profileBox);
    profileHint->setObjectName(QStringLiteral("dialogHint"));
    profileHint->setWordWrap(true);
    profileGrid->addWidget(profileHint, 8, 0, 1, 2);
    rightCol->addWidget(profileBox);

    // -------------------- 右栏 2：主控台与悬浮球行为（合并紧凑卡片） --------------------
    auto* behaviorBox = new QGroupBox(QStringLiteral("主控台与悬浮球行为"), this);
    auto* behaviorLayout = new QVBoxLayout(behaviorBox);
    behaviorLayout->setContentsMargins(10, 10, 10, 8);
    behaviorLayout->setSpacing(6);

    auto* closeRow = new QHBoxLayout();
    closeRow->setSpacing(10);
    auto* closeTitle = new QLabel(QStringLiteral("关闭主控台："), behaviorBox);
    m_quitRadio = new QRadioButton(QStringLiteral("直接退出"), behaviorBox);
    m_ballRadio = new QRadioButton(QStringLiteral("最小化到悬浮球"), behaviorBox);
    if (behavior == CloseBehavior::MinimizeToFloatingBall) {
        m_ballRadio->setChecked(true);
    } else {
        m_quitRadio->setChecked(true);
    }
    closeRow->addWidget(closeTitle);
    closeRow->addWidget(m_quitRadio);
    closeRow->addWidget(m_ballRadio);
    closeRow->addStretch(1);
    behaviorLayout->addLayout(closeRow);

    m_minimizeOnRecordCheck =
        new QCheckBox(QStringLiteral("开始录制时自动最小化主控台到托盘（停止后呼出）"), behaviorBox);
    m_minimizeOnRecordCheck->setChecked(minimizeMainOnRecord);
    behaviorLayout->addWidget(m_minimizeOnRecordCheck);

    m_showFloatingBallCheck = new QCheckBox(QStringLiteral("显示桌面悬浮球"), behaviorBox);
    m_showFloatingBallCheck->setChecked(showFloatingBall);
    m_showFloatingBallCheck->setToolTip(QStringLiteral("关闭后可用系统托盘或热键 Ctrl+Alt+H 唤回主控台重新开启"));
    behaviorLayout->addWidget(m_showFloatingBallCheck);
    rightCol->addWidget(behaviorBox);
    rightCol->addStretch(1);

    // -------------------- 左栏 2：录制输出目录 --------------------
    auto* outputBox = new QGroupBox(QStringLiteral("录制输出目录"), this);
    auto* outputLayout = new QHBoxLayout(outputBox);
    outputLayout->setContentsMargins(10, 10, 10, 8);
    m_outputDirEdit = new QLineEdit(outputBox);
    m_outputDirEdit->setText(QDir::toNativeSeparators(outputDirectory));
    m_outputDirEdit->setPlaceholderText(QStringLiteral("留空则保存在程序目录的 WPSRecorder 文件夹"));
    QPalette outputPalette = m_outputDirEdit->palette();
    outputPalette.setColor(QPalette::PlaceholderText, QColor(0x8C, 0x97, 0xA8));
    m_outputDirEdit->setPalette(outputPalette);
    auto* browseButton = new QPushButton(QStringLiteral("浏览…"), outputBox);
    outputLayout->addWidget(m_outputDirEdit, 1);
    outputLayout->addWidget(browseButton);
    connect(browseButton, &QPushButton::clicked, this, [this]() {
        const QString directory = QFileDialog::getExistingDirectory(
            this, QStringLiteral("选择录制输出目录"),
            m_outputDirEdit->text().isEmpty() ? QString() : QDir::fromNativeSeparators(m_outputDirEdit->text()));
        if (!directory.isEmpty()) {
            m_outputDirEdit->setText(QDir::toNativeSeparators(directory));
        }
    });
    leftCol->addWidget(outputBox);

    // -------------------- 左栏 3：运行权限 --------------------
    auto* privilegeBox = new QGroupBox(QStringLiteral("运行权限"), this);
    auto* privilegeLayout = new QVBoxLayout(privilegeBox);
    privilegeLayout->setContentsMargins(10, 10, 10, 8);
    privilegeLayout->setSpacing(6);
    auto* privilegeHint = new QLabel(
        QStringLiteral("默认普通权限（零 UAC）；录制管理员窗口时可临时提权重启。"), privilegeBox);
    privilegeHint->setObjectName(QStringLiteral("dialogHint"));
    privilegeHint->setWordWrap(true);
    privilegeLayout->addWidget(privilegeHint);
    auto* restartAsAdminButton = new QPushButton(QStringLiteral("以管理员身份重启"), privilegeBox);
    connect(restartAsAdminButton, &QPushButton::clicked, this, [this, restartAsAdminButton]() {
        QWidget* owner = parentWidget();
        restartAsAdministrator(this, restartAsAdminButton, [this, owner]() {
            done(QDialog::Rejected);
            QTimer::singleShot(0, owner, [owner]() {
                if (auto* mainWindow = qobject_cast<MainWindow*>(owner)) {
                    mainWindow->forceQuitForRestart();
                } else {
                    QCoreApplication::exit(0);
                }
            });
        });
    });
    privilegeLayout->addWidget(restartAsAdminButton, 0, Qt::AlignLeft);
    leftCol->addWidget(privilegeBox);
    leftCol->addStretch(1);

    columns->addLayout(leftCol, 1);
    columns->addLayout(rightCol, 1);
    root->addLayout(columns, 1);

    // -------------------- 底部：冲突摘要 + 保存/取消 --------------------
    auto* footerRow = new QHBoxLayout();
    footerRow->setSpacing(10);
    m_summary = new QLabel(this);
    m_summary->setWordWrap(true);
    m_summary->setObjectName(QStringLiteral("dialogSummary"));
    footerRow->addWidget(m_summary, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("保存"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);
    footerRow->addWidget(buttons, 0);
    root->addLayout(footerRow);

    setStyleSheet(QStringLiteral(
        "QDialog { background-color: #1E222B; color: #D7DEEA; }"
        "QGroupBox { border: 1px solid #2A303C; border-radius: 6px; margin-top: 10px; padding-top: 6px; }"
        "QGroupBox::title { subcontrol-origin: margin; left: 10px; color: #C3CDDB; }"
        "QLabel { color: #D7DEEA; }"
        "QLineEdit { background-color: #12161D; border: 1px solid #2A303C; border-radius: 4px; padding: 5px 8px;"
        " color: #E7EDF7; }"
        "QLineEdit:focus { border-color: #4C8DF5; }"
        "QPushButton { background-color: #2A303C; border: none; border-radius: 4px; padding: 5px 12px;"
        " color: #E7EDF7; }"
        "QPushButton:hover { background-color: #34404F; }"
        "QRadioButton, QCheckBox { padding: 2px; color: #D7DEEA; }"
        "QComboBox { combobox-popup: 0; background-color: #151A22; color: #E7EDF7;"
        " border: 1px solid #2A303C; border-radius: 4px; padding: 3px 8px; min-height: 22px; }"
        "QComboBox:hover { border-color: #4A5A75; background-color: #1A202B; }"
        "QComboBox:on, QComboBox:focus { border-color: #3B82F6; }"
        "QComboBox QAbstractItemView { background-color: #181D26; color: #E2E8F0; border: 1px solid #354154;"
        " selection-background-color: #274B87; selection-color: #FFFFFF; }"
        "#dialogHint { color: #B3BECD; font-size: 12px; }"
        "#hotkeyStatus { color: #F5B942; }"
        "#dialogSummary { color: #E5484D; }"));
    setMinimumSize(780, 560);
    resize(820, 610);
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        resize(size().boundedTo(avail.size()));
    }
}

int SettingsDialog::findInternalConflict(int index) const {
    const HotkeyBindings current = [this]() {
        HotkeyBindings bindings{};
        for (int i = 0; i < kHotkeyActionCount; ++i) {
            bindings[static_cast<std::size_t>(i)] = m_edits[static_cast<std::size_t>(i)]->binding();
        }
        return bindings;
    }();
    const HotkeyBinding candidate = current[static_cast<std::size_t>(index)];
    if (candidate.isEmpty()) {
        return -1;
    }
    for (int other = 0; other < kHotkeyActionCount; ++other) {
        if (other == index) {
            continue;
        }
        const HotkeyBinding& existing = current[static_cast<std::size_t>(other)];
        if (existing.virtualKey == candidate.virtualKey && existing.ctrl == candidate.ctrl &&
            existing.alt == candidate.alt && existing.shift == candidate.shift && existing.win == candidate.win) {
            return other;
        }
    }
    return -1;
}

void SettingsDialog::validateAll() {
    HotkeyBindings current{};
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        current[static_cast<std::size_t>(i)] = m_edits[static_cast<std::size_t>(i)]->binding();
    }

    bool hasBlocking = false;
    bool hasExternal = false;
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        const auto action = static_cast<HotkeyAction>(index);
        const HotkeyBinding candidate = current[static_cast<std::size_t>(index)];
        auto* status = m_statuses[static_cast<std::size_t>(index)];
        auto* swap = m_swapButtons[static_cast<std::size_t>(index)];
        auto* edit = m_edits[static_cast<std::size_t>(index)];

        if (candidate.isEmpty()) {
            status->clear();
            swap->setVisible(false);
            edit->showConflict(HotkeyConflictLevel::None, QString());
            continue;
        }
        const HotkeyValidationResult result =
            HotkeyConflictArbiter::validate(action, current, candidate, /*probeSystemConflict=*/true);
        status->setText(conflictText(result));
        swap->setVisible(result.level == HotkeyConflictLevel::InternalActionConflict);
        edit->showConflict(result.level, conflictText(result));
        hasBlocking = hasBlocking || result.isBlocking();
        hasExternal = hasExternal || (result.level == HotkeyConflictLevel::ExternalAppOccupied);
    }

    if (hasBlocking) {
        m_summary->setText(QStringLiteral("存在冲突的快捷键，请更换或使用「一键交换」后再保存。"));
    } else if (hasExternal) {
        m_summary->setText(QStringLiteral("部分热键已被其他程序占用，保存时会再次确认。"));
    } else {
        m_summary->clear();
    }
}

void SettingsDialog::swapWithConflict(int index) {
    const int other = findInternalConflict(index);
    if (other < 0) {
        return;
    }
    auto* editA = m_edits[static_cast<std::size_t>(index)];
    auto* editB = m_edits[static_cast<std::size_t>(other)];
    const HotkeyBinding a = editA->binding();
    const HotkeyBinding b = editB->binding();
    editA->setBinding(b);
    editB->setBinding(a);
    validateAll();
}

void SettingsDialog::accept() {
    validateAll();
    HotkeyBindings current{};
    bool hasBlocking = false;
    bool hasExternal = false;
    for (int i = 0; i < kHotkeyActionCount; ++i) {
        current[static_cast<std::size_t>(i)] = m_edits[static_cast<std::size_t>(i)]->binding();
    }
    for (int index = 0; index < kHotkeyActionCount; ++index) {
        if (current[static_cast<std::size_t>(index)].isEmpty()) {
            continue;
        }
        const HotkeyValidationResult result = HotkeyConflictArbiter::validate(
            static_cast<HotkeyAction>(index), current, current[static_cast<std::size_t>(index)], true);
        hasBlocking = hasBlocking || result.isBlocking();
        hasExternal = hasExternal || result.level == HotkeyConflictLevel::ExternalAppOccupied;
    }
    if (hasBlocking) {
        return;  // 阻断级冲突：保持对话框打开，状态行已标红
    }
    if (hasExternal) {
        const auto answer = QMessageBox::warning(
            this, QStringLiteral("热键可能无法响应"),
            QStringLiteral("检测到部分热键已被其他后台程序占用，录制中可能无法响应。\n仍要使用并保存吗？"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
    }
    m_bindings = current;
    QDialog::accept();
}

CloseBehavior SettingsDialog::closeBehavior() const {
    return (m_ballRadio != nullptr && m_ballRadio->isChecked()) ? CloseBehavior::MinimizeToFloatingBall
                                                                : CloseBehavior::Quit;
}

bool SettingsDialog::minimizeMainOnRecord() const {
    return m_minimizeOnRecordCheck != nullptr ? m_minimizeOnRecordCheck->isChecked() : true;
}

bool SettingsDialog::showFloatingBall() const {
    return m_showFloatingBallCheck != nullptr ? m_showFloatingBallCheck->isChecked() : true;
}

QString SettingsDialog::outputDirectory() const {
    return m_outputDirEdit != nullptr ? QDir::fromNativeSeparators(m_outputDirEdit->text().trimmed()) : QString();
}

int SettingsDialog::captureFps() const {
    return m_fpsCombo != nullptr ? m_fpsCombo->currentData().toInt() : 30;
}

int SettingsDialog::audioSampleRate() const {
    return m_audioRateCombo != nullptr ? m_audioRateCombo->currentData().toInt() : 48000;
}

int SettingsDialog::encoderPreference() const {
    return m_encoderCombo != nullptr ? m_encoderCombo->currentData().toInt() : 0;
}

int SettingsDialog::videoBitrateKbps() const {
    return m_videoBitrateCombo != nullptr ? m_videoBitrateCombo->currentData().toInt() : 0;
}

int SettingsDialog::countdownSec() const {
    return m_countdownCombo != nullptr ? m_countdownCombo->currentData().toInt() : 0;
}

bool SettingsDialog::recordCursorEnabled() const {
    return m_recordCursorCheck != nullptr ? m_recordCursorCheck->isChecked() : true;
}

bool SettingsDialog::clickHighlightEnabled() const {
    return m_clickHighlightCheck != nullptr && m_clickHighlightCheck->isChecked();
}

int SettingsDialog::clickHighlightColor() const {
    return m_clickColorCombo != nullptr ? m_clickColorCombo->currentData().toInt() : 0;
}

int SettingsDialog::clickHighlightRadius() const {
    return m_clickRadiusCombo != nullptr ? m_clickRadiusCombo->currentData().toInt() : 38;
}

QString SettingsDialog::screenshotFormat() const {
    return m_screenshotFormatCombo != nullptr ? m_screenshotFormatCombo->currentData().toString()
                                              : QStringLiteral("PNG");
}

}  // namespace wpsrecorder::gui
