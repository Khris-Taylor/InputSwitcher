#include "ui/AudioVuMeterWidget.hpp"
#include "core/SafeCallback.hpp"

#include <obs-audio-controls.h>

#include <QApplication>
#include <QEvent>
#include <QHideEvent>
#include <QPainter>
#include <QPalette>
#include <QPointer>
#include <QResizeEvent>
#include <QShowEvent>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr float kMinDb = -60.0f;
constexpr float kAttackFactor = 0.50f;
constexpr float kDecayMul = 0.86f;
constexpr float kDecaySub = 0.010f;
constexpr float kHoldDecayPerTick = 0.016f;
constexpr int kHoldDurationTicks = 14;
constexpr int kMeterIntervalMs = 50;
constexpr float kSilenceEpsilon = 1e-4f;

class SharedVuMeterClock {
public:
    static SharedVuMeterClock &instance()
    {
        static SharedVuMeterClock clock;
        return clock;
    }

    void add(AudioVuMeterWidget *meter)
    {
        if (shutDown_ || !meter) {
            return;
        }
        if (std::find(meters_.begin(), meters_.end(), meter) == meters_.end()) {
            meters_.push_back(meter);
        }
        ensureTimer();
        if (timer_ && !timer_->isActive() && !meters_.empty()) {
            timer_->start();
        }
    }

    void remove(AudioVuMeterWidget *meter)
    {
        if (!meter) {
            return;
        }
        std::erase(meters_, meter);
        if (meters_.empty() && timer_ && timer_->isActive()) {
            timer_->stop();
        }
    }

    void shutdown()
    {
        shutDown_ = true;
        meters_.clear();
        if (timer_) {
            timer_->stop();
            delete timer_.data();
            timer_ = nullptr;
        }
    }

private:
    SharedVuMeterClock() = default;
    ~SharedVuMeterClock() = default;

    void ensureTimer()
    {
        if (shutDown_ || timer_ || !qApp) {
            return;
        }
        timer_ = new QTimer(qApp);
        timer_->setInterval(kMeterIntervalMs);
        QObject::connect(timer_, &QTimer::timeout, timer_, [this]() {
            if (shutDown_) {
                return;
            }
            const auto snapshot = meters_;
            for (AudioVuMeterWidget *m : snapshot) {
                if (std::find(meters_.begin(), meters_.end(), m) != meters_.end()) {
                    m->tickFromSharedClock();
                }
            }
            if (meters_.empty() && timer_ && timer_->isActive()) {
                timer_->stop();
            }
        });
    }

    QPointer<QTimer> timer_;
    std::vector<AudioVuMeterWidget *> meters_;
    bool shutDown_ = false;
};

float dbToNormalized(float db)
{
    if (!std::isfinite(db) || db <= kMinDb) {
        return 0.0f;
    }
    return std::clamp((db - kMinDb) / (-kMinDb), 0.0f, 1.0f);
}

void drawChannelBar(QPainter &painter,
                    const QRect &barRect,
                    float level,
                    float hold,
                    bool muted,
                    const QColor &troughColor)
{
    painter.fillRect(barRect, troughColor);

    if (level > 0.005f) {
        const int fillH = std::clamp(
            static_cast<int>(std::lround(level * barRect.height())), 1, barRect.height());
        const QRect fillRect(barRect.left(), barRect.bottom() - fillH + 1, barRect.width(), fillH);

        if (muted) {
            painter.fillRect(fillRect, QColor(0x6b, 0x72, 0x80));
        } else {
            const int yGreenTop = barRect.bottom() - static_cast<int>(barRect.height() * 0.67f);
            const int yYellowTop = barRect.bottom() - static_cast<int>(barRect.height() * 0.85f);

            const QRect greenPart = fillRect.intersected(
                QRect(barRect.left(), yGreenTop, barRect.width(), barRect.bottom() - yGreenTop + 1));
            if (greenPart.isValid()) {
                painter.fillRect(greenPart, QColor(0x22, 0xc5, 0x5e));
            }

            const QRect yellowPart = fillRect.intersected(
                QRect(barRect.left(), yYellowTop, barRect.width(), yGreenTop - yYellowTop));
            if (yellowPart.isValid()) {
                painter.fillRect(yellowPart, QColor(0xf5, 0x9e, 0x0b));
            }

            const QRect redPart = fillRect.intersected(
                QRect(barRect.left(), barRect.top(), barRect.width(), yYellowTop - barRect.top()));
            if (redPart.isValid()) {
                painter.fillRect(redPart, QColor(0xef, 0x44, 0x44));
            }
        }
    }

    if (hold > 0.02f) {
        const int yHold = barRect.bottom() -
            std::clamp(static_cast<int>(std::lround(hold * (barRect.height() - 1))),
                       0, barRect.height() - 1);
        const QColor holdColor = muted
            ? QColor(0x9c, 0xa3, 0xaf)
            : (hold > 0.85f ? QColor(0xef, 0x44, 0x44)
                            : (hold > 0.67f ? QColor(0xfb, 0xbf, 0x24) : QColor(0x86, 0xef, 0xac)));
        painter.fillRect(QRect(barRect.left(), yHold, barRect.width(), 1), holdColor);
    }
}

