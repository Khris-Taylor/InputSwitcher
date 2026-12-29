#include "ui/SourcePreviewWidget.hpp"
#include "core/SafeCallback.hpp"

#include <obs-frontend-api.h>
#include <graphics/vec4.h>
#include <util/platform.h>

#include <QHideEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QShowEvent>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kThumbWidth = 320;
constexpr uint32_t kThumbHeight = 180;
constexpr uint64_t kCaptureIntervalNs = 50'000'000ULL;    // ~20 FPS smooth thumbnails
constexpr uint64_t kHiddenVramReleaseNs = 3'000'000'000ULL; // Release VRAM after 3s hidden
constexpr size_t kMaxThumbnailsPerFrame = 3;              // Stagger GPU work across OBS frames

void destroyGraphicsResources(SourcePreviewWidget::RenderState &state);

class ThumbnailRenderHub {
public:
    static ThumbnailRenderHub &instance()
    {
        static ThumbnailRenderHub hub;
        return hub;
    }

    void addState(const std::shared_ptr<SourcePreviewWidget::RenderState> &state)
    {
        bool needRegisterFrontend = false;
        bool needRegisterRender = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (exiting_) {
                return;
            }
            states_.push_back(state);
            if (!frontendCallbackRegistered_) {
                frontendCallbackRegistered_ = true;
                needRegisterFrontend = true;
            }
            if (!callbackRegistered_) {
                callbackRegistered_ = true;
                needRegisterRender = true;
            }
        }
        if (needRegisterFrontend) {
            obs_frontend_add_event_callback(&ThumbnailRenderHub::onFrontendEvent, this);
        }
        if (needRegisterRender) {
            obs_add_main_render_callback(&ThumbnailRenderHub::onMainRender, this);
        }
    }

    void shutdown()
    {
        std::vector<std::shared_ptr<SourcePreviewWidget::RenderState>> remaining;
        bool needRemoveCallback = false;
        bool needRemoveFrontend = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            exiting_ = true;
            remaining.swap(states_);
            needRemoveCallback = callbackRegistered_;
            callbackRegistered_ = false;
            needRemoveFrontend = frontendCallbackRegistered_;
            frontendCallbackRegistered_ = false;
        }

        if (needRemoveFrontend) {
            obs_frontend_remove_event_callback(&ThumbnailRenderHub::onFrontendEvent, this);
        }

        if (needRemoveCallback) {
            obs_remove_main_render_callback(&ThumbnailRenderHub::onMainRender, this);
        }

        if (!remaining.empty() && obs_get_video() != nullptr) {
            obs_enter_graphics();
            for (const auto &state : remaining) {
                if (state) {
                    destroyGraphicsResources(*state);
                }
            }
            obs_leave_graphics();
        }
    }

private:
    ThumbnailRenderHub() = default;
    ~ThumbnailRenderHub() = default; // Never call OBS C APIs during static C++ teardown

    ThumbnailRenderHub(const ThumbnailRenderHub &) = delete;
    ThumbnailRenderHub &operator=(const ThumbnailRenderHub &) = delete;

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData)
    {
        obs_inputswitcher::safeInvoke("ThumbnailRenderHub::onFrontendEvent", [event, privateData]() {
            if (event == OBS_FRONTEND_EVENT_EXIT) {
                auto *hub = static_cast<ThumbnailRenderHub *>(privateData);
                if (hub) {
                    hub->shutdown();
                }
            }
        });
    }

    static void onMainRender(void *param, uint32_t cx, uint32_t cy);

    std::mutex mutex_;
    std::vector<std::shared_ptr<SourcePreviewWidget::RenderState>> states_;
    size_t roundRobinCursor_ = 0;
    bool callbackRegistered_ = false;
    bool frontendCallbackRegistered_ = false;
    bool exiting_ = false;
};

} // namespace

struct SourcePreviewWidget::RenderState {
    OBSWeakSource weakSource;

    std::atomic<bool> alive{true};
    std::atomic<bool> visible{false};
    std::atomic<bool> framePending{false};
    std::atomic<uint64_t> hiddenSinceNs{0};

    std::mutex widgetMutex;
    SourcePreviewWidget *widget = nullptr;

    std::mutex imageMutex;
    QImage latestFrame;

