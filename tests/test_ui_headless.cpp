#include "ui/ThemeStyle.hpp"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QMainWindow>
#include <QPalette>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QWidget>

#include <obs-module.h>

#include <iostream>
#include <string>
#include <vector>

// Provide obs_current_module stub so ThemeStyle.cpp links cleanly outside OBS.
extern "C" obs_module_t *obs_current_module(void)
{
    return nullptr;
}

namespace {

int g_failed = 0;
std::vector<std::string> g_qtWarnings;

void expect(bool cond, const char *expr, int line)
{
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define EXPECT(cond) expect((cond), #cond, __LINE__)

void captureQtMessages(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    if (msg.contains(QLatin1String("propagateSizeHints"))) {
        return;
    }
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
        g_qtWarnings.push_back(msg.toStdString());
    }
}

QPalette makePalette(bool dark)
{
    QPalette pal;
    if (dark) {
        pal.setColor(QPalette::Window, QColor(0x1e, 0x20, 0x28));
        pal.setColor(QPalette::Base, QColor(0x15, 0x17, 0x1d));
        pal.setColor(QPalette::WindowText, QColor(0xe8, 0xea, 0xf0));
        pal.setColor(QPalette::Text, QColor(0xe8, 0xea, 0xf0));
        pal.setColor(QPalette::Button, QColor(0x2d, 0x31, 0x3d));
        pal.setColor(QPalette::ButtonText, QColor(0xe8, 0xea, 0xf0));
    } else {
        pal.setColor(QPalette::Window, QColor(0xf3, 0xf4, 0xf6));
        pal.setColor(QPalette::Base, QColor(0xff, 0xff, 0xff));
        pal.setColor(QPalette::WindowText, QColor(0x1f, 0x24, 0x30));
        pal.setColor(QPalette::Text, QColor(0x1f, 0x24, 0x30));
        pal.setColor(QPalette::Button, QColor(0xe5, 0xe7, 0xeb));
        pal.setColor(QPalette::ButtonText, QColor(0x1f, 0x24, 0x30));
    }
    return pal;
}

void testThemeStyleDarkAndLight(QApplication &app)
{
    for (const bool dark : {true, false}) {
        app.setPalette(makePalette(dark));
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        EXPECT(t.dark == dark);
        EXPECT(!t.bgWindow.isEmpty());
        EXPECT(!t.bgSurface.isEmpty());
        EXPECT(!t.textPrimary.isEmpty());
        EXPECT(!t.pvwBorder.isEmpty());
        EXPECT(!t.pgmBorder.isEmpty());
        EXPECT(!t.verticalBorder.isEmpty());
        EXPECT(t.pvwBorder != t.pgmBorder);
        EXPECT(t.verticalBorder != t.pvwBorder);
        EXPECT(t.verticalBorder != t.pgmBorder);

        for (const auto tone : {ThemeStyle::Tone::Neutral, ThemeStyle::Tone::Info,
                                ThemeStyle::Tone::Success, ThemeStyle::Tone::Warning,
                                ThemeStyle::Tone::Danger}) {
            const ThemeStyle::BadgeColors b = ThemeStyle::badge(t, tone);
            EXPECT(!b.bg.isEmpty() && !b.fg.isEmpty() && !b.border.isEmpty());
        }

        QDialog dlg;
        dlg.setStyleSheet(ThemeStyle::dialogBaseQss(t));
        dlg.show();
        app.processEvents();
        dlg.close();
    }
    std::cout << "[PASS] testThemeStyleDarkAndLight\n";
}

void testStatusBarGpuWidget(QApplication &app)
{
    app.setPalette(makePalette(true));
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);

    QMainWindow mw;
    mw.resize(1280, 720);
    auto *btn = new QPushButton(QStringLiteral("GPU: 42%"), mw.statusBar());
    btn->setObjectName(QStringLiteral("InputSwitcherObsStatusGpu"));
    btn->setFlat(true);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setProperty("alertState", QStringLiteral("none"));
    btn->setStyleSheet(QStringLiteral(
        "QPushButton#InputSwitcherObsStatusGpu {"
        "  background: transparent;"
        "  border: none;"
        "  border-left: 1px solid %1;"
        "  border-radius: 0px;"
        "  margin: 0px;"
        "  padding: 0px 8px;"
        "  height: auto;"
        "  max-height: none;"
        "  color: %2;"
        "  font-size: 11px;"
        "  font-weight: 500;"
        "}"
        "QPushButton#InputSwitcherObsStatusGpu:hover {"
        "  background-color: %3;"
        "  color: %4;"
        "}"
        "QPushButton#InputSwitcherObsStatusGpu[alertState=\"warn\"] {"
        "  color: %5;"
        "  font-weight: 700;"
        "}"
    ).arg(t.borderSubtle, t.textSecondary, t.bgButtonHover, t.textPrimary, warn.fg));
    mw.statusBar()->addPermanentWidget(btn);
    mw.show();
    app.processEvents();

    EXPECT(btn->isVisible());
    EXPECT(btn->width() > 30 && btn->height() >= 14);

    btn->setProperty("alertState", QStringLiteral("warn"));
    ThemeStyle::repolish(btn);
    app.processEvents();

    mw.statusBar()->removeWidget(btn);
    delete btn;
    std::cout << "[PASS] testStatusBarGpuWidget\n";
}

void testVerticalSettingsScrollNoCollapse(QApplication &app)
{
    QDialog dlg;
    dlg.resize(560, 680);
    dlg.setMinimumSize(520, 480);

    auto *outer = new QVBoxLayout(&dlg);
    auto *scroll = new QScrollArea(&dlg);
    scroll->setWidgetResizable(true);
    auto *container = new QWidget(scroll);
    auto *lay = new QVBoxLayout(container);

    auto *group = new QGroupBox(QStringLiteral("Recording"), container);
    group->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *form = new QFormLayout(group);

    auto *fmtCombo = new QComboBox(group);
    fmtCombo->addItems({QStringLiteral("Hybrid MP4"), QStringLiteral("MKV"), QStringLiteral("MP4")});
    auto *encCombo = new QComboBox(group);
    encCombo->addItems({QStringLiteral("Dedicated"), QStringLiteral("Shared Pool")});
    auto *bitrateSpin = new QSpinBox(group);
    bitrateSpin->setRange(500, 50000);
    bitrateSpin->setValue(8000);
    auto *cleanFeedHint = new QLabel(
        QStringLiteral("Dedicated encoder forced when any layer is excluded from Clean Feed recording."),
        group);
    cleanFeedHint->setWordWrap(true);
    cleanFeedHint->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);