void collectVisibleAudioSources(obs_scene_t *sc, std::vector<OBSSource> &out, int depth = 0)
{
    if (!sc || depth > 3) {
        return;
    }
    struct Ctx {
        std::vector<OBSSource> *out;
        int depth;
    } ctx{&out, depth};

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("AudioVuMeterWidget::collectVisibleAudioSources", true, [item, param]() {
            auto *c = static_cast<Ctx *>(param);
            if (!c || !item || !obs_sceneitem_visible(item)) {
                return true;
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    collectVisibleAudioSources(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                collectVisibleAudioSources(nested, *c->out, c->depth + 1);
                return true;
            }
            if ((obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO) != 0) {
                const bool exists = std::any_of(c->out->begin(), c->out->end(),
                                                [src](const OBSSource &s) { return s.Get() == src; });
                if (!exists) {
                    OBSSource ref(src);
                    if (ref) {
                        c->out->push_back(std::move(ref));
                    }
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(sc, enumCb, &ctx);
}

} // namespace

AudioVuMeterWidget::AudioVuMeterWidget(OBSWeakSource sceneOrAudioWeakSource, QWidget *parent)
    : QWidget(parent),
      sceneWeak_(std::move(sceneOrAudioWeakSource))
{
    setFixedWidth(10);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    setVisible(false);

    refreshSources();
}

AudioVuMeterWidget::AudioVuMeterWidget(QWidget *parent)
    : QWidget(parent)
{
    setFixedWidth(12);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    externalMode_ = true;
    hasAudio_ = true;
}

AudioVuMeterWidget::~AudioVuMeterWidget()
{
    if (registeredWithClock_) {
        SharedVuMeterClock::instance().remove(this);
        registeredWithClock_ = false;
    }
    clearMeters();
}

void AudioVuMeterWidget::updateSharedClockRegistration()
{
    const bool wantClock = !externalMode_ && hasAudio_ && isVisible() && !meters_.empty();
    if (wantClock && !registeredWithClock_) {
        SharedVuMeterClock::instance().add(this);
        registeredWithClock_ = true;
    } else if (!wantClock && registeredWithClock_) {
        SharedVuMeterClock::instance().remove(this);
        registeredWithClock_ = false;
    }
}

void AudioVuMeterWidget::setMuted(bool muted)
{
    if (muted_ != muted) {
        muted_ = muted;
        const float db = currentPeakDb();
        lastEmittedPeakDb_ = db;
        emit peakDbChanged(db);
        if (isVisible()) {
            update();
        }
    }
}

void AudioVuMeterWidget::setHasAudio(bool hasAudio)
{
    if (hasAudio_ == hasAudio) {
        return;
    }
    hasAudio_ = hasAudio;
    setVisible(hasAudio_);

    if (externalMode_) {
        return;
    }

    if (hasAudio_) {
        if (isVisible()) {
            refreshSources();
        }
    } else {
        clearMeters();
        updateSharedClockRegistration();
    }
}

void AudioVuMeterWidget::setSource(OBSWeakSource sceneOrAudioWeakSource)
{
    externalMode_ = false;
    sceneWeak_ = std::move(sceneOrAudioWeakSource);
    refreshSources();
}

void AudioVuMeterWidget::setAuxiliarySource(OBSWeakSource auxWeak)
{
    if (auxSourceWeak_ == auxWeak) {
        return;
    }
    auxSourceWeak_ = std::move(auxWeak);
    if (!externalMode_) {
        refreshSources();
    }
}

void AudioVuMeterWidget::setExternalMode(bool external)
{
    externalMode_ = external;
    if (externalMode_) {
        clearMeters();
        hasAudio_ = true;
        setVisible(true);
        updateSharedClockRegistration();
    }
}

void AudioVuMeterWidget::setExternalLevels(float normalizedLeft, float normalizedRight)
{
    const float clampedL = std::isfinite(normalizedLeft) ? std::clamp(normalizedLeft, 0.0f, 1.0f) : 0.0f;
    const float clampedR = std::isfinite(normalizedRight) ? std::clamp(normalizedRight, 0.0f, 1.0f) : 0.0f;
    const bool visualChanged = applyBallistics(clampedL, clampedR);
    if (visualChanged && isVisible()) {
        update();
    }
}

void AudioVuMeterWidget::setShowScale(bool showScale)
{
    if (showScale_ == showScale) {
        return;
    }
    showScale_ = showScale;
    invalidateScaleCache();
    setFixedWidth(showScale_ ? 28 : 12);
    if (isVisible()) {
        update();
    }
}

void AudioVuMeterWidget::setPreFaderMode(bool preFader)
{
    if (preFaderMode_ == preFader) {
        return;
    }
    preFaderMode_ = preFader;
    for (const auto &binding : meters_) {
        if (binding) {
            binding->preFader.store(preFader, std::memory_order_release);
        }
    }
    const float db = currentPeakDb();
    lastEmittedPeakDb_ = db;
    emit peakDbChanged(db);
    if (isVisible()) {
        update();
    }
}

float AudioVuMeterWidget::currentPeakDb() const
{
    if (muted_ && !preFaderMode_) {
        return -100.0f;
    }
    if (!externalMode_ && rawHoldPeakDb_ > -99.0f) {
        return std::clamp(rawHoldPeakDb_, kMinDb, 0.0f);
    }
    const float peakNorm = std::max(std::max(displayLeft_, displayRight_), std::max(holdLeft_, holdRight_));
    if (peakNorm <= 0.005f) {
        return -100.0f;
    }
    return std::clamp(kMinDb + peakNorm * (-kMinDb), kMinDb, 0.0f);
}

void AudioVuMeterWidget::clearMeters()
{
    for (auto &binding : meters_) {
        if (binding && binding->volmeter) {
            obs_volmeter_remove_callback(binding->volmeter, &AudioVuMeterWidget::onVolmeterUpdated, binding.get());
            obs_volmeter_detach_source(binding->volmeter);
            obs_volmeter_destroy(binding->volmeter);
            binding->volmeter = nullptr;
        }
    }
    meters_.clear();
}

void AudioVuMeterWidget::refreshSources()
{
    if (externalMode_) {
        return;
    }

    clearMeters();

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(sceneWeak_);
    if (!sceneSource) {
        updateSharedClockRegistration();
        return;
    }

    std::vector<OBSSource> audioSources;
    if (obs_scene_t *scene = obs_scene_from_source(sceneSource)) {
        collectVisibleAudioSources(scene, audioSources, 0);
    } else if ((obs_source_get_output_flags(sceneSource) & OBS_SOURCE_AUDIO) != 0) {
        OBSSource ref(sceneSource.Get());
        if (ref) {
            audioSources.push_back(std::move(ref));
        }
    }

    if (auxSourceWeak_) {
        OBSSourceAutoRelease auxSrc = OBSGetStrongRef(auxSourceWeak_);
        if (auxSrc && (obs_source_get_output_flags(auxSrc.Get()) & OBS_SOURCE_AUDIO) != 0) {
            const bool alreadyAdded = std::any_of(
                audioSources.cbegin(), audioSources.cend(),
                [&auxSrc](const OBSSource &s) { return s.Get() == auxSrc.Get(); });
            if (!alreadyAdded) {
                audioSources.emplace_back(auxSrc.Get());
            }
        }
    }

    const bool detectedAudio = !audioSources.empty();
    if (detectedAudio != hasAudio_) {
        hasAudio_ = detectedAudio;
        setVisible(hasAudio_);
    }

    // Only attach live obs_volmeter_t callbacks when widget is actually visible on screen
    if (detectedAudio && isVisible()) {
        for (const OBSSource &src : audioSources) {
            if (!src) {
                continue;
            }
            obs_volmeter_t *vm = obs_volmeter_create(OBS_FADER_LOG);
            if (!vm) {
                continue;
            }
            if (!obs_volmeter_attach_source(vm, src.Get())) {
                obs_volmeter_destroy(vm);
                continue;
            }

            auto binding = std::make_unique<MeterBinding>();
            binding->volmeter = vm;
            binding->preFader.store(preFaderMode_, std::memory_order_relaxed);
            obs_volmeter_add_callback(vm, &AudioVuMeterWidget::onVolmeterUpdated, binding.get());
            meters_.push_back(std::move(binding));
        }
    }

    updateSharedClockRegistration();
}

void AudioVuMeterWidget::onVolmeterUpdated(void *param,
                                           const float magnitude[MAX_AUDIO_CHANNELS],
                                           const float peak[MAX_AUDIO_CHANNELS],
                                           const float inputPeak[MAX_AUDIO_CHANNELS])
{
    obs_inputswitcher::safeInvokeNoLog([param, magnitude, peak, inputPeak]() {
        auto *binding = static_cast<MeterBinding *>(param);
        if (!binding || !peak || !magnitude) {
            return;
        }

        const bool usePreFader = binding->preFader.load(std::memory_order_relaxed) && (inputPeak != nullptr);
        const float left = usePreFader
            ? dbToNormalized(inputPeak[0])
            : (0.60f * dbToNormalized(peak[0]) + 0.40f * dbToNormalized(magnitude[0]));

        const float *refPeak = usePreFader ? inputPeak : peak;
        const bool hasR = (std::isfinite(refPeak[1]) && refPeak[1] > -120.0f);
        float right = left;
        if (hasR) {
            if (usePreFader) {
                right = dbToNormalized(inputPeak[1]);
            } else {
                const float peakR = dbToNormalized(peak[1]);
                const float magR = (std::isfinite(magnitude[1]) && magnitude[1] > -120.0f)
                    ? dbToNormalized(magnitude[1])
                    : dbToNormalized(magnitude[0]);
                right = 0.60f * peakR + 0.40f * magR;
            }
        }

        float prevL = binding->peakLeft.load(std::memory_order_relaxed);
        while (left > prevL && !binding->peakLeft.compare_exchange_weak(prevL, left, std::memory_order_relaxed)) {
        }
        float prevR = binding->peakRight.load(std::memory_order_relaxed);
        while (right > prevR && !binding->peakRight.compare_exchange_weak(prevR, right, std::memory_order_relaxed)) {
        }

        const float p0Db = std::isfinite(refPeak[0]) ? refPeak[0] : -100.0f;
        const float p1Db = (hasR && std::isfinite(refPeak[1])) ? refPeak[1] : p0Db;
        const float rawDb = std::max(p0Db, p1Db);
        float prevRawDb = binding->rawPeakDb.load(std::memory_order_relaxed);
        while (rawDb > prevRawDb && !binding->rawPeakDb.compare_exchange_weak(prevRawDb, rawDb, std::memory_order_relaxed)) {
        }
    });
}

bool AudioVuMeterWidget::applyBallistics(float targetL, float targetR)
{
    const float prevDisplayL = displayLeft_;
    const float prevDisplayR = displayRight_;
    const float prevHoldL = holdLeft_;
    const float prevHoldR = holdRight_;

    auto stepChannel = [](float current, float target) -> float {
        if (target >= current) {
            return current + kAttackFactor * (target - current);
        }
        return std::max(0.0f, current * kDecayMul - kDecaySub);
    };

    displayLeft_ = stepChannel(displayLeft_, std::clamp(targetL, 0.0f, 1.0f));
    displayRight_ = stepChannel(displayRight_, std::clamp(targetR, 0.0f, 1.0f));

    if (displayLeft_ >= holdLeft_) {
        holdLeft_ = displayLeft_;
        holdTicksLeft_ = kHoldDurationTicks;
    } else if (holdTicksLeft_ > 0) {
        --holdTicksLeft_;
    } else {
        holdLeft_ = std::max(0.0f, holdLeft_ - kHoldDecayPerTick);
    }

    if (displayRight_ >= holdRight_) {
        holdRight_ = displayRight_;
        holdTicksRight_ = kHoldDurationTicks;
    } else if (holdTicksRight_ > 0) {
        --holdTicksRight_;
    } else {
        holdRight_ = std::max(0.0f, holdRight_ - kHoldDecayPerTick);
    }

    const float nextDb = currentPeakDb();
    if (std::fabs(nextDb - lastEmittedPeakDb_) >= 0.2f ||
        ((nextDb <= -99.0f) != (lastEmittedPeakDb_ <= -99.0f))) {
        lastEmittedPeakDb_ = nextDb;
        emit peakDbChanged(nextDb);
    }

    const bool wasZero = (prevDisplayL <= kSilenceEpsilon && prevDisplayR <= kSilenceEpsilon &&
                          prevHoldL <= kSilenceEpsilon && prevHoldR <= kSilenceEpsilon);
    const bool isZero = (displayLeft_ <= kSilenceEpsilon && displayRight_ <= kSilenceEpsilon &&
                         holdLeft_ <= kSilenceEpsilon && holdRight_ <= kSilenceEpsilon);
    if (wasZero && isZero) {
        return false;
    }
    return std::fabs(displayLeft_ - prevDisplayL) > 1e-3f ||
           std::fabs(displayRight_ - prevDisplayR) > 1e-3f ||
           std::fabs(holdLeft_ - prevHoldL) > 1e-3f ||
           std::fabs(holdRight_ - prevHoldR) > 1e-3f;
}

void AudioVuMeterWidget::shutdownSharedClock()
{
    SharedVuMeterClock::instance().shutdown();
}

void AudioVuMeterWidget::tickFromSharedClock()
{
    if (externalMode_ || !isVisible()) {
        updateSharedClockRegistration();
        return;
    }

    float maxL = 0.0f;
    float maxR = 0.0f;
    float maxRawDb = -100.0f;
    for (const auto &binding : meters_) {
        if (!binding) {
            continue;
        }
        maxL = std::max(maxL, binding->peakLeft.exchange(0.0f, std::memory_order_relaxed));
        maxR = std::max(maxR, binding->peakRight.exchange(0.0f, std::memory_order_relaxed));
        maxRawDb = std::max(maxRawDb, binding->rawPeakDb.exchange(-100.0f, std::memory_order_relaxed));
    }

    if (maxRawDb >= rawHoldPeakDb_) {
        rawHoldPeakDb_ = maxRawDb;
        rawHoldTicks_ = kHoldDurationTicks;
    } else if (rawHoldTicks_ > 0) {
        --rawHoldTicks_;
    } else if (rawHoldPeakDb_ > kMinDb) {
        rawHoldPeakDb_ = std::max(-100.0f, rawHoldPeakDb_ - 1.5f);
    } else {
        rawHoldPeakDb_ = -100.0f;
    }

    if (applyBallistics(maxL, maxR)) {
        update();
    }
}

void AudioVuMeterWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (!externalMode_ && hasAudio_ && meters_.empty()) {
        refreshSources();
    } else {
        updateSharedClockRegistration();
    }
}

void AudioVuMeterWidget::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (!externalMode_) {
        clearMeters();
    }
    updateSharedClockRegistration();
}

void AudioVuMeterWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    invalidateScaleCache();
}

void AudioVuMeterWidget::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!event) {
        return;
    }
    const QEvent::Type t = event->type();
    if (t == QEvent::PaletteChange || t == QEvent::ApplicationPaletteChange ||
        t == QEvent::StyleChange || t == QEvent::FontChange) {
        invalidateScaleCache();
        if (isVisible()) {
            update();
        }
    }
}

