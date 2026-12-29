#pragma once

#include <QColor>
#include <QIcon>
#include <QObject>
#include <QString>

#include <atomic>
#include <functional>

class QTimer;
class QWidget;

namespace ThemeStyle {

enum class Tone {
    Neutral,
    Info,
    Success,
    Warning,
    Danger,
};

struct BadgeColors {
    QString bg;
    QString fg;
    QString border;
};

struct Tokens {
    bool dark = true;

    // Palette-derived chrome surfaces
    QColor bgWindowColor;
    QColor bgSurfaceColor;
    QColor bgSurfaceRaisedColor;
    QColor bgInputColor;

    QString bgWindow;
    QString bgSurface;
    QString bgSurfaceRaised;
    QString bgInput;
    QString bgInputDisabled;
    QString bgHeader;
    QString bgAltRow;
    QString bgButton;
    QString bgButtonHover;
    QString bgButtonPressed;
    QString bgButtonDisabled;

    // Borders
    QString borderSubtle;
    QString borderDefault;
    QString borderStrong;
    QString borderFocus;

    // Text
    QString textPrimary;
    QString textSecondary;
    QString textMuted;
    QString textDisabled;
    QString textAccent;

    // Primary accent
    QString accent;
    QString accentHover;
    QString accentBorder;
    QString accentText;
    QString accentSubtleBg;
    QString accentSubtleBorder;
    QString accentSubtleFg;

    // Sliders
    QString sliderGroove;
    QString sliderHandle;
    QString sliderHandleHover;
    QString sliderHandleBorder;
    QString sliderHandleDisabled;

    // Broadcast operational signals (high-contrast across Light & Dark)
    QString pvwBorder;
    QString pvwTintBg;
    QString pvwBadgeBg;
    QString pvwBadgeFg;
    QString pvwLabelFg;

    QString pgmBorder;
    QString pgmTintBg;
    QString pgmBadgeBg;
    QString pgmBadgeFg;
    QString pgmLabelFg;

    QString pvwHeaderBg;
    QString pgmHeaderBg;

    QString verticalBorder;
    QString verticalTintBg;
    QString verticalBadgeBg;
    QString verticalBadgeFg;
    QString verticalLabelFg;
    QString verticalHeaderBg;

    QString liveBg;
    QString liveBorder;
    QString recBg;
    QString recBorder;
    QString ftbActiveBg;
    QString ftbActiveBorder;
    QString muteActiveBg;
    QString muteActiveBorder;
    QString dskOnAirBg;
    QString dskOnAirBorder;
    QString dskOccupiedFg;
    QString dskOccupiedBorder;
    QString afvActiveBg;
    QString afvActiveBorder;
    QString soloActiveBg;
    QString soloActiveBorder;
    QString monitorActiveBg;
    QString monitorActiveBorder;
    QString busActiveBg;
    QString busActiveBorder;
    QString vcamActiveBg;
    QString vcamActiveBorder;
    QString outputsActiveBg;
    QString outputsActiveBorder;
    QString onAirFg;

    // Broadcast switcher action keys
    QString cutKeyBg;
    QString cutKeyHover;
    QString cutKeyPressed;
    QString cutKeyBorder;
    QString transKeyBg;
    QString transKeyHover;
    QString transKeyPressed;
    QString transKeyBorder;
    QString mergeKeyBg;
    QString mergeKeyHover;
    QString mergeKeyPressed;
    QString mergeKeyBorder;
    QString tbarFill;
    QString tbarHandleGradient;
    QString videoMatteBg;

    // Peak dB readout text colors (high contrast on active surface)
    QString vuReadoutSilent;
    QString vuReadoutNominal;
    QString vuReadoutWarn;
    QString vuReadoutClip;

    // Programmatic item/list foregrounds & headers
    QColor logInfoColor;
    QColor logSuccessColor;
    QColor logWarnColor;
    QColor logDangerColor;
    QColor logMutedColor;
    QColor tableCurrentTextColor;
    QColor comboHeaderBgColor;
    QColor comboHeaderFgColor;
};

struct ScopedGuard {
    bool &flag;
    explicit ScopedGuard(bool &f) : flag(f) { flag = true; }
    ~ScopedGuard() { flag = false; }
    ScopedGuard(const ScopedGuard &) = delete;
    ScopedGuard &operator=(const ScopedGuard &) = delete;
};

class ThemeNotifier final : public QObject {
    Q_OBJECT

public:
    static ThemeNotifier *instance();

    void handleObsThemeChanged();
    void handleObsExit();

signals:
    void themeChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    friend void shutdown();
    explicit ThemeNotifier(QObject *parent = nullptr);
    ~ThemeNotifier() override;

    void scheduleEmit();

    QTimer *debounceTimer_ = nullptr;
    std::atomic<bool> callbackRegistered_{false};
    std::atomic<bool> shutDown_{false};
};

// Standardized spacing & sizing constants
constexpr int kDialogMargin = 12;
constexpr int kDockMargin = 6;
constexpr int kCardMargin = 10;
constexpr int kRadiusSm = 3;
constexpr int kRadiusMd = 4;
constexpr int kRadiusLg = 6;
constexpr int kRadiusPill = 10;
constexpr int kBtnHeightCompact = 22;
constexpr int kBtnHeightDefault = 28;

bool isDarkTheme();
Tokens tokens();
BadgeColors badge(const Tokens &t, Tone tone);
QColor blendTagColor(const QColor &tag, const Tokens &t, double alpha = 0.16);

QString dialogBaseQss(const Tokens &t);
QString dockHeaderButtonQss(const Tokens &t);
QString pillButtonQss(const Tokens &t, int radiusPx = kRadiusPill);
QString badgeQss(const Tokens &t,
                 Tone tone,
                 int radiusPx = kRadiusMd,
                 int fontPx = 10,
                 const QString &padding = QStringLiteral("2px 6px"),
                 bool bold = true);

void repolish(QWidget *widget);
void connectThemeChanged(QObject *receiver, const std::function<void()> &callback);
QIcon appIcon();
void applyAppIcon(QWidget *window);
void shutdown();

} // namespace ThemeStyle