    form->addRow(QStringLiteral("Format:"), fmtCombo);
    form->addRow(QStringLiteral("Encoder:"), encCombo);
    form->addRow(QStringLiteral("Bitrate:"), bitrateSpin);
    form->addRow(cleanFeedHint);

    lay->addWidget(group);
    lay->addStretch(1);
    scroll->setWidget(container);
    outer->addWidget(scroll);

    dlg.show();
    for (const bool showHint : {false, true, false, true}) {
        cleanFeedHint->setVisible(showHint);
        encCombo->setEnabled(!showHint);
        app.processEvents();
        EXPECT(fmtCombo->height() >= 20);
        EXPECT(encCombo->height() >= 20);
        EXPECT(bitrateSpin->height() >= 20);
    }
    dlg.close();
    std::cout << "[PASS] testVerticalSettingsScrollNoCollapse\n";
}

void testMidiVelocitySpinBox3Digits(QApplication &app)
{
    QDialog dlg;
    auto *lay = new QVBoxLayout(&dlg);
    auto *velSpin = new QSpinBox(&dlg);
    velSpin->setRange(0, 127);
    velSpin->setMinimumWidth(70);
    velSpin->setValue(127);
    lay->addWidget(velSpin);
    dlg.show();
    app.processEvents();

    EXPECT(velSpin->value() == 127);
    EXPECT(velSpin->width() >= 70);
    EXPECT(velSpin->text() == QStringLiteral("127"));
    dlg.close();
    std::cout << "[PASS] testMidiVelocitySpinBox3Digits\n";
}

} // namespace

int main(int argc, char **argv)
{
    qInstallMessageHandler(captureQtMessages);
    QApplication app(argc, argv);

    testThemeStyleDarkAndLight(app);
    testStatusBarGpuWidget(app);
    testVerticalSettingsScrollNoCollapse(app);
    testMidiVelocitySpinBox3Digits(app);

    if (!g_qtWarnings.empty()) {
        std::cerr << "\n[FAIL] Unexpected Qt warnings/errors:\n";
        for (const auto &w : g_qtWarnings) {
            std::cerr << "  - " << w << "\n";
        }
        return 1;
    }
    if (g_failed != 0) {
        std::cerr << "\n[FAIL] " << g_failed << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "\n[OK] All headless Qt6 UI tests passed (0 Qt warnings).\n";
    return 0;
}