void AudioVuMeterWidget::invalidateScaleCache()
{
    scaleCache_ = QPixmap();
    scaleCacheLogicalSize_ = QSize();
    scaleCacheDpr_ = 0.0;
}

void AudioVuMeterWidget::ensureScaleCache(int width, int height)
{
    const QSize logicalSize(width, height);
    const qreal dpr = devicePixelRatioF();
    if (!scaleCache_.isNull() && scaleCacheLogicalSize_ == logicalSize &&
        std::fabs(scaleCacheDpr_ - dpr) < 1e-3) {
        return;
    }

    scaleCacheLogicalSize_ = logicalSize;
    scaleCacheDpr_ = dpr;
    scaleCache_ = QPixmap(
        std::max(1, static_cast<int>(std::lround(width * dpr))),
        std::max(1, static_cast<int>(std::lround(height * dpr))));
    scaleCache_.setDevicePixelRatio(dpr);
    scaleCache_.fill(Qt::transparent);

    const QPalette pal = palette();
    const bool isDark = pal.color(QPalette::Window).lightnessF() < 0.5;
    const QColor tickColor = isDark ? pal.color(QPalette::Mid).lighter(115)
                                    : pal.color(QPalette::Mid).darker(120);
    QColor textColor = pal.color(QPalette::WindowText);
    textColor.setAlpha(isDark ? 185 : 205);

    QPainter p(&scaleCache_);
    QFont f = font();
    f.setPixelSize(7);
    p.setFont(f);

    static constexpr float kTicksDb[] = { -6.0f, -12.0f, -18.0f, -24.0f, -36.0f, -48.0f };
    for (float db : kTicksDb) {
        const float norm = dbToNormalized(db);
        const int y = height - 1 -
            std::clamp(static_cast<int>(std::lround(norm * (height - 1))),
                       3, std::max(3, height - 4));
        p.setPen(tickColor);
        p.drawLine(0, y, 2, y);
        p.setPen(textColor);
        p.drawText(QRect(3, y - 5, std::max(0, width - 3), 10),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   QString::number(static_cast<int>(db)));
    }
}

