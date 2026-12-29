#include "ui/ThemeStyle.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/bmem.h>

#include <QApplication>
#include <QEvent>
#include <QFile>
#include <QMetaObject>
#include <QPalette>
#include <QPointer>
#include <QStyle>
#include <QTimer>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <memory>

namespace ThemeStyle {

namespace {

QColor blendColors(const QColor &base, const QColor &overlay, double overlayWeight)
{
    const double w = std::clamp(overlayWeight, 0.0, 1.0);
    const double inv = 1.0 - w;
    return QColor(
        std::clamp(static_cast<int>(std::lround(base.red() * inv + overlay.red() * w)), 0, 255),
        std::clamp(static_cast<int>(std::lround(base.green() * inv + overlay.green() * w)), 0, 255),
        std::clamp(static_cast<int>(std::lround(base.blue() * inv + overlay.blue() * w)), 0, 255));
}

QColor shiftLightness(const QColor &c, double deltaL)
{
    float h = 0.0f;
    float s = 0.0f;
    float l = 0.0f;
    float a = 1.0f;
    c.getHslF(&h, &s, &l, &a);
    const float nextL = std::clamp(l + static_cast<float>(deltaL), 0.0f, 1.0f);
    QColor out;
    out.setHslF(h < 0.0f ? 0.0f : h, std::clamp(s, 0.0f, 1.0f), nextL, a);
    return out;
}

QPointer<ThemeNotifier> g_notifier;
bool g_themeShutDown = false;
std::unique_ptr<QIcon> g_appIcon;
bool g_appIconLoaded = false;

void obsThemeFrontendCallback(enum obs_frontend_event event, void *privateData)
{
    try {
        if (!privateData) {
            return;
        }
        auto *notifier = static_cast<ThemeNotifier *>(privateData);
        if (event == OBS_FRONTEND_EVENT_EXIT) {
            notifier->handleObsExit();
        } else if (event == OBS_FRONTEND_EVENT_THEME_CHANGED) {
            QPointer<ThemeNotifier> guard(notifier);
            QMetaObject::invokeMethod(
                notifier,
                [guard]() {
                    if (guard) {
                        guard->handleObsThemeChanged();
                    }
                },
                Qt::QueuedConnection);
        }
    } catch (...) {
    }
}

} // namespace

// ============================================================================
// ThemeNotifier
// ============================================================================

ThemeNotifier *ThemeNotifier::instance()
{
    if (g_themeShutDown) {
        return nullptr;
    }
    if (!g_notifier) {
        g_notifier = new ThemeNotifier(QCoreApplication::instance());
    }
    return g_notifier.data();
}

ThemeNotifier::ThemeNotifier(QObject *parent)
    : QObject(parent)
{
    debounceTimer_ = new QTimer(this);
    debounceTimer_->setSingleShot(true);
    debounceTimer_->setInterval(20);
    connect(debounceTimer_, &QTimer::timeout, this, &ThemeNotifier::themeChanged);

    if (qApp) {
        qApp->installEventFilter(this);
    }

    obs_frontend_add_event_callback(&obsThemeFrontendCallback, this);
    callbackRegistered_.store(true, std::memory_order_release);
}

ThemeNotifier::~ThemeNotifier()
{
    shutDown_.store(true, std::memory_order_release);
    if (debounceTimer_) {
        debounceTimer_->stop();
    }
    if (qApp) {
        qApp->removeEventFilter(this);
    }
    callbackRegistered_.store(false, std::memory_order_release);
}

void ThemeNotifier::handleObsThemeChanged()
{
    scheduleEmit();
}

void ThemeNotifier::handleObsExit()
{
    shutDown_.store(true, std::memory_order_release);
    if (callbackRegistered_.exchange(false, std::memory_order_acq_rel)) {
        obs_frontend_remove_event_callback(&obsThemeFrontendCallback, this);
    }
}

bool ThemeNotifier::eventFilter(QObject *watched, QEvent *event)
{
    if (!shutDown_.load(std::memory_order_acquire) && watched == qApp && event) {
        if (event->type() == QEvent::ApplicationPaletteChange) {
            scheduleEmit();
        }
    }
    return QObject::eventFilter(watched, event);
}

void ThemeNotifier::scheduleEmit()
{
    if (shutDown_.load(std::memory_order_acquire) || !debounceTimer_) {
        return;
    }
    debounceTimer_->start();
}

// ============================================================================
// Detection & Semantic Tokens
// ============================================================================

bool isDarkTheme()
{
    const QPalette pal = qApp ? qApp->palette() : QPalette();
    const QColor win = pal.color(QPalette::Window);
    const QColor txt = pal.color(QPalette::WindowText);
    const qreal delta = txt.lightnessF() - win.lightnessF();
    if (std::abs(delta) >= 0.15) {
        return delta > 0.0;
    }
    return obs_frontend_is_theme_dark();
}

Tokens tokens()
{
    Tokens t;
    t.dark = isDarkTheme();

    const QPalette pal = qApp ? qApp->palette() : QPalette();
    QColor palWin = pal.color(QPalette::Window);
    QColor palBase = pal.color(QPalette::Base);
    QColor palText = pal.color(QPalette::WindowText);
    QColor palBtn = pal.color(QPalette::Button);

    if (t.dark) {
        if (palWin.lightnessF() > 0.32 || palWin.lightnessF() < 0.04) {
            palWin = QColor(0x1b, 0x1d, 0x24);
        }
        if (palBase.lightnessF() > 0.34 || palBase.lightnessF() < 0.04) {
            palBase = shiftLightness(palWin, -0.03);
        }
        if (palText.lightnessF() < 0.72) {
            palText = QColor(0xe6, 0xe8, 0xec);
        }
        if (palBtn.lightnessF() > 0.38 || palBtn.lightnessF() < 0.10) {
            palBtn = shiftLightness(palWin, 0.08);
        }

        t.bgWindowColor = palWin;
        t.bgSurfaceColor = shiftLightness(palWin, 0.045);
        t.bgSurfaceRaisedColor = shiftLightness(palWin, 0.095);
        t.bgInputColor = shiftLightness(palWin, -0.035);

        const QColor bgInputDis = shiftLightness(palWin, 0.015);
        const QColor bgHeader = shiftLightness(palWin, 0.065);
        const QColor bgAltRow = shiftLightness(t.bgInputColor, 0.025);
        const QColor btnBg = blendColors(palBtn, t.bgSurfaceRaisedColor, 0.5);
        const QColor btnHover = shiftLightness(btnBg, 0.06);
        const QColor btnPressed = shiftLightness(btnBg, -0.03);
        const QColor btnDisabled = shiftLightness(palWin, 0.02);

        const QColor borderSubtle = shiftLightness(palWin, 0.11);
        const QColor borderDefault = shiftLightness(palWin, 0.16);
        const QColor borderStrong = shiftLightness(palWin, 0.23);

        const QColor textSec = blendColors(palText, palWin, 0.18);
        const QColor textMuted = blendColors(palText, palWin, 0.40);
        const QColor textDis = blendColors(palText, palWin, 0.58);

        t.bgWindow = t.bgWindowColor.name();
        t.bgSurface = t.bgSurfaceColor.name();
        t.bgSurfaceRaised = t.bgSurfaceRaisedColor.name();
        t.bgInput = t.bgInputColor.name();
        t.bgInputDisabled = bgInputDis.name();
        t.bgHeader = bgHeader.name();
        t.bgAltRow = bgAltRow.name();
        t.bgButton = btnBg.name();
        t.bgButtonHover = btnHover.name();
        t.bgButtonPressed = btnPressed.name();
        t.bgButtonDisabled = btnDisabled.name();

        t.borderSubtle = borderSubtle.name();
        t.borderDefault = borderDefault.name();
        t.borderStrong = borderStrong.name();
        t.borderFocus = QStringLiteral("#3b82f6");

        t.textPrimary = palText.name();
        t.textSecondary = textSec.name();
        t.textMuted = textMuted.name();
        t.textDisabled = textDis.name();
        t.textAccent = QStringLiteral("#93c5fd");

        t.accent = QStringLiteral("#2563eb");
        t.accentHover = QStringLiteral("#1d4ed8");
        t.accentBorder = QStringLiteral("#60a5fa");
        t.accentText = QStringLiteral("#ffffff");
        t.accentSubtleBg = QStringLiteral("#1e3a8a");
        t.accentSubtleBorder = QStringLiteral("#3b82f6");
        t.accentSubtleFg = QStringLiteral("#dbeafe");

        t.sliderGroove = shiftLightness(palWin, 0.07).name();
        t.sliderHandle = QStringLiteral("#e6e8ec");
        t.sliderHandleHover = QStringLiteral("#ffffff");
        t.sliderHandleBorder = QStringLiteral("#6b7280");
        t.sliderHandleDisabled = QStringLiteral("#4d525c");

        t.pvwBorder = QStringLiteral("#2ecc71");
        t.pvwTintBg = QStringLiteral("#1d2e24");
        t.pvwBadgeBg = QStringLiteral("#2ecc71");
        t.pvwBadgeFg = QStringLiteral("#0f1f15");
        t.pvwLabelFg = QStringLiteral("#2ecc71");

        t.pgmBorder = QStringLiteral("#e53935");
        t.pgmTintBg = QStringLiteral("#331d1f");
        t.pgmBadgeBg = QStringLiteral("#e53935");
        t.pgmBadgeFg = QStringLiteral("#ffffff");
        t.pgmLabelFg = QStringLiteral("#ff6b6b");

        t.pvwHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #143625, stop:0.5 #1b4332, stop:1 #143625)");
        t.pgmHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #45151a, stop:0.5 #591c22, stop:1 #45151a)");
        t.verticalBorder = QStringLiteral("#8b5cf6");
        t.verticalTintBg = QStringLiteral("#1d1830");
        t.verticalBadgeBg = QStringLiteral("#7c3aed");
        t.verticalBadgeFg = QStringLiteral("#ffffff");
        t.verticalLabelFg = QStringLiteral("#c4b5fd");
        t.verticalHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #261b47, stop:0.5 #31235c, stop:1 #261b47)");

        t.dskOnAirBorder = QStringLiteral("#fbbf24");
        t.dskOccupiedFg = QStringLiteral("#fbbf24");
        t.afvActiveBorder = QStringLiteral("#22d3ee");
        t.soloActiveBorder = QStringLiteral("#fbbf24");
        t.monitorActiveBorder = QStringLiteral("#2dd4bf");
        t.busActiveBorder = QStringLiteral("#4ade80");

        t.cutKeyBg = QStringLiteral("#8f1d24");
        t.cutKeyHover = QStringLiteral("#b71c1c");
        t.cutKeyPressed = QStringLiteral("#e53935");
        t.cutKeyBorder = QStringLiteral("#d32f2f");
        t.transKeyBg = QStringLiteral("#1e6b36");
        t.transKeyHover = QStringLiteral("#278846");
        t.transKeyPressed = QStringLiteral("#2ecc71");
        t.transKeyBorder = QStringLiteral("#2ecc71");
        t.mergeKeyBg = QStringLiteral("#1565c0");
        t.mergeKeyHover = QStringLiteral("#1976d2");
        t.mergeKeyPressed = QStringLiteral("#2196f3");
        t.mergeKeyBorder = QStringLiteral("#42a5f5");
        t.tbarHandleGradient = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #f9fafb, stop:0.5 #e5e7eb, stop:1 #d1d5db)");

        t.vuReadoutSilent = QStringLiteral("#64748b");
        t.vuReadoutNominal = QStringLiteral("#4ade80");
        t.vuReadoutWarn = QStringLiteral("#fbbf24");
        t.vuReadoutClip = QStringLiteral("#f87171");

        t.logInfoColor = QColor(0x93, 0xc5, 0xfd);
        t.logSuccessColor = QColor(0x86, 0xef, 0xac);
        t.logWarnColor = QColor(0xfb, 0xbf, 0x24);
        t.logDangerColor = QColor(0xf8, 0x71, 0x71);
        t.logMutedColor = QColor(0x8b, 0x93, 0xa2);
        t.tableCurrentTextColor = QColor(0xff, 0xff, 0xff);
        t.comboHeaderBgColor = QColor(0x0b, 0x12, 0x20);
        t.comboHeaderFgColor = QColor(0x93, 0xc5, 0xfd);
    } else {
        if (palWin.lightnessF() < 0.72) {
            palWin = QColor(0xd8, 0xdc, 0xe2);
        }
        if (palBase.lightnessF() < 0.80) {
            palBase = QColor(0xf8, 0xf9, 0xfb);
        }
        if (palText.lightnessF() > 0.30) {
            palText = QColor(0x11, 0x18, 0x27);
        }
        if (palBtn.lightnessF() < 0.75) {
            palBtn = QColor(0xef, 0xf1, 0xf5);
        }

        t.bgWindowColor = palWin;
        t.bgSurfaceColor = blendColors(palWin, QColor(0xff, 0xff, 0xff), 0.68);
        t.bgSurfaceRaisedColor = QColor(0xff, 0xff, 0xff);
        t.bgInputColor = QColor(0xff, 0xff, 0xff);

        const QColor bgInputDis = blendColors(palWin, QColor(0xff, 0xff, 0xff), 0.30);
        const QColor bgHeader = shiftLightness(palWin, -0.04);
        const QColor bgAltRow = QColor(0xf3, 0xf5, 0xf8);
        const QColor btnBg = blendColors(palBtn, QColor(0xff, 0xff, 0xff), 0.45);
        const QColor btnHover = shiftLightness(btnBg, -0.06);
        const QColor btnPressed = shiftLightness(btnBg, -0.12);
        const QColor btnDisabled = blendColors(palWin, QColor(0xff, 0xff, 0xff), 0.25);

        const QColor borderSubtle = shiftLightness(palWin, -0.12);
        const QColor borderDefault = shiftLightness(palWin, -0.20);
        const QColor borderStrong = shiftLightness(palWin, -0.32);

        const QColor textSec = blendColors(palText, palWin, 0.22);
        const QColor textMuted = blendColors(palText, palWin, 0.44);
        const QColor textDis = blendColors(palText, palWin, 0.58);

        t.bgWindow = t.bgWindowColor.name();
        t.bgSurface = t.bgSurfaceColor.name();
        t.bgSurfaceRaised = t.bgSurfaceRaisedColor.name();
        t.bgInput = t.bgInputColor.name();
        t.bgInputDisabled = bgInputDis.name();
        t.bgHeader = bgHeader.name();
        t.bgAltRow = bgAltRow.name();
        t.bgButton = btnBg.name();
        t.bgButtonHover = btnHover.name();
        t.bgButtonPressed = btnPressed.name();
        t.bgButtonDisabled = btnDisabled.name();

        t.borderSubtle = borderSubtle.name();
        t.borderDefault = borderDefault.name();
        t.borderStrong = borderStrong.name();
        t.borderFocus = QStringLiteral("#2563eb");

        t.textPrimary = palText.name();
        t.textSecondary = textSec.name();
        t.textMuted = textMuted.name();
        t.textDisabled = textDis.name();
        t.textAccent = QStringLiteral("#1d4ed8");

        t.accent = QStringLiteral("#2563eb");
        t.accentHover = QStringLiteral("#1d4ed8");
        t.accentBorder = QStringLiteral("#1d4ed8");
        t.accentText = QStringLiteral("#ffffff");
        t.accentSubtleBg = QStringLiteral("#dbeafe");
        t.accentSubtleBorder = QStringLiteral("#60a5fa");
        t.accentSubtleFg = QStringLiteral("#1e3a8a");

        t.sliderGroove = shiftLightness(palWin, -0.16).name();
        t.sliderHandle = QStringLiteral("#ffffff");
        t.sliderHandleHover = QStringLiteral("#f8fafc");
        t.sliderHandleBorder = QStringLiteral("#64748b");
        t.sliderHandleDisabled = QStringLiteral("#cbd5e1");

        t.pvwBorder = QStringLiteral("#16a34a");
        t.pvwTintBg = QStringLiteral("#dcfce7");
        t.pvwBadgeBg = QStringLiteral("#16a34a");
        t.pvwBadgeFg = QStringLiteral("#ffffff");
        t.pvwLabelFg = QStringLiteral("#15803d");

        t.pgmBorder = QStringLiteral("#dc2626");
        t.pgmTintBg = QStringLiteral("#fee2e2");
        t.pgmBadgeBg = QStringLiteral("#dc2626");
        t.pgmBadgeFg = QStringLiteral("#ffffff");
        t.pgmLabelFg = QStringLiteral("#b91c1c");

        t.pvwHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #bbf7d0, stop:0.5 #dcfce7, stop:1 #bbf7d0)");
        t.pgmHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #fecaca, stop:0.5 #fee2e2, stop:1 #fecaca)");
        t.verticalBorder = QStringLiteral("#7c3aed");
        t.verticalTintBg = QStringLiteral("#ede9fe");
        t.verticalBadgeBg = QStringLiteral("#7c3aed");
        t.verticalBadgeFg = QStringLiteral("#ffffff");
        t.verticalLabelFg = QStringLiteral("#5b21b6");
        t.verticalHeaderBg = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #ddd6fe, stop:0.5 #ede9fe, stop:1 #ddd6fe)");

        t.dskOnAirBorder = QStringLiteral("#b45309");
        t.dskOccupiedFg = QStringLiteral("#b45309");
        t.afvActiveBorder = QStringLiteral("#0891b2");
        t.soloActiveBorder = QStringLiteral("#b45309");
        t.monitorActiveBorder = QStringLiteral("#0f766e");
        t.busActiveBorder = QStringLiteral("#15803d");

        t.cutKeyBg = QStringLiteral("#c62828");
        t.cutKeyHover = QStringLiteral("#b71c1c");
        t.cutKeyPressed = QStringLiteral("#991b1b");
        t.cutKeyBorder = QStringLiteral("#991b1b");
        t.transKeyBg = QStringLiteral("#15803d");
        t.transKeyHover = QStringLiteral("#166534");
        t.transKeyPressed = QStringLiteral("#14532d");
        t.transKeyBorder = QStringLiteral("#166534");
        t.mergeKeyBg = QStringLiteral("#1d4ed8");
        t.mergeKeyHover = QStringLiteral("#1e40af");
        t.mergeKeyPressed = QStringLiteral("#1e3a8a");
        t.mergeKeyBorder = QStringLiteral("#1e40af");
        t.tbarHandleGradient = QStringLiteral(
            "qlineargradient(x1:0, y1:0, x2:0, y2:1, stop:0 #ffffff, stop:0.5 #f1f5f9, stop:1 #cbd5e1)");

        t.vuReadoutSilent = QStringLiteral("#64748b");
        t.vuReadoutNominal = QStringLiteral("#15803d");
        t.vuReadoutWarn = QStringLiteral("#b45309");
        t.vuReadoutClip = QStringLiteral("#b91c1c");

        t.logInfoColor = QColor(0x1d, 0x4e, 0xd8);
        t.logSuccessColor = QColor(0x15, 0x80, 0x3d);
        t.logWarnColor = QColor(0xb4, 0x53, 0x09);
        t.logDangerColor = QColor(0xb9, 0x1c, 0x1c);
        t.logMutedColor = QColor(0x64, 0x74, 0x8b);
        t.tableCurrentTextColor = QColor(0x0f, 0x17, 0x2a);
        t.comboHeaderBgColor = QColor(0xe2, 0xe8, 0xf0);
        t.comboHeaderFgColor = QColor(0x1e, 0x3a, 0x8a);
    }

    t.liveBg = QStringLiteral("#c62828");
    t.liveBorder = QStringLiteral("#ef5350");
    t.recBg = QStringLiteral("#b71c1c");
    t.recBorder = QStringLiteral("#e53935");
    t.ftbActiveBg = QStringLiteral("#c62828");
    t.ftbActiveBorder = QStringLiteral("#ff5252");
    t.muteActiveBg = QStringLiteral("#c62828");
    t.muteActiveBorder = QStringLiteral("#ef5350");
    t.dskOnAirBg = QStringLiteral("#d97706");
    t.dskOccupiedBorder = QStringLiteral("#b45309");
    t.afvActiveBg = QStringLiteral("#0e7490");
    t.soloActiveBg = QStringLiteral("#d97706");
    t.monitorActiveBg = QStringLiteral("#0d9488");
    t.busActiveBg = QStringLiteral("#16a34a");
    t.vcamActiveBg = QStringLiteral("#1565c0");
    t.vcamActiveBorder = QStringLiteral("#42a5f5");
    t.outputsActiveBg = QStringLiteral("#15803d");
    t.outputsActiveBorder = QStringLiteral("#22c55e");
    t.onAirFg = QStringLiteral("#ffffff");
    t.tbarFill = QStringLiteral("#f59e0b");
    t.videoMatteBg = QStringLiteral("#141518");

    return t;
}

BadgeColors badge(const Tokens &t, Tone tone)
{
    if (t.dark) {
        switch (tone) {
        case Tone::Neutral:
            return {t.bgSurface, t.textMuted, t.borderDefault};
        case Tone::Info:
            return {QStringLiteral("#1e3a8a"), QStringLiteral("#dbeafe"), QStringLiteral("#3b82f6")};
        case Tone::Success:
            return {QStringLiteral("#064e3b"), QStringLiteral("#a7f3d0"), QStringLiteral("#10b981")};
        case Tone::Warning:
            return {QStringLiteral("#451a03"), QStringLiteral("#fcd34d"), QStringLiteral("#f59e0b")};
        case Tone::Danger:
            return {QStringLiteral("#450a0a"), QStringLiteral("#fecaca"), QStringLiteral("#ef4444")};
        }
    } else {
        switch (tone) {
        case Tone::Neutral:
            return {t.bgSurface, t.textMuted, t.borderDefault};
        case Tone::Info:
            return {QStringLiteral("#dbeafe"), QStringLiteral("#1e3a8a"), QStringLiteral("#3b82f6")};
        case Tone::Success:
            return {QStringLiteral("#dcfce7"), QStringLiteral("#14532d"), QStringLiteral("#16a34a")};
        case Tone::Warning:
            return {QStringLiteral("#fef3c7"), QStringLiteral("#92400e"), QStringLiteral("#d97706")};
        case Tone::Danger:
            return {QStringLiteral("#fee2e2"), QStringLiteral("#991b1b"), QStringLiteral("#dc2626")};
        }
    }
    return {t.bgSurface, t.textMuted, t.borderDefault};
}

QColor blendTagColor(const QColor &tag, const Tokens &t, double alpha)
{
    if (!tag.isValid()) {
        return t.bgSurfaceColor;
    }
    return blendColors(t.bgSurfaceColor, tag, alpha);
}

QString dialogBaseQss(const Tokens &t)
{
    const BadgeColors danger = badge(t, Tone::Danger);

    QString qss;
    qss.reserve(2400);

    qss += QStringLiteral(
        "QDialog { background-color: %1; color: %2; }"
        "QLabel { color: %3; background: transparent; }"
        "QLabel#DialogTitle { font-size: 14px; font-weight: 700; color: %2; }"
        "QLabel#DialogSubtitle { font-size: 11px; color: %4; }"
        "QLabel#SectionTitle { font-size: 11px; font-weight: 700; color: %5; }"
        "QLabel#MutedLabel { font-size: 11px; color: %4; }"
        "QGroupBox {"
        "  background-color: %6; border: 1px solid %7; border-radius: 6px;"
        "  margin-top: 10px; padding: 10px; font-weight: 700; font-size: 11px; color: %5;"
        "}"
        "QGroupBox::title { subcontrol-origin: margin; left: 10px; padding: 0 5px; }"
        "QScrollArea { background: transparent; border: none; }"
        "QScrollArea > QWidget > QWidget { background: transparent; }"
    ).arg(t.bgWindow, t.textPrimary, t.textSecondary, t.textMuted, t.textAccent, t.bgSurface, t.borderSubtle);

    qss += QStringLiteral(
        "QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; padding: 4px 7px; font-size: 11px;"
        "}"
        "QComboBox { combobox-popup: 0; }"
        "QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus {"
        "  border-color: %4;"
        "}"
        "QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled {"
        "  background-color: %5; color: %6; border-color: %7;"
        "}"
        "QComboBox QAbstractItemView {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  selection-background-color: %8; selection-color: %9; outline: 0;"
        "}"
        "QComboBox QAbstractItemView::item { min-height: 22px; padding: 2px 6px; }"
        "QComboBox QAbstractItemView::item:disabled { color: %6; background-color: %5; }"
    ).arg(t.bgInput, t.textPrimary, t.borderDefault, t.borderFocus, t.bgInputDisabled,
          t.textDisabled, t.borderSubtle, t.accent, t.accentText);

    qss += QStringLiteral(
        "QListWidget, QTableWidget {"
        "  background-color: %1; alternate-background-color: %2;"
        "  border: 1px solid %3; border-radius: 4px; color: %4;"
        "  gridline-color: %3; selection-background-color: %5; selection-color: %6;"
        "}"
        "QListWidget::item { padding: 5px 8px; border-radius: 3px; }"
        "QListWidget::item:selected { background-color: %5; color: %6; }"
        "QListWidget::item:hover:!selected { background-color: %7; }"
        "QHeaderView::section {"
        "  background-color: %8; color: %9; border: none;"
        "  border-bottom: 1px solid %3; padding: 5px 8px; font-weight: 700; font-size: 11px;"
        "}"
    ).arg(t.bgInput, t.bgAltRow, t.borderSubtle, t.textPrimary, t.accent, t.accentText,
          t.bgButtonHover, t.bgHeader, t.textMuted);

    qss += QStringLiteral(
        "QCheckBox { color: %1; font-size: 11px; spacing: 6px; background: transparent; }"
        "QCheckBox:disabled { color: %2; }"
        "QPushButton {"
        "  background-color: %3; color: %1; border: 1px solid %4;"
        "  border-radius: 4px; padding: 4px 10px; font-size: 11px; font-weight: 600;"
        "}"
        "QPushButton:hover:enabled { background-color: %5; }"
        "QPushButton:pressed:enabled { background-color: %6; }"
        "QPushButton:focus { border-color: %7; }"
        "QPushButton:disabled { color: %2; background-color: %8; border-color: %9; }"
    ).arg(t.textPrimary, t.textDisabled, t.bgButton, t.borderDefault, t.bgButtonHover,
          t.bgButtonPressed, t.borderFocus, t.bgButtonDisabled, t.borderSubtle);

    qss += QStringLiteral(
        "QPushButton#PrimaryButton {"
        "  background-color: %1; border-color: %2; color: %3; font-weight: 700;"
        "}"
        "QPushButton#PrimaryButton:hover:enabled { background-color: %4; }"
        "QPushButton#DangerButton {"
        "  background-color: %5; border-color: %6; color: %7;"
        "}"
        "QPushButton#DangerButton:hover:enabled { background-color: %6; color: %3; }"
        "QSlider::groove:horizontal { height: 5px; background: %8; border-radius: 2px; }"
        "QSlider::sub-page:horizontal { background: %1; border-radius: 2px; }"
    ).arg(t.accent, t.accentBorder, t.accentText, t.accentHover, danger.bg, danger.border,
          danger.fg, t.sliderGroove);

    qss += QStringLiteral(
        "QSlider::handle:horizontal {"
        "  background: %1; border: 1px solid %2; width: 12px; height: 12px;"
        "  margin: -4px 0; border-radius: 6px;"
        "}"
        "QSlider::handle:horizontal:disabled { background: %3; border-color: %4; }"
    ).arg(t.sliderHandle, t.sliderHandleBorder, t.sliderHandleDisabled, t.borderSubtle);

    return qss;
}

QString dockHeaderButtonQss(const Tokens &t)
{
    return QStringLiteral(
        "QPushButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 3px; font-size: 10px; font-weight: 600; padding: 1px 7px;"
        "}"
        "QPushButton:hover:enabled { background-color: %4; color: %5; }"
        "QPushButton:focus { border-color: %6; }"
        "QPushButton:disabled { background-color: %7; color: %8; border-color: %9; }"
    ).arg(t.bgButton,
          t.textSecondary,
          t.borderDefault,
          t.bgButtonHover,
          t.textPrimary,
          t.borderFocus,
          t.bgButtonDisabled,
          t.textDisabled,
          t.borderSubtle);
}

QString pillButtonQss(const Tokens &t, int radiusPx)
{
    QString qss = QStringLiteral(
        "QPushButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: %4px; padding: 2px 10px; font-size: 11px; font-weight: 600;"
        "}"
        "QPushButton:hover:enabled { background-color: %5; color: %6; }"
    ).arg(t.bgSurface, t.textSecondary, t.borderDefault, QString::number(radiusPx),
          t.bgButtonHover, t.textPrimary);

    qss += QStringLiteral(
        "QPushButton:checked {"
        "  background-color: %1; border-color: %2; color: %3; font-weight: 700;"
        "}"
        "QPushButton:focus { border-color: %4; }"
    ).arg(t.accent, t.accentBorder, t.accentText, t.borderFocus);

    return qss;
}

QString badgeQss(const Tokens &t,
                 Tone tone,
                 int radiusPx,
                 int fontPx,
                 const QString &padding,
                 bool bold)
{
    const BadgeColors bc = badge(t, tone);
    return QStringLiteral(
        "background-color: %1; color: %2; border: 1px solid %3;"
        "border-radius: %4px; padding: %5; font-size: %6px; font-weight: %7;"
    ).arg(bc.bg,
          bc.fg,
          bc.border,
          QString::number(radiusPx),
          padding,
          QString::number(fontPx),
          bold ? QStringLiteral("700") : QStringLiteral("600"));
}

void repolish(QWidget *widget)
{
    if (!widget || !widget->style()) {
        return;
    }
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

void connectThemeChanged(QObject *receiver, const std::function<void()> &callback)
{
    if (!receiver || !callback) {
        return;
    }
    ThemeNotifier *notifier = ThemeNotifier::instance();
    if (!notifier) {
        return;
    }
    QObject::connect(notifier, &ThemeNotifier::themeChanged, receiver, callback);
}

QIcon appIcon()
{
    if (g_themeShutDown) {
        return QIcon();
    }
    if (!g_appIconLoaded) {
        g_appIconLoaded = true;
        g_appIcon = std::make_unique<QIcon>();
        const char *const relPaths[] = {
            "icons/icon-64.png",
            "icons/icon-128.png",
            "icons/icon-256.png",
        };
        for (const char *rel : relPaths) {
            char *rawPath = obs_module_file(rel);
            if (!rawPath) {
                continue;
            }
            const QString qpath = QString::fromUtf8(rawPath);
            bfree(rawPath);
            if (QFile::exists(qpath)) {
                g_appIcon->addFile(qpath);
            }
        }
    }
    return g_appIcon ? *g_appIcon : QIcon();
}

void applyAppIcon(QWidget *window)
{
    if (!window) {
        return;
    }
    const QIcon icon = appIcon();
    if (!icon.isNull()) {
        window->setWindowIcon(icon);
    }
}

void shutdown()
{
    g_themeShutDown = true;
    g_appIcon.reset();
    g_appIconLoaded = false;
    if (g_notifier) {
        g_notifier->handleObsExit();
        if (qApp) {
            qApp->removeEventFilter(g_notifier.data());
        }
        delete g_notifier.data();
        g_notifier = nullptr;
    }
}

} // namespace ThemeStyle