    // Accessed exclusively on libobs Graphics Thread
    QImage renderBuf;
    gs_texrender_t *texrender = nullptr;
    gs_stagesurf_t *stages[2] = {nullptr, nullptr};
    bool stageReady[2] = {false, false};
    int writeIdx = 0;
    uint64_t lastCaptureNs = 0;
};

namespace {

void destroyGraphicsResources(SourcePreviewWidget::RenderState &state)
{
    for (int i = 0; i < 2; ++i) {
        if (state.stages[i]) {
            gs_stagesurface_destroy(state.stages[i]);
            state.stages[i] = nullptr;
        }
        state.stageReady[i] = false;
    }

    if (state.texrender) {
        gs_texrender_destroy(state.texrender);
        state.texrender = nullptr;
    }
    state.writeIdx = 0;
}

void ThumbnailRenderHub::onMainRender(void *param, uint32_t cx, uint32_t cy)
{
    Q_UNUSED(cx);
    Q_UNUSED(cy);

    obs_inputswitcher::safeInvoke("ThumbnailRenderHub::onMainRender", [param]() {
        auto *hub = static_cast<ThumbnailRenderHub *>(param);
        if (!hub) {
            return;
        }

        std::vector<std::shared_ptr<SourcePreviewWidget::RenderState>> snapshot;
        size_t startCursor = 0;
        {
            std::lock_guard<std::mutex> lock(hub->mutex_);
            if (hub->exiting_ || hub->states_.empty()) {
                return;
            }
            snapshot = hub->states_;
            startCursor = hub->roundRobinCursor_;
        }

        const uint64_t now = os_gettime_ns();
        const size_t count = snapshot.size();
        bool hasDead = false;
        size_t capturedThisFrame = 0;
        size_t nextCursor = startCursor % count;

        // First pass: clean dead states and reclaim VRAM of long-hidden thumbnails
        for (size_t i = 0; i < count; ++i) {
            const auto &state = snapshot[i];
            if (!state) {
                hasDead = true;
                continue;
            }
            if (!state->alive.load(std::memory_order_acquire)) {
                destroyGraphicsResources(*state);
                hasDead = true;
                continue;
            }
            if (!state->visible.load(std::memory_order_acquire)) {
                if (state->texrender) {
                    const uint64_t hiddenAt = state->hiddenSinceNs.load(std::memory_order_relaxed);
                    if (hiddenAt != 0 && now >= hiddenAt && (now - hiddenAt) >= kHiddenVramReleaseNs) {
                        destroyGraphicsResources(*state);
                    }
                }
            }
        }

        // Second pass: staggered round-robin capture up to kMaxThumbnailsPerFrame per OBS frame
        for (size_t step = 0; step < count && capturedThisFrame < kMaxThumbnailsPerFrame; ++step) {
            const size_t idx = (startCursor + step) % count;
            nextCursor = (idx + 1) % count;
            const auto &state = snapshot[idx];
            if (!state || !state->alive.load(std::memory_order_acquire) ||
                !state->visible.load(std::memory_order_acquire)) {
                continue;
            }

            if (state->lastCaptureNs != 0 && now >= state->lastCaptureNs &&
                (now - state->lastCaptureNs) < kCaptureIntervalNs) {
                continue;
            }

            if (!state->texrender) {
                state->texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
                state->stages[0] = gs_stagesurface_create(kThumbWidth, kThumbHeight, GS_BGRA);
                state->stages[1] = gs_stagesurface_create(kThumbWidth, kThumbHeight, GS_BGRA);
                if (!state->texrender || !state->stages[0] || !state->stages[1]) {
                    destroyGraphicsResources(*state);
                    continue;
                }
            }

            // 1. Read previously staged frame into pre-allocated renderBuf (triple-buffer pointer swap)
            const int readIdx = 1 - state->writeIdx;
            if (state->stageReady[readIdx]) {
                uint8_t *data = nullptr;
                uint32_t linesize = 0;
                if (gs_stagesurface_map(state->stages[readIdx], &data, &linesize)) {
                    if (data != nullptr && linesize > 0) {
                        if (state->renderBuf.width() != static_cast<int>(kThumbWidth) ||
                            state->renderBuf.height() != static_cast<int>(kThumbHeight) ||
                            state->renderBuf.format() != QImage::Format_RGB32) {
                            state->renderBuf = QImage(
                                static_cast<int>(kThumbWidth),
                                static_cast<int>(kThumbHeight),
                                QImage::Format_RGB32);
                        }
                        if (!state->renderBuf.isNull()) {
                            const size_t copyBytes = std::min<size_t>(
                                std::min<size_t>(static_cast<size_t>(linesize),
                                                 static_cast<size_t>(kThumbWidth) * 4u),
                                static_cast<size_t>(state->renderBuf.bytesPerLine()));
                            const size_t stride = static_cast<size_t>(linesize);
                            for (uint32_t y = 0; y < kThumbHeight; ++y) {
                                std::memcpy(state->renderBuf.scanLine(static_cast<int>(y)),
                                            data + static_cast<size_t>(y) * stride,
                                            copyBytes);
                            }
                            {
                                std::lock_guard<std::mutex> imgLock(state->imageMutex);
                                std::swap(state->latestFrame, state->renderBuf);
                            }

                            std::lock_guard<std::mutex> wLock(state->widgetMutex);
                            if (state->widget &&
                                !state->framePending.exchange(true, std::memory_order_acq_rel)) {
                                QMetaObject::invokeMethod(
                                    state->widget, "onFrameReady", Qt::QueuedConnection);
                            }
                        }
                    }
                    gs_stagesurface_unmap(state->stages[readIdx]);
                }
                state->stageReady[readIdx] = false;
            }

            // 2. Render source into offscreen texrender and stage for next capture cycle
            OBSSource source = OBSGetStrongRef(state->weakSource);
            if (!source) {
                continue;
            }

            uint32_t sourceCX = obs_source_get_width(source);
            uint32_t sourceCY = obs_source_get_height(source);
            if (sourceCX == 0 || sourceCY == 0) {
                obs_video_info ovi = {};
                if (obs_get_video_info(&ovi)) {
                    sourceCX = ovi.base_width;
                    sourceCY = ovi.base_height;
                }
            }
            if (sourceCX == 0 || sourceCY == 0) {
                continue;
            }

            const float sourceAspect = static_cast<float>(sourceCX) / static_cast<float>(sourceCY);
            const float targetAspect = static_cast<float>(kThumbWidth) / static_cast<float>(kThumbHeight);

            int drawW = static_cast<int>(kThumbWidth);
            int drawH = static_cast<int>(kThumbHeight);
            int drawX = 0;
            int drawY = 0;

            if (targetAspect > sourceAspect) {
                drawW = std::clamp(
                    static_cast<int>(static_cast<float>(kThumbHeight) * sourceAspect),
                    1,
                    static_cast<int>(kThumbWidth));
                drawX = (static_cast<int>(kThumbWidth) - drawW) / 2;
            } else {
                drawH = std::clamp(
                    static_cast<int>(static_cast<float>(kThumbWidth) / sourceAspect),
                    1,
                    static_cast<int>(kThumbHeight));
                drawY = (static_cast<int>(kThumbHeight) - drawH) / 2;
            }

            gs_texrender_reset(state->texrender);
            if (gs_texrender_begin(state->texrender, kThumbWidth, kThumbHeight)) {
                struct vec4 clearColor;
                vec4_set(&clearColor, 0.078f, 0.082f, 0.094f, 1.0f);
                gs_clear(GS_CLEAR_COLOR, &clearColor, 0.0f, 0);

                gs_viewport_push();
                gs_projection_push();
                gs_matrix_push();
                gs_blend_state_push();

                gs_reset_blend_state();
                gs_matrix_identity();
                gs_ortho(0.0f, static_cast<float>(sourceCX),
                         0.0f, static_cast<float>(sourceCY),
                         -100.0f, 100.0f);
                gs_set_viewport(drawX, drawY, drawW, drawH);

                obs_source_video_render(source);

                gs_blend_state_pop();
                gs_matrix_pop();
                gs_projection_pop();
                gs_viewport_pop();
                gs_texrender_end(state->texrender);

                if (gs_texture_t *tex = gs_texrender_get_texture(state->texrender)) {
                    gs_stage_texture(state->stages[state->writeIdx], tex);
                    state->stageReady[state->writeIdx] = true;
                    state->writeIdx = 1 - state->writeIdx;
                    state->lastCaptureNs = now;
                    ++capturedThisFrame;
                }
            }
        }

        bool shouldRemoveCallback = false;
        {
            std::lock_guard<std::mutex> lock(hub->mutex_);
            hub->roundRobinCursor_ = nextCursor;
            if (hasDead) {
                std::erase_if(hub->states_, [](const std::shared_ptr<SourcePreviewWidget::RenderState> &s) {
                    return !s || !s->alive.load(std::memory_order_acquire);
                });
                if (hub->states_.empty() && hub->callbackRegistered_) {
                    hub->callbackRegistered_ = false;
                    shouldRemoveCallback = true;
                }
            }
        }
        if (shouldRemoveCallback) {
            obs_remove_main_render_callback(&ThumbnailRenderHub::onMainRender, hub);
        }
    });
}

} // namespace