void AudioVuMeterWidget::paintEvent(QPaintEvent *)
{
    const QPalette pal = palette();
    const QColor windowColor = pal.color(QPalette::Window);
    const bool isDark = windowColor.lightnessF() < 0.5;
    const QColor surroundBg = isDark ? windowColor.darker(150) : windowColor.darker(108);
    const QColor troughColor = isDark ? QColor(0x11, 0x13, 0x18) : QColor(0x1e, 0x22, 0x2b);

    QPainter painter(this);
    painter.fillRect(rect(), surroundBg);

    const QRect inner = rect().adjusted(1, 1, -1, -1);
    if (inner.width() < 4 || inner.height() < 6) {
        return;
    }

    const bool drawMuted = muted_ && !preFaderMode_;

    if (showScale_ && inner.width() >= 22) {
        const int barAreaW = 10;
        const int barW = (barAreaW - 2) / 2;
        const QRect leftBar(inner.left(), inner.top(), barW, inner.height());
        const QRect rightBar(inner.left() + barW + 2, inner.top(), barAreaW - barW - 2, inner.height());
        drawChannelBar(painter, leftBar, displayLeft_, holdLeft_, drawMuted, troughColor);
        drawChannelBar(painter, rightBar, displayRight_, holdRight_, drawMuted, troughColor);

        const int scaleLeft = inner.left() + barAreaW + 1;
        const int scaleW = inner.right() - scaleLeft + 1;
        if (scaleW > 4) {
            ensureScaleCache(scaleW, inner.height());
            painter.drawPixmap(scaleLeft, inner.top(), scaleCache_);
        }
        return;
    }

    const int barW = (inner.width() - 2) / 2;
    const QRect leftBar(inner.left(), inner.top(), barW, inner.height());
    const QRect rightBar(inner.left() + barW + 2, inner.top(), inner.width() - barW - 2, inner.height());

    drawChannelBar(painter, leftBar, displayLeft_, holdLeft_, drawMuted, troughColor);
    drawChannelBar(painter, rightBar, displayRight_, holdRight_, drawMuted, troughColor);
}