void SourcePreviewWidget::shutdownRenderHub()
{
    ThumbnailRenderHub::instance().shutdown();
}

SourcePreviewWidget::SourcePreviewWidget(OBSWeakSource weakSource, QWidget *parent)
    : QWidget(parent),
      state_(std::make_shared<RenderState>())
{
    state_->weakSource = std::move(weakSource);
    state_->widget = this;

    setAttribute(Qt::WA_OpaquePaintEvent);
    ThumbnailRenderHub::instance().addState(state_);
}

SourcePreviewWidget::~SourcePreviewWidget()
{
    widgetVisible_ = false;
    setShowingActive(false);

    if (state_) {
        state_->visible.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_->widgetMutex);
            state_->widget = nullptr;
        }
        state_->alive.store(false, std::memory_order_release);
    }
}

void SourcePreviewWidget::setViewportVisible(bool visible)
{
    if (viewportVisible_ == visible) {
        return;
    }
    viewportVisible_ = visible;
    updateEffectiveVisibility();
}

void SourcePreviewWidget::updateEffectiveVisibility()
{
    const bool effective = widgetVisible_ && viewportVisible_;
    if (effective) {
        setShowingActive(true);
        if (state_) {
            state_->hiddenSinceNs.store(0, std::memory_order_relaxed);
            state_->visible.store(true, std::memory_order_release);
        }
    } else {
        if (state_) {
            state_->visible.store(false, std::memory_order_release);
            state_->hiddenSinceNs.store(os_gettime_ns(), std::memory_order_relaxed);
        }
        setShowingActive(false);
    }
}

void SourcePreviewWidget::setShowingActive(bool active)
{
    if (active == showingIncremented_ || !state_) {
        return;
    }

    if (OBSSource source = OBSGetStrongRef(state_->weakSource)) {
        if (active) {
            obs_source_inc_showing(source);
        } else {
            obs_source_dec_showing(source);
        }
        showingIncremented_ = active;
    } else if (!active) {
        showingIncremented_ = false;
    }
}

void SourcePreviewWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    widgetVisible_ = true;
    updateEffectiveVisibility();
}

void SourcePreviewWidget::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    widgetVisible_ = false;
    updateEffectiveVisibility();
}

void SourcePreviewWidget::onFrameReady()
{
    if (!state_) {
        return;
    }

    state_->framePending.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(state_->imageMutex);
        if (!state_->latestFrame.isNull()) {
            std::swap(displayImage_, state_->latestFrame);
        }
    }

    if (widgetVisible_ && viewportVisible_) {
        update();
    }
}

void SourcePreviewWidget::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event);

    QPainter painter(this);
    painter.fillRect(rect(), QColor(0x14, 0x15, 0x18));

    if (displayImage_.isNull()) {
        return;
    }

    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const QSize targetSize = displayImage_.size().scaled(size(), Qt::KeepAspectRatio);
    const QRect targetRect(
        (width() - targetSize.width()) / 2,
        (height() - targetSize.height()) / 2,
        targetSize.width(),
        targetSize.height());

    painter.drawImage(targetRect, displayImage_);
}

void SourcePreviewWidget::mousePressEvent(QMouseEvent *event)
{
    event->ignore();
}

void SourcePreviewWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    event->ignore();
}
