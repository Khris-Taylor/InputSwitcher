#include "ui/VerticalProgramDock.hpp"
#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/VerticalProgramManager.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"
#include "ui/VerticalSettingsDialog.hpp"

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QDoubleSpinBox>
#include <QEnterEvent>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPushButton>
#include <QResizeEvent>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;

namespace {
constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kControlsVisibleKey = "vertical/controlsVisible";
constexpr const char *kCompactModeKey = "vertical/compactMode";
constexpr double kHandleHitRadiusPx = 7.0;
constexpr double kHandleVisualSizePx = 8.0;
constexpr double kSnapThresholdPx = 6.0;

QString targetDisplayName(VerticalEditTargetKind kind)
{
    switch (kind) {
    case VerticalEditTargetKind::Main:
        return i18n::tr("Vertical.Target.Main");
    case VerticalEditTargetKind::Dsk1:
        return i18n::trFmt("Vertical.Target.DskN", 1);
    case VerticalEditTargetKind::Dsk2:
        return i18n::trFmt("Vertical.Target.DskN", 2);
    case VerticalEditTargetKind::Dsk3:
        return i18n::trFmt("Vertical.Target.DskN", 3);
    case VerticalEditTargetKind::Dsk4:
        return i18n::trFmt("Vertical.Target.DskN", 4);
    case VerticalEditTargetKind::Overlay:
        return i18n::tr("Vertical.Target.Overlay");
    case VerticalEditTargetKind::None:
    default:
        return {};
    }
}

QString targetShortTag(VerticalEditTargetKind kind)
{
    switch (kind) {
    case VerticalEditTargetKind::Main:
        return QStringLiteral("PGM");
    case VerticalEditTargetKind::Dsk1:
        return QStringLiteral("DSK 1");
    case VerticalEditTargetKind::Dsk2:
        return QStringLiteral("DSK 2");
    case VerticalEditTargetKind::Dsk3:
        return QStringLiteral("DSK 3");
    case VerticalEditTargetKind::Dsk4:
        return QStringLiteral("DSK 4");
    case VerticalEditTargetKind::Overlay:
        return QStringLiteral("Overlay 9:16");
    case VerticalEditTargetKind::None:
    default:
        return {};
    }
}
} // namespace

class VerticalPreviewWidget final : public QWidget {
    Q_OBJECT

public:
    enum class HitHandle {
        None,
        Body,
        TopLeft,
        Top,
        TopRight,
        Right,
        BottomRight,
        Bottom,
        BottomLeft,
        Left,
    };

    explicit VerticalPreviewWidget(VerticalProgramManager *manager, QWidget *parent = nullptr)
        : QWidget(parent),
          manager_(manager)
    {
        setObjectName(QStringLiteral("VerticalPreviewWidget"));
        setMinimumSize(144, 240);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setMouseTracking(true);
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::ArrowCursor);

        compactMenuBtn_ = new QPushButton(QStringLiteral("⋮"), this);
        compactMenuBtn_->setObjectName(QStringLiteral("VerticalCornerMenuBtn"));
        compactMenuBtn_->setFixedSize(22, 22);
        compactMenuBtn_->setCursor(Qt::PointingHandCursor);
        compactMenuBtn_->setToolTip(i18n::tr("Vertical.MenuBtnTip"));
        compactMenuBtn_->setStyleSheet(QStringLiteral(
            "QPushButton#VerticalCornerMenuBtn {"
            "  background-color: rgba(15, 23, 42, 185);"
            "  color: #f8fafc;"
            "  border: 1px solid rgba(148, 163, 184, 150);"
            "  border-radius: 4px;"
            "  font-size: 13px;"
            "  font-weight: bold;"
            "  padding: 0px;"
            "}"
            "QPushButton#VerticalCornerMenuBtn:hover {"
            "  background-color: rgba(30, 41, 59, 235);"
            "}"));
        compactMenuBtn_->hide();
        connect(compactMenuBtn_, &QPushButton::clicked, this, [this]() {
            emit contextMenuRequested(compactMenuBtn_->mapToGlobal(QPoint(compactMenuBtn_->width(),
                                                                          compactMenuBtn_->height())));
        });

        hudTimer_ = new QTimer(this);
        hudTimer_->setSingleShot(true);
        hudTimer_->setInterval(900);
        connect(hudTimer_, &QTimer::timeout, this, [this]() {
            showHud_ = false;
            update();
        });
    }

    void updateFrame(const QImage &frame)
    {
        if (!frame.isNull()) {
            frame_ = frame;
            update();
        }
    }

    void setSafeZone(VerticalSafeZonePreset preset)
    {
        if (safeZone_ != preset) {
            safeZone_ = preset;
            update();
        }
    }

    void setCompactMenuHintEnabled(bool enabled)
    {
        if (compactMenuEnabled_ == enabled) {
            return;
        }
        compactMenuEnabled_ = enabled;
        repositionCornerMenuBtn();
        if (compactMenuBtn_) {
            compactMenuBtn_->setVisible(enabled && underMouse());
        }
        update();
    }

    void setOutputTally(bool recActive, const QString &recText, int verticalLiveCount)
    {
        if (tallyRecActive_ == recActive && tallyRecText_ == recText &&
            tallyVerticalLiveCount_ == verticalLiveCount) {
            return;
        }
        tallyRecActive_ = recActive;
        tallyRecText_ = recText;
        tallyVerticalLiveCount_ = verticalLiveCount;
        if (compactMenuEnabled_) {
            update();
        }
    }

    void setEditMode(bool enabled)
    {
        if (editMode_ == enabled) {
            return;
        }
        editMode_ = enabled;
        dragging_ = false;
        activeHandle_ = HitHandle::None;
        snapActiveX_ = false;
        snapActiveY_ = false;
        setFocusPolicy(enabled ? Qt::StrongFocus : Qt::NoFocus);
        if (enabled) {
            setFocus(Qt::OtherFocusReason);
            if (selectedTarget_ == VerticalEditTargetKind::None) {
                selectedTarget_ = VerticalEditTargetKind::Main;
            }
        } else {
            selectedTarget_ = VerticalEditTargetKind::None;
            setCursor(Qt::ArrowCursor);
        }
        update();
    }

    bool isEditMode() const { return editMode_; }
    VerticalEditTargetKind selectedTarget() const { return selectedTarget_; }

    void clearSelection()
    {
        if (selectedTarget_ != VerticalEditTargetKind::None) {
            selectedTarget_ = VerticalEditTargetKind::None;
            update();
        }
    }

    void showHud(const QString &text)
    {
        hudText_ = text;
        showHud_ = true;
        hudTimer_->start();
        update();
    }

signals:
    void contextMenuRequested(const QPoint &globalPos);

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        repositionCornerMenuBtn();
    }

    void enterEvent(QEnterEvent *event) override
    {
        QWidget::enterEvent(event);
        if (compactMenuEnabled_ && compactMenuBtn_) {
            repositionCornerMenuBtn();
            compactMenuBtn_->show();
            compactMenuBtn_->raise();
        }
    }

    void leaveEvent(QEvent *event) override
    {
        QWidget::leaveEvent(event);
        if (compactMenuBtn_) {
            compactMenuBtn_->hide();
        }
        if (!dragging_) {
            setCursor(Qt::ArrowCursor);
        }
    }

    void contextMenuEvent(QContextMenuEvent *event) override
    {
        if (event) {
            emit contextMenuRequested(event->globalPos());
            event->accept();
            return;
        }
        QWidget::contextMenuEvent(event);
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (!editMode_ || !manager_ || !event) {
            QWidget::keyPressEvent(event);
            return;
        }
        if (event->key() == Qt::Key_Escape) {
            clearSelection();
            event->accept();
            return;
        }

        if (selectedTarget_ == VerticalEditTargetKind::None) {
            QWidget::keyPressEvent(event);
            return;
        }

        const float stepPx = (event->modifiers() & Qt::ShiftModifier) ? 10.0f : 2.0f;
        float dx = 0.0f;
        float dy = 0.0f;
        switch (event->key()) {
        case Qt::Key_Left:  dx = -stepPx; break;
        case Qt::Key_Right: dx = stepPx;  break;
        case Qt::Key_Up:    dy = -stepPx; break;
        case Qt::Key_Down:  dy = stepPx;  break;
        default:
            QWidget::keyPressEvent(event);
            return;
        }

        const VerticalItemGeometry g = manager_->itemGeometry(selectedTarget_);
        const VerticalProgramConfig cfg = manager_->config();
        if (!g.active || cfg.width <= 0 || cfg.height <= 0) {
            event->accept();
            return;
        }
        const float W = static_cast<float>(cfg.width);
        const float H = static_cast<float>(cfg.height);
        const float nextPosX = static_cast<float>((g.canvasRect.center().x() + dx) / W);
        const float nextPosY = static_cast<float>((g.canvasRect.center().y() + dy) / H);
        applyTransformToTarget(selectedTarget_, nextPosX, nextPosY, g.scale,
                               g.cropLeft, g.cropRight, g.cropTop, g.cropBottom, true);
        showHud(QStringLiteral("%1: %2, %3")
                    .arg(targetShortTag(selectedTarget_))
                    .arg(static_cast<int>(std::lround(nextPosX * W)))
                    .arg(static_cast<int>(std::lround(nextPosY * H))));
        event->accept();
    }

    void wheelEvent(QWheelEvent *event) override
    {
        if (!editMode_ || !manager_ || !event) {
            QWidget::wheelEvent(event);
            return;
        }
        const int deltaY = event->angleDelta().y();
        if (deltaY == 0) {
            event->accept();
            return;
        }
        VerticalEditTargetKind target = selectedTarget_;
        if (target == VerticalEditTargetKind::None) {
            target = VerticalEditTargetKind::Main;
            selectedTarget_ = target;
        }
        const VerticalItemGeometry g = manager_->itemGeometry(target);
        const VerticalProgramConfig cfg = manager_->config();
        if (!g.active || cfg.width <= 0 || cfg.height <= 0) {
            event->accept();
            return;
        }
        const float step = (deltaY > 0 ? 0.05f : -0.05f);
        const float minS = (target == VerticalEditTargetKind::Main) ? 0.25f : 0.10f;
        const float maxS = (target == VerticalEditTargetKind::Main) ? 3.0f : 4.0f;
        const float nextScale = std::clamp(g.scale + step, minS, maxS);
        const float posX = static_cast<float>(g.canvasRect.center().x() / cfg.width);
        const float posY = static_cast<float>(g.canvasRect.center().y() / cfg.height);
        applyTransformToTarget(target, posX, posY, nextScale,
                               g.cropLeft, g.cropRight, g.cropTop, g.cropBottom, true);
        showHud(QStringLiteral("%1: %2x")
                    .arg(targetShortTag(target))
                    .arg(QString::number(static_cast<double>(nextScale), 'f', 2)));
        event->accept();
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (!editMode_ || !manager_ || event->button() != Qt::LeftButton) {
            QWidget::mousePressEvent(event);
            return;
        }
        setFocus(Qt::MouseFocusReason);

        const QRect vr = computeVideoRect();
        const VerticalProgramConfig cfg = manager_->config();
        if (vr.isEmpty() || cfg.width <= 0 || cfg.height <= 0) {
            event->accept();
            return;
        }
        const float W = static_cast<float>(cfg.width);
        const float H = static_cast<float>(cfg.height);
        const QPointF wPos = event->position();

        // 1. Check handles of currently selected item first.
        if (selectedTarget_ != VerticalEditTargetKind::None) {
            const VerticalItemGeometry selG = manager_->itemGeometry(selectedTarget_);
            if (selG.active) {
                const QRectF wr = toWidgetRect(selG.canvasRect, vr, W, H);
                const HitHandle h = hitTestHandle(wPos, wr);
                if (h != HitHandle::None) {
                    beginDrag(selG, h, toCanvasPoint(wPos, vr, W, H));
                    event->accept();
                    return;
                }
            }
        }

        // 2. Hit-test item bodies top-to-bottom (Overlay -> DSK 4..1 -> Main).
        const QList<VerticalItemGeometry> items = manager_->interactiveItemGeometries();
        for (int i = items.size() - 1; i >= 0; --i) {
            const VerticalItemGeometry &g = items.at(i);
            const QRectF wr = toWidgetRect(g.canvasRect, vr, W, H);
            if (wr.contains(wPos)) {
                selectedTarget_ = g.kind;
                beginDrag(g, HitHandle::Body, toCanvasPoint(wPos, vr, W, H));
                update();
                event->accept();
                return;
            }
        }

        // 3. Clicked empty background: clear selection.
        clearSelection();
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (!editMode_ || !manager_) {
            QWidget::mouseMoveEvent(event);
            return;
        }
        const QRect vr = computeVideoRect();
        const VerticalProgramConfig cfg = manager_->config();
        if (vr.isEmpty() || cfg.width <= 0 || cfg.height <= 0) {
            QWidget::mouseMoveEvent(event);
            return;
        }
        const float W = static_cast<float>(cfg.width);
        const float H = static_cast<float>(cfg.height);
        const QPointF wPos = event->position();

        if (!dragging_) {
            HitHandle hoverHandle = HitHandle::None;
            if (selectedTarget_ != VerticalEditTargetKind::None) {
                const VerticalItemGeometry selG = manager_->itemGeometry(selectedTarget_);
                if (selG.active) {
                    const QRectF wr = toWidgetRect(selG.canvasRect, vr, W, H);
                    hoverHandle = hitTestHandle(wPos, wr);
                    if (hoverHandle == HitHandle::None && wr.contains(wPos)) {
                        hoverHandle = HitHandle::Body;
                    }
                }
            }
            if (hoverHandle == HitHandle::None) {
                const QList<VerticalItemGeometry> items = manager_->interactiveItemGeometries();
                for (int i = items.size() - 1; i >= 0; --i) {
                    const QRectF wr = toWidgetRect(items.at(i).canvasRect, vr, W, H);
                    if (wr.contains(wPos)) {
                        hoverHandle = HitHandle::Body;
                        break;
                    }
                }
            }
            updateCursorForHandle(hoverHandle);
            QWidget::mouseMoveEvent(event);
            return;
        }

        const QPointF curCanvas = toCanvasPoint(wPos, vr, W, H);
        const bool isMain = (selectedTarget_ == VerticalEditTargetKind::Main);
        const bool altHeld = (event->modifiers() & Qt::AltModifier) != 0;
        const bool ctrlHeld = (event->modifiers() & Qt::ControlModifier) != 0;
        snapActiveX_ = false;
        snapActiveY_ = false;

        if (activeHandle_ == HitHandle::Body) {
            const QPointF delta = curCanvas - dragStartCanvasPt_;
            QPointF center = dragStartCanvasRect_.center() + delta;
            const double halfW = dragStartCanvasRect_.width() * 0.5;
            const double halfH = dragStartCanvasRect_.height() * 0.5;

            if (!ctrlHeld) {
                const double sx = static_cast<double>(vr.width()) / static_cast<double>(W);
                const double snapCanvas = (sx > 0.0001) ? (kSnapThresholdPx / sx) : 8.0;

                double bestDx = snapCanvas + 1.0;
                double snapX = 0.0;
                auto trySnapX = [&](double candidate, double targetLine) {
                    const double diff = targetLine - candidate;
                    if (std::abs(diff) <= snapCanvas && std::abs(diff) < std::abs(bestDx)) {
                        bestDx = diff;
                        snapX = targetLine;
                    }
                };
                trySnapX(center.x(), W * 0.5);
                trySnapX(center.x() - halfW, 0.0);
                trySnapX(center.x() + halfW, W);
                if (std::abs(bestDx) <= snapCanvas) {
                    center.setX(center.x() + bestDx);
                    snapActiveX_ = true;
                    snapCanvasX_ = snapX;
                }

                double bestDy = snapCanvas + 1.0;
                double snapY = 0.0;
                auto trySnapY = [&](double candidate, double targetLine) {
                    const double diff = targetLine - candidate;
                    if (std::abs(diff) <= snapCanvas && std::abs(diff) < std::abs(bestDy)) {
                        bestDy = diff;
                        snapY = targetLine;
                    }
                };
                trySnapY(center.y(), H * 0.5);
                trySnapY(center.y() - halfH, 0.0);
                trySnapY(center.y() + halfH, H);
                if (std::abs(bestDy) <= snapCanvas) {
                    center.setY(center.y() + bestDy);
                    snapActiveY_ = true;
                    snapCanvasY_ = snapY;
                }
            }

            const float nextPosX = static_cast<float>(center.x() / W);
            const float nextPosY = static_cast<float>(center.y() / H);
            applyTransformToTarget(selectedTarget_, nextPosX, nextPosY, dragStartScale_,
                                   dragStartCropL_, dragStartCropR_, dragStartCropT_, dragStartCropB_,
                                   false);
            showHud(QStringLiteral("%1: %2, %3")
                        .arg(targetShortTag(selectedTarget_))
                        .arg(static_cast<int>(std::lround(center.x())))
                        .arg(static_cast<int>(std::lround(center.y()))));
            event->accept();
            return;
        }

        const bool isSideHandle = (activeHandle_ == HitHandle::Left || activeHandle_ == HitHandle::Right ||
                                   activeHandle_ == HitHandle::Top || activeHandle_ == HitHandle::Bottom);
        if (altHeld && isSideHandle) {
            const float absScale = std::max(0.0001f, dragStartBaseScale_ * dragStartScale_);
            float cL = dragStartCropL_;
            float cR = dragStartCropR_;
            float cT = dragStartCropT_;
            float cB = dragStartCropB_;
            QPointF newCenter = dragStartCanvasRect_.center();
            const double dx = curCanvas.x() - dragStartCanvasPt_.x();
            const double dy = curCanvas.y() - dragStartCanvasPt_.y();

            if (activeHandle_ == HitHandle::Left) {
                const float maxL = std::min(0.45f, 0.90f - dragStartCropR_);
                cL = std::clamp(dragStartCropL_ + static_cast<float>(dx / (absScale * dragStartSrcW_)), 0.0f, maxL);
                const float dPx = (cL - dragStartCropL_) * dragStartSrcW_ * absScale;
                newCenter.setX(dragStartCanvasRect_.center().x() + dPx * 0.5);
            } else if (activeHandle_ == HitHandle::Right) {
                const float maxR = std::min(0.45f, 0.90f - dragStartCropL_);
                cR = std::clamp(dragStartCropR_ - static_cast<float>(dx / (absScale * dragStartSrcW_)), 0.0f, maxR);
                const float dPx = (cR - dragStartCropR_) * dragStartSrcW_ * absScale;
                newCenter.setX(dragStartCanvasRect_.center().x() - dPx * 0.5);
            } else if (activeHandle_ == HitHandle::Top) {
                const float maxT = std::min(0.45f, 0.90f - dragStartCropB_);
                cT = std::clamp(dragStartCropT_ + static_cast<float>(dy / (absScale * dragStartSrcH_)), 0.0f, maxT);
                const float dPx = (cT - dragStartCropT_) * dragStartSrcH_ * absScale;
                newCenter.setY(dragStartCanvasRect_.center().y() + dPx * 0.5);
            } else if (activeHandle_ == HitHandle::Bottom) {
                const float maxB = std::min(0.45f, 0.90f - dragStartCropT_);
                cB = std::clamp(dragStartCropB_ - static_cast<float>(dy / (absScale * dragStartSrcH_)), 0.0f, maxB);
                const float dPx = (cB - dragStartCropB_) * dragStartSrcH_ * absScale;
                newCenter.setY(dragStartCanvasRect_.center().y() - dPx * 0.5);
            }

            applyTransformToTarget(selectedTarget_,
                                   static_cast<float>(newCenter.x() / W),
                                   static_cast<float>(newCenter.y() / H),
                                   dragStartScale_, cL, cR, cT, cB, false);
            showHud(QStringLiteral("Crop L:%1% R:%2% T:%3% B:%4%")
                        .arg(static_cast<int>(std::lround(cL * 100.0f)))
                        .arg(static_cast<int>(std::lround(cR * 100.0f)))
                        .arg(static_cast<int>(std::lround(cT * 100.0f)))
                        .arg(static_cast<int>(std::lround(cB * 100.0f))));
            event->accept();
            return;
        }

        // Proportional scale anchored to opposite corner or edge.
        const float minScale = isMain ? 0.25f : 0.10f;
        const float maxScale = isMain ? 3.0f : 4.0f;
        const QRectF r = dragStartCanvasRect_;
        double ratio = 1.0;
        QPointF newCenter = r.center();

        auto applyCorner = [&](const QPointF &anchor, const QPointF &origCorner) {
            const QPointF origVec = origCorner - anchor;
            const double lenSq = origVec.x() * origVec.x() + origVec.y() * origVec.y();
            if (lenSq > 1.0) {
                const QPointF curVec = curCanvas - anchor;
                ratio = (curVec.x() * origVec.x() + curVec.y() * origVec.y()) / lenSq;
            }
            const float nextScale = std::clamp(dragStartScale_ * static_cast<float>(ratio), minScale, maxScale);
            const double effRatio = static_cast<double>(nextScale) / std::max(0.0001, static_cast<double>(dragStartScale_));
            const double sxSign = (origCorner.x() >= anchor.x()) ? 1.0 : -1.0;
            const double sySign = (origCorner.y() >= anchor.y()) ? 1.0 : -1.0;
            newCenter = QPointF(anchor.x() + sxSign * (r.width() * effRatio * 0.5),
                                anchor.y() + sySign * (r.height() * effRatio * 0.5));
            return nextScale;
        };

        float nextScale = dragStartScale_;
        switch (activeHandle_) {
        case HitHandle::TopLeft:
            nextScale = applyCorner(r.bottomRight(), r.topLeft());
            break;
        case HitHandle::TopRight:
            nextScale = applyCorner(r.bottomLeft(), r.topRight());
            break;
        case HitHandle::BottomRight:
            nextScale = applyCorner(r.topLeft(), r.bottomRight());
            break;
        case HitHandle::BottomLeft:
            nextScale = applyCorner(r.topRight(), r.bottomLeft());
            break;
        case HitHandle::Left: {
            const double anchorX = r.right();
            ratio = (anchorX - curCanvas.x()) / std::max(1.0, r.width());
            nextScale = std::clamp(dragStartScale_ * static_cast<float>(ratio), minScale, maxScale);
            const double effRatio = static_cast<double>(nextScale) / std::max(0.0001, static_cast<double>(dragStartScale_));
            newCenter = QPointF(anchorX - r.width() * effRatio * 0.5, r.center().y());
            break;
        }
        case HitHandle::Right: {
            const double anchorX = r.left();
            ratio = (curCanvas.x() - anchorX) / std::max(1.0, r.width());
            nextScale = std::clamp(dragStartScale_ * static_cast<float>(ratio), minScale, maxScale);
            const double effRatio = static_cast<double>(nextScale) / std::max(0.0001, static_cast<double>(dragStartScale_));
            newCenter = QPointF(anchorX + r.width() * effRatio * 0.5, r.center().y());
            break;
        }
        case HitHandle::Top: {
            const double anchorY = r.bottom();
            ratio = (anchorY - curCanvas.y()) / std::max(1.0, r.height());
            nextScale = std::clamp(dragStartScale_ * static_cast<float>(ratio), minScale, maxScale);
            const double effRatio = static_cast<double>(nextScale) / std::max(0.0001, static_cast<double>(dragStartScale_));
            newCenter = QPointF(r.center().x(), anchorY - r.height() * effRatio * 0.5);
            break;
        }
        case HitHandle::Bottom: {
            const double anchorY = r.top();
            ratio = (curCanvas.y() - anchorY) / std::max(1.0, r.height());
            nextScale = std::clamp(dragStartScale_ * static_cast<float>(ratio), minScale, maxScale);
            const double effRatio = static_cast<double>(nextScale) / std::max(0.0001, static_cast<double>(dragStartScale_));
            newCenter = QPointF(r.center().x(), anchorY + r.height() * effRatio * 0.5);
            break;
        }
        default:
            break;
        }

        applyTransformToTarget(selectedTarget_,
                               static_cast<float>(newCenter.x() / W),
                               static_cast<float>(newCenter.y() / H),
                               nextScale, dragStartCropL_, dragStartCropR_, dragStartCropT_, dragStartCropB_,
                               false);
        showHud(QStringLiteral("%1: %2x")
                    .arg(targetShortTag(selectedTarget_))
                    .arg(QString::number(static_cast<double>(nextScale), 'f', 2)));
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (dragging_ && event->button() == Qt::LeftButton) {
            dragging_ = false;
            activeHandle_ = HitHandle::None;
            snapActiveX_ = false;
            snapActiveY_ = false;
            if (manager_) {
                manager_->flushPreferences();
            }
            update();
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (!editMode_ || !manager_ || event->button() != Qt::LeftButton) {
            QWidget::mouseDoubleClickEvent(event);
            return;
        }
        VerticalEditTargetKind target = selectedTarget_;
        if (target == VerticalEditTargetKind::None) {
            target = VerticalEditTargetKind::Main;
        }
        resetTarget(target);
        showHud(i18n::tr("Vertical.Hud.TransformReset"));
        event->accept();
    }

    void paintEvent(QPaintEvent *) override
    {
        const ThemeStyle::Tokens tok = ThemeStyle::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.fillRect(rect(), QColor(tok.videoMatteBg));

        const QRect videoRect = computeVideoRect();
        if (videoRect.isEmpty()) {
            return;
        }

        const qreal cornerRadius = 6.0;
        QPainterPath clipPath;
        clipPath.addRoundedRect(QRectF(videoRect), cornerRadius, cornerRadius);

        p.save();
        p.setClipPath(clipPath);
        p.fillRect(videoRect, Qt::black);
        if (!frame_.isNull()) {
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            p.drawImage(videoRect, frame_);
        } else {
            p.setPen(QColor(tok.textMuted));
            QFont f = p.font();
            f.setPointSize(9);
            p.setFont(f);
            p.drawText(videoRect, Qt::AlignCenter, i18n::tr("Vertical.WaitingFrame"));
        }
        p.restore();

        // Rounded semantic bezel around the 9:16 frame
        QColor bezelColor(tok.verticalBorder);
        if (editMode_) {
            bezelColor = QColor(QStringLiteral("#f59e0b"));
        } else if (tallyRecActive_ || tallyVerticalLiveCount_ > 0) {
            bezelColor = QColor(tok.pgmBorder);
        } else {
            bezelColor.setAlpha(185);
        }
        p.setPen(QPen(bezelColor, 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(videoRect).adjusted(0.75, 0.75, -0.75, -0.75), cornerRadius, cornerRadius);

        // Optional Safe Zone overlay (preview only — never sent on-air)
        if (safeZone_ != VerticalSafeZonePreset::Off) {
            paintSafeZones(p, videoRect);
        }

        // Edit Mode overlay (OBS-style bounding box, handles, crop indicators & snap lines)
        if (editMode_ && manager_) {
            paintEditOverlay(p, videoRect);
        }

        // Unobtrusive broadcast tally pills in Preview-Only mode
        if (compactMenuEnabled_ && (tallyRecActive_ || tallyVerticalLiveCount_ > 0)) {
            QFont tf = p.font();
            tf.setPointSize(7);
            tf.setBold(true);
            p.setFont(tf);
            const QFontMetrics fm(tf);
            int pillX = videoRect.left() + 6;
            const int pillY = videoRect.top() + 6;
            auto drawPill = [&](const QString &txt, const QString &bgHex) {
                const int pw = fm.horizontalAdvance(txt) + 12;
                const QRect pr(pillX, pillY, pw, 18);
                p.setBrush(QColor(bgHex));
                p.setPen(Qt::NoPen);
                p.drawRoundedRect(pr, 4, 4);
                p.setPen(Qt::white);
                p.drawText(pr, Qt::AlignCenter, txt);
                pillX += pw + 4;
            };
            if (tallyRecActive_) {
                drawPill(tallyRecText_, tok.recBg);
            }
            if (tallyVerticalLiveCount_ > 0) {
                drawPill(tallyVerticalLiveCount_ == 1
                             ? QStringLiteral("LIVE")
                             : QStringLiteral("LIVE (%1)").arg(tallyVerticalLiveCount_),
                         tok.liveBg);
            }
        }

        if (showHud_ && !hudText_.isEmpty()) {
            QFont f = p.font();
            f.setPointSize(8);
            f.setBold(true);
            p.setFont(f);
            const QFontMetrics fm(f);
            const int pw = std::clamp(fm.horizontalAdvance(hudText_) + 16, 84, std::max(84, videoRect.width() - 8));
            const QRect pill(videoRect.center().x() - pw / 2, videoRect.top() + 8, pw, 20);
            p.setBrush(QColor(0, 0, 0, 200));
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(pill, 4, 4);
            p.setPen(Qt::white);
            p.drawText(pill, Qt::AlignCenter, hudText_);
        }
    }

private:
    QRect computeVideoRect() const
    {
        const QSize ws = size();
        if (ws.isEmpty()) {
            return {};
        }
        float targetAspect = 9.0f / 16.0f;
        if (manager_) {
            const VerticalProgramConfig cfg = manager_->config();
            if (cfg.height > 0) {
                targetAspect = static_cast<float>(cfg.width) / static_cast<float>(cfg.height);
            }
        }
        const float widgetAspect = static_cast<float>(ws.width()) / static_cast<float>(ws.height());
        int drawW = ws.width();
        int drawH = ws.height();
        int drawX = 0;
        int drawY = 0;
        if (widgetAspect > targetAspect) {
            drawW = std::max(1, static_cast<int>(std::lround(static_cast<float>(ws.height()) * targetAspect)));
            drawX = (ws.width() - drawW) / 2;
        } else {
            drawH = std::max(1, static_cast<int>(std::lround(static_cast<float>(ws.width()) / targetAspect)));
            drawY = (ws.height() - drawH) / 2;
        }
        return QRect(drawX, drawY, drawW, drawH);
    }

    static QPointF toCanvasPoint(const QPointF &wPt, const QRect &vr, float W, float H)
    {
        return QPointF(((wPt.x() - vr.left()) / std::max(1, vr.width())) * W,
                       ((wPt.y() - vr.top()) / std::max(1, vr.height())) * H);
    }

    static QRectF toWidgetRect(const QRectF &cr, const QRect &vr, float W, float H)
    {
        return QRectF(vr.left() + (cr.left() / W) * vr.width(),
                      vr.top() + (cr.top() / H) * vr.height(),
                      (cr.width() / W) * vr.width(),
                      (cr.height() / H) * vr.height());
    }

    static std::array<std::pair<HitHandle, QPointF>, 8> handlePoints(const QRectF &wr)
    {
        const double mx = wr.center().x();
        const double my = wr.center().y();
        return {{
            {HitHandle::TopLeft, wr.topLeft()},
            {HitHandle::Top, QPointF(mx, wr.top())},
            {HitHandle::TopRight, wr.topRight()},
            {HitHandle::Right, QPointF(wr.right(), my)},
            {HitHandle::BottomRight, wr.bottomRight()},
            {HitHandle::Bottom, QPointF(mx, wr.bottom())},
            {HitHandle::BottomLeft, wr.bottomLeft()},
            {HitHandle::Left, QPointF(wr.left(), my)},
        }};
    }

    static HitHandle hitTestHandle(const QPointF &pos, const QRectF &wr)
    {
        const auto pts = handlePoints(wr);
        for (const auto &hp : pts) {
            if (std::abs(pos.x() - hp.second.x()) <= kHandleHitRadiusPx &&
                std::abs(pos.y() - hp.second.y()) <= kHandleHitRadiusPx) {
                return hp.first;
            }
        }
        return HitHandle::None;
    }

    void updateCursorForHandle(HitHandle h)
    {
        switch (h) {
        case HitHandle::TopLeft:
        case HitHandle::BottomRight:
            setCursor(Qt::SizeFDiagCursor);
            break;
        case HitHandle::TopRight:
        case HitHandle::BottomLeft:
            setCursor(Qt::SizeBDiagCursor);
            break;
        case HitHandle::Left:
        case HitHandle::Right:
            setCursor(Qt::SizeHorCursor);
            break;
        case HitHandle::Top:
        case HitHandle::Bottom:
            setCursor(Qt::SizeVerCursor);
            break;
        case HitHandle::Body:
            setCursor(Qt::SizeAllCursor);
            break;
        case HitHandle::None:
        default:
            setCursor(Qt::ArrowCursor);
            break;
        }
    }

    void beginDrag(const VerticalItemGeometry &g, HitHandle h, const QPointF &canvasPt)
    {
        dragging_ = true;
        activeHandle_ = h;
        dragStartCanvasPt_ = canvasPt;
        dragStartCanvasRect_ = g.canvasRect;
        dragStartScale_ = g.scale;
        dragStartBaseScale_ = g.baseScale;
        dragStartSrcW_ = g.srcWidth;
        dragStartSrcH_ = g.srcHeight;
        dragStartCropL_ = g.cropLeft;
        dragStartCropR_ = g.cropRight;
        dragStartCropT_ = g.cropTop;
        dragStartCropB_ = g.cropBottom;
        updateCursorForHandle(h);
    }

    void applyTransformToTarget(VerticalEditTargetKind target,
                                float posX,
                                float posY,
                                float scale,
                                float cropL,
                                float cropR,
                                float cropT,
                                float cropB,
                                bool persist)
    {
        if (!manager_) {
            return;
        }
        if (target == VerticalEditTargetKind::Main) {
            bool usingOv = false;
            manager_->effectiveFramingForActiveSource(&usingOv);
            manager_->setMainDirectTransform(posX, posY, scale, cropL, cropR, cropT, cropB, usingOv, persist);
        } else if (target == VerticalEditTargetKind::Overlay) {
            VerticalOverlayTransform tr;
            tr.custom = true;
            tr.posX = posX;
            tr.posY = posY;
            tr.scale = scale;
            tr.cropLeft = cropL;
            tr.cropRight = cropR;
            tr.cropTop = cropT;
            tr.cropBottom = cropB;
            manager_->setIndependentOverlayTransform(tr, persist);
        } else {
            const int slot = static_cast<int>(target) - static_cast<int>(VerticalEditTargetKind::Dsk1);
            if (slot >= 0 && slot < VerticalProgramManager::kDskCount) {
                VerticalOverlayTransform tr;
                tr.custom = true;
                tr.posX = posX;
                tr.posY = posY;
                tr.scale = scale;
                tr.cropLeft = cropL;
                tr.cropRight = cropR;
                tr.cropTop = cropT;
                tr.cropBottom = cropB;
                manager_->setDskTransform(slot, tr, persist);
            }
        }
        update();
    }

    void resetTarget(VerticalEditTargetKind target)
    {
        if (!manager_) {
            return;
        }
        if (target == VerticalEditTargetKind::Main) {
            bool usingOv = false;
            manager_->effectiveFramingForActiveSource(&usingOv);
            manager_->resetMainTransform(usingOv);
        } else if (target == VerticalEditTargetKind::Overlay) {
            manager_->resetIndependentOverlayTransform();
        } else {
            const int slot = static_cast<int>(target) - static_cast<int>(VerticalEditTargetKind::Dsk1);
            if (slot >= 0 && slot < VerticalProgramManager::kDskCount) {
                manager_->resetDskTransform(slot);
            }
        }
        update();
    }

    void paintEditOverlay(QPainter &p, const QRect &vr) const
    {
        // Amber Edit Mode frame border + EDIT badge
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(245, 158, 11, 225), 2, Qt::SolidLine));
        p.drawRect(vr.adjusted(1, 1, -1, -1));

        QFont bf = p.font();
        bf.setPointSize(7);
        bf.setBold(true);
        p.setFont(bf);
        const QString editTxt = i18n::tr("Vertical.EditBadge");
        const QFontMetrics bfm(bf);
        const QRect editPill(vr.left() + 5, vr.top() + 5, bfm.horizontalAdvance(editTxt) + 10, 15);
        p.setBrush(QColor(245, 158, 11, 230));
        p.setPen(Qt::NoPen);
        p.drawRoundedRect(editPill, 3, 3);
        p.setPen(QColor(15, 23, 42));
        p.drawText(editPill, Qt::AlignCenter, editTxt);

        const VerticalProgramConfig cfg = manager_->config();
        if (cfg.width <= 0 || cfg.height <= 0) {
            return;
        }
        const float W = static_cast<float>(cfg.width);
        const float H = static_cast<float>(cfg.height);

        // Snap lines while dragging
        if (snapActiveX_) {
            const double wx = vr.left() + (snapCanvasX_ / W) * vr.width();
            p.setPen(QPen(QColor(56, 189, 248, 225), 1, Qt::DashLine));
            p.drawLine(QPointF(wx, vr.top()), QPointF(wx, vr.bottom()));
        }
        if (snapActiveY_) {
            const double wy = vr.top() + (snapCanvasY_ / H) * vr.height();
            p.setPen(QPen(QColor(56, 189, 248, 225), 1, Qt::DashLine));
            p.drawLine(QPointF(vr.left(), wy), QPointF(vr.right(), wy));
        }

        if (selectedTarget_ == VerticalEditTargetKind::None) {
            return;
        }
        const VerticalItemGeometry g = manager_->itemGeometry(selectedTarget_);
        if (!g.active) {
            return;
        }
        const QRectF wr = toWidgetRect(g.canvasRect, vr, W, H);
        const QColor red(239, 68, 68, 240);
        const QColor green(34, 197, 94, 240);

        // Draw edges individually so cropped edges appear OBS-style dashed green.
        auto drawEdge = [&](const QPointF &a, const QPointF &b, bool cropped) {
            p.setPen(cropped ? QPen(green, 2, Qt::DashLine) : QPen(red, 1.5, Qt::SolidLine));
            p.drawLine(a, b);
        };
        drawEdge(wr.topLeft(), wr.bottomLeft(), g.cropLeft > 0.001f);
        drawEdge(wr.topRight(), wr.bottomRight(), g.cropRight > 0.001f);
        drawEdge(wr.topLeft(), wr.topRight(), g.cropTop > 0.001f);
        drawEdge(wr.bottomLeft(), wr.bottomRight(), g.cropBottom > 0.001f);

        // 8 resize/crop handles
        const auto pts = handlePoints(wr);
        const double hs = kHandleVisualSizePx;
        for (const auto &hp : pts) {
            const bool isCroppedEdge =
                (hp.first == HitHandle::Left && g.cropLeft > 0.001f) ||
                (hp.first == HitHandle::Right && g.cropRight > 0.001f) ||
                (hp.first == HitHandle::Top && g.cropTop > 0.001f) ||
                (hp.first == HitHandle::Bottom && g.cropBottom > 0.001f);
            p.setBrush(Qt::white);
            p.setPen(QPen(isCroppedEdge ? green : red, 1.5));
            p.drawRect(QRectF(hp.second.x() - hs * 0.5, hp.second.y() - hs * 0.5, hs, hs));
        }

        // Target label pill clamped inside videoRect
        const QString tag = targetShortTag(selectedTarget_);
        if (!tag.isEmpty()) {
            const int tw = bfm.horizontalAdvance(tag) + 10;
            const int th = 15;
            int tx = static_cast<int>(std::lround(wr.left()));
            int ty = static_cast<int>(std::lround(wr.top())) - th - 2;
            if (ty < vr.top() + 2) {
                ty = std::max(vr.top() + 2, static_cast<int>(std::lround(wr.top())) + 3);
            }
            tx = std::clamp(tx, vr.left() + 2, std::max(vr.left() + 2, vr.right() - tw - 2));
            const QRect tagRect(tx, ty, tw, th);
            p.setBrush(red);
            p.setPen(Qt::NoPen);
            p.drawRoundedRect(tagRect, 2, 2);
            p.setPen(Qt::white);
            p.drawText(tagRect, Qt::AlignCenter, tag);
        }
    }

    void repositionCornerMenuBtn()
    {
        if (!compactMenuBtn_) {
            return;
        }
        compactMenuBtn_->move(std::max(2, width() - compactMenuBtn_->width() - 4), 4);
    }

    void paintSafeZones(QPainter &p, const QRect &vr) const
    {
        // Always draw a crisp full-frame 9:16 border and true centerlines/crosshair.
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(251, 191, 36, 175), 1, Qt::SolidLine));
        p.drawRect(vr.adjusted(0, 0, -1, -1));

        const int cx = vr.left() + vr.width() / 2;
        const int cy = vr.top() + vr.height() / 2;
        p.setPen(QPen(QColor(255, 255, 255, 95), 1, Qt::DashLine));
        p.drawLine(cx, vr.top(), cx, vr.bottom());
        p.drawLine(vr.left(), cy, vr.right(), cy);
        p.setPen(QPen(QColor(255, 255, 255, 190), 1, Qt::SolidLine));
        p.drawLine(cx - 6, cy, cx + 6, cy);
        p.drawLine(cx, cy - 6, cx, cy + 6);

        if (safeZone_ == VerticalSafeZonePreset::GridCenter) {
            const int x1 = vr.left() + static_cast<int>(std::lround(vr.width() / 3.0));
            const int x2 = vr.left() + static_cast<int>(std::lround((vr.width() * 2.0) / 3.0));
            const int y1 = vr.top() + static_cast<int>(std::lround(vr.height() / 3.0));
            const int y2 = vr.top() + static_cast<int>(std::lround((vr.height() * 2.0) / 3.0));
            p.setPen(QPen(QColor(251, 191, 36, 165), 1, Qt::DashLine));
            p.drawLine(x1, vr.top(), x1, vr.bottom());
            p.drawLine(x2, vr.top(), x2, vr.bottom());
            p.drawLine(vr.left(), y1, vr.right(), y1);
            p.drawLine(vr.left(), y2, vr.right(), y2);

            const int mx = static_cast<int>(std::lround(vr.width() * 0.10));
            const int my = static_cast<int>(std::lround(vr.height() * 0.10));
            const QRect actionSafe(vr.left() + mx, vr.top() + my,
                                   std::max(1, vr.width() - mx * 2),
                                   std::max(1, vr.height() - my * 2));
            p.setPen(QPen(QColor(251, 191, 36, 200), 1, Qt::SolidLine));
            p.drawRect(actionSafe);
            return;
        }

        float topFrac = 0.14f;
        float bottomFrac = 0.22f;
        float rightFrac = 0.16f;
        float leftFrac = 0.05f;
        QString label;

        switch (safeZone_) {
        case VerticalSafeZonePreset::InstagramReels:
            topFrac = 0.14f; bottomFrac = 0.24f; rightFrac = 0.15f; leftFrac = 0.04f;
            label = QStringLiteral("Reels");
            break;
        case VerticalSafeZonePreset::TikTok:
            topFrac = 0.12f; bottomFrac = 0.28f; rightFrac = 0.18f; leftFrac = 0.05f;
            label = QStringLiteral("TikTok");
            break;
        case VerticalSafeZonePreset::YouTubeShorts:
            topFrac = 0.13f; bottomFrac = 0.24f; rightFrac = 0.17f; leftFrac = 0.04f;
            label = QStringLiteral("Shorts");
            break;
        case VerticalSafeZonePreset::Off:
        default:
            return;
        }

        const int topH = static_cast<int>(std::lround(vr.height() * topFrac));
        const int botH = static_cast<int>(std::lround(vr.height() * bottomFrac));
        const int rightW = static_cast<int>(std::lround(vr.width() * rightFrac));
        const int leftW = static_cast<int>(std::lround(vr.width() * leftFrac));

        const QColor danger(239, 68, 68, 76);
        const QRect topRect(vr.left(), vr.top(), vr.width(), topH);
        const QRect botRect(vr.left(), vr.bottom() - botH + 1, vr.width(), botH);
        const QRect rightRect(vr.right() - rightW + 1, vr.top() + topH, rightW, std::max(0, vr.height() - topH - botH));
        const QRect leftRect(vr.left(), vr.top() + topH, leftW, std::max(0, vr.height() - topH - botH));

        p.fillRect(topRect, danger);
        p.fillRect(botRect, danger);
        p.fillRect(rightRect, danger);
        p.fillRect(leftRect, danger);

        const QRect safeRect(vr.left() + leftW, vr.top() + topH,
                             std::max(1, vr.width() - leftW - rightW),
                             std::max(1, vr.height() - topH - botH));
        p.setPen(QPen(QColor(251, 191, 36, 225), 1, Qt::DashLine));
        p.setBrush(Qt::NoBrush);
        p.drawRect(safeRect);

        QFont f = p.font();
        f.setPointSize(8);
        f.setBold(true);
        p.setFont(f);
        p.setPen(QColor(251, 191, 36, 240));
        p.drawText(safeRect.adjusted(4, 2, -4, -2), Qt::AlignTop | Qt::AlignLeft, label);

        // Danger-zone labels
        QFont zf = p.font();
        zf.setPointSize(7);
        zf.setBold(true);
        p.setFont(zf);
        p.setPen(QColor(254, 226, 226, 225));
        if (topRect.height() >= 14) {
            p.drawText(topRect, Qt::AlignCenter, i18n::tr("Vertical.SafeZone.TopZone"));
        }
        if (botRect.height() >= 16) {
            p.drawText(botRect, Qt::AlignCenter, i18n::tr("Vertical.SafeZone.CaptionZone"));
        }
        if (rightRect.width() >= 14 && rightRect.height() >= 48) {
            p.save();
            const QPoint rc = rightRect.center();
            p.translate(rc);
            p.rotate(-90.0);
            const QRect rotRect(-rightRect.height() / 2, -rightRect.width() / 2,
                                rightRect.height(), rightRect.width());
            p.drawText(rotRect, Qt::AlignCenter, i18n::tr("Vertical.SafeZone.ButtonsZone"));
            p.restore();
        }
    }

    QPointer<VerticalProgramManager> manager_;
    QImage frame_;
    VerticalSafeZonePreset safeZone_ = VerticalSafeZonePreset::Off;
    bool compactMenuEnabled_ = false;
    QPushButton *compactMenuBtn_ = nullptr;
    bool tallyRecActive_ = false;
    QString tallyRecText_;
    int tallyVerticalLiveCount_ = 0;
    bool editMode_ = false;
    VerticalEditTargetKind selectedTarget_ = VerticalEditTargetKind::None;
    bool dragging_ = false;
    HitHandle activeHandle_ = HitHandle::None;
    QPointF dragStartCanvasPt_;
    QRectF dragStartCanvasRect_;
    float dragStartScale_ = 1.0f;
    float dragStartBaseScale_ = 1.0f;
    float dragStartSrcW_ = 1920.0f;
    float dragStartSrcH_ = 1080.0f;
    float dragStartCropL_ = 0.0f;
    float dragStartCropR_ = 0.0f;
    float dragStartCropT_ = 0.0f;
    float dragStartCropB_ = 0.0f;
    bool snapActiveX_ = false;
    bool snapActiveY_ = false;
    double snapCanvasX_ = 0.0;
    double snapCanvasY_ = 0.0;
    QString hudText_;
    bool showHud_ = false;
    QTimer *hudTimer_ = nullptr;
};

VerticalProgramDock::VerticalProgramDock(VerticalProgramManager *manager, QWidget *parent)
    : QWidget(parent),
      manager_(manager)
{
    setObjectName(QStringLiteral("VerticalProgramDock"));
    setMinimumSize(170, 260);
    loadUiState();
    setupUi();
    applyStyle();
    ThemeStyle::connectThemeChanged(this, [this]() { applyStyle(); });

    if (manager_) {
        connect(manager_, &VerticalProgramManager::configChanged,
                this, &VerticalProgramDock::syncUiFromManager);
        connect(manager_, &VerticalProgramManager::activeSourceChanged,
                this, &VerticalProgramDock::syncUiFromManager);
        connect(manager_, &VerticalProgramManager::dskStateChanged,
                this, &VerticalProgramDock::syncDskIndicators);
        connect(manager_, &VerticalProgramManager::previewFrameAvailable,
                this, &VerticalProgramDock::onPreviewFrameAvailable);
        connect(manager_, &VerticalProgramManager::recordingStateChanged,
                this, &VerticalProgramDock::syncOutputBar);
        connect(manager_, &VerticalProgramManager::recordingStatsUpdated,
                this, &VerticalProgramDock::syncOutputBar);
    }

    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, [this]() {
            syncUiFromManager();
            syncOutputBar();
        });
    }

    updateLayoutVisibility();
    syncUiFromManager();
    syncDskIndicators();
    syncOutputBar();
}

VerticalProgramDock::~VerticalProgramDock()
{
    if (dockController_) {
        dockController_->prepareForShutdown();
    }
    if (settingsDialog_) {
        settingsDialog_->close();
        delete settingsDialog_.data();
    }
}

void VerticalProgramDock::ensureDockFeatures()
{
    if (!dockController_) {
        dockController_ = new FloatingDockController(
            this,
            i18n::tr("Plugin.DockTitle.Vertical"),
            Qt::RightDockWidgetArea,
            this,
            QStringLiteral("vertical"));
        dockController_->setCurrentPlacement(FloatingDockController::DockPlacement::TopRight);
    } else {
        dockController_->attachToCurrentHostDock();
    }
}

void VerticalProgramDock::setMultistreamManager(MultistreamManager *manager)
{
    if (multistreamManager_ == manager) {
        return;
    }
    if (multistreamManager_) {
        disconnect(multistreamManager_, nullptr, this, nullptr);
    }
    multistreamManager_ = manager;
    if (multistreamManager_) {
        connect(multistreamManager_, &MultistreamManager::targetsChanged,
                this, &VerticalProgramDock::syncOutputBar);
        connect(multistreamManager_, &MultistreamManager::activeCountChanged,
                this, &VerticalProgramDock::syncOutputBar);
        connect(multistreamManager_, &MultistreamManager::statsUpdated,
                this, &VerticalProgramDock::syncOutputBar);
    }
    syncOutputBar();
}

void VerticalProgramDock::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyStyle();
    }
}

void VerticalProgramDock::setupUi()
{
    rootLayout_ = new QVBoxLayout(this);
    rootLayout_->setContentsMargins(3, 3, 3, 3);
    rootLayout_->setSpacing(0);

    cardShell_ = new QFrame(this);
    cardShell_->setObjectName(QStringLiteral("VerticalCardShell"));
    cardShell_->setProperty("onAir", false);
    rootLayout_->addWidget(cardShell_, 1);

    shellLayout_ = new QVBoxLayout(cardShell_);
    shellLayout_->setContentsMargins(4, 4, 4, 4);
    shellLayout_->setSpacing(4);

    // Cohesive card header (9:16 badge + title + resolution + controls toggle + unified menu)
    headerWidget_ = new QFrame(cardShell_);
    headerWidget_->setObjectName(QStringLiteral("VerticalHeaderBar"));
    headerWidget_->setProperty("onAir", false);
    headerWidget_->setFixedHeight(28);
    auto *header = new QHBoxLayout(headerWidget_);
    header->setContentsMargins(6, 2, 4, 2);
    header->setSpacing(5);

    aspectBadge_ = new QLabel(QStringLiteral("9:16"), headerWidget_);
    aspectBadge_->setObjectName(QStringLiteral("VerticalAspectBadge"));
    aspectBadge_->setProperty("onAir", false);
    aspectBadge_->setAlignment(Qt::AlignCenter);
    aspectBadge_->setFixedHeight(17);
    header->addWidget(aspectBadge_);

    titleLabel_ = new QLabel(i18n::tr("Vertical.PanelTitle"), headerWidget_);
    titleLabel_->setObjectName(QStringLiteral("VerticalHeaderTitle"));
    header->addWidget(titleLabel_);

    resBadge_ = new QLabel(QStringLiteral("1080×1920"), headerWidget_);
    resBadge_->setObjectName(QStringLiteral("VerticalResBadge"));
    header->addWidget(resBadge_);

    header->addStretch(1);

    editModeBtn_ = new QPushButton(QStringLiteral("✎"), headerWidget_);
    editModeBtn_->setObjectName(QStringLiteral("VerticalEditBtn"));
    editModeBtn_->setCheckable(true);
    editModeBtn_->setChecked(false);
    editModeBtn_->setFixedSize(22, 22);
    editModeBtn_->setCursor(Qt::PointingHandCursor);
    editModeBtn_->setToolTip(i18n::tr("Vertical.EditBtnTip"));
    connect(editModeBtn_, &QPushButton::toggled, this, &VerticalProgramDock::setEditMode);
    header->addWidget(editModeBtn_);

    toggleControlsBtn_ = new QPushButton(QStringLiteral("▸"), headerWidget_);
    toggleControlsBtn_->setObjectName(QStringLiteral("VerticalHeaderBtn"));
    toggleControlsBtn_->setFixedSize(22, 22);
    toggleControlsBtn_->setCursor(Qt::PointingHandCursor);
    toggleControlsBtn_->setToolTip(i18n::tr("Vertical.ToggleControlsTip"));
    connect(toggleControlsBtn_, &QPushButton::clicked, this, [this]() {
        controlsVisible_ = !controlsVisible_;
        if (controlsVisible_) {
            compactMode_ = false;
        }
        saveUiState();
        updateLayoutVisibility();
    });
    header->addWidget(toggleControlsBtn_);

    menuBtn_ = new QPushButton(QStringLiteral("⋮"), headerWidget_);
    menuBtn_->setObjectName(QStringLiteral("VerticalHeaderBtn"));
    menuBtn_->setFixedSize(22, 22);
    menuBtn_->setCursor(Qt::PointingHandCursor);
    menuBtn_->setToolTip(i18n::tr("Vertical.MenuBtnTip"));
    connect(menuBtn_, &QPushButton::clicked, this, [this]() {
        showPanelContextMenu(menuBtn_->mapToGlobal(QPoint(menuBtn_->width(), menuBtn_->height())));
    });
    header->addWidget(menuBtn_);

    shellLayout_->addWidget(headerWidget_);

    // Live 9:16 Preview
    previewWidget_ = new VerticalPreviewWidget(manager_.data(), cardShell_);
    connect(previewWidget_, &VerticalPreviewWidget::contextMenuRequested,
            this, &VerticalProgramDock::showPanelContextMenu);
    shellLayout_->addWidget(previewWidget_, 1);

    // Slim Output Bar (REC + Live 9:16; hidden only in Preview-Only mode)
    outputBarWidget_ = new QWidget(cardShell_);
    outputBarWidget_->setFixedHeight(26);
    auto *outLay = new QHBoxLayout(outputBarWidget_);
    outLay->setContentsMargins(0, 0, 0, 0);
    outLay->setSpacing(4);

    recBtn_ = new QPushButton(i18n::tr("Vertical.Output.Rec"), outputBarWidget_);
    recBtn_->setObjectName(QStringLiteral("VerticalRecBtn"));
    recBtn_->setCheckable(true);
    recBtn_->setFixedHeight(24);
    recBtn_->setCursor(Qt::PointingHandCursor);
    recBtn_->setToolTip(i18n::tr("Vertical.Output.RecTip"));
    recBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(recBtn_, &QPushButton::clicked, this, &VerticalProgramDock::onRecButtonClicked);
    connect(recBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint &pt) {
        showRecContextMenu(recBtn_->mapToGlobal(pt));
    });
    outLay->addWidget(recBtn_, 1);

    liveBtn_ = new QPushButton(i18n::tr("Vertical.Output.LiveIdle"), outputBarWidget_);
    liveBtn_->setObjectName(QStringLiteral("VerticalLiveBtn"));
    liveBtn_->setProperty("liveState", QStringLiteral("idle"));
    liveBtn_->setFixedHeight(24);
    liveBtn_->setCursor(Qt::PointingHandCursor);
    liveBtn_->setToolTip(i18n::tr("Vertical.Output.LiveTip"));
    liveBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(liveBtn_, &QPushButton::clicked, this, &VerticalProgramDock::multistreamRequested);
    connect(liveBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint &pt) {
        showLiveContextMenu(liveBtn_->mapToGlobal(pt));
    });
    outLay->addWidget(liveBtn_, 1);

    shellLayout_->addWidget(outputBarWidget_);

    // Controls Panel (hideable)
    ctrlFrame_ = new QFrame(cardShell_);
    ctrlFrame_->setObjectName(QStringLiteral("VerticalControlsFrame"));
    auto *ctrlLay = new QVBoxLayout(ctrlFrame_);
    ctrlLay->setContentsMargins(5, 4, 5, 4);
    ctrlLay->setSpacing(3);

    // Row 1: Source mode + Fixed input
    auto *row1 = new QHBoxLayout();
    row1->setSpacing(4);

    sourceModeCombo_ = new QComboBox(ctrlFrame_);
    sourceModeCombo_->addItem(i18n::tr("Vertical.Source.FollowPgm"),
                              static_cast<int>(VerticalSourceMode::FollowProgram));
    sourceModeCombo_->addItem(i18n::tr("Vertical.Source.FixedInput"),
                              static_cast<int>(VerticalSourceMode::FixedInput));
    connect(sourceModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_ || !manager_) {
            return;
        }
        const auto mode = static_cast<VerticalSourceMode>(sourceModeCombo_->currentData().toInt());
        manager_->setSourceMode(mode);
    });
    row1->addWidget(sourceModeCombo_, 1);

    fixedInputCombo_ = new QComboBox(ctrlFrame_);
    fixedInputCombo_->setVisible(false);
    connect(fixedInputCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_ || !manager_) {
            return;
        }
        manager_->setFixedInputName(fixedInputCombo_->currentData().toString());
    });
    row1->addWidget(fixedInputCombo_, 1);

    perInputOverrideCheck_ = new QCheckBox(i18n::tr("Vertical.PerInputShort"), ctrlFrame_);
    perInputOverrideCheck_->setToolTip(i18n::tr("Vertical.PerInputShortTip"));
    connect(perInputOverrideCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (syncing_ || !manager_) {
            return;
        }
        if (checked && !manager_->hasProVerticalCapabilities()) {
            const QSignalBlocker b(perInputOverrideCheck_);
            perInputOverrideCheck_->setChecked(false);
            LicenseDialog::showForFeature(this, i18n::tr("License.Gate.VerticalOverrides"));
            return;
        }
        const QString sceneName = manager_->activeProgramSceneName();
        if (sceneName.isEmpty()) {
            return;
        }
        if (checked) {
            VerticalInputOverride ov = manager_->inputOverride(sceneName);
            ov.enabled = true;
            ov.framing = manager_->effectiveFramingForActiveSource(nullptr);
            manager_->setInputOverride(sceneName, ov);
        } else {
            VerticalInputOverride ov = manager_->inputOverride(sceneName);
            ov.enabled = false;
            manager_->setInputOverride(sceneName, ov);
        }
    });
    row1->addWidget(perInputOverrideCheck_, 0);
    ctrlLay->addLayout(row1);

    // Row 2: Framing mode + Zoom
    auto *row2 = new QHBoxLayout();
    row2->setSpacing(4);

    framingModeCombo_ = new QComboBox(ctrlFrame_);
    framingModeCombo_->addItem(i18n::tr("Vertical.Framing.CropFill"),
                               static_cast<int>(VerticalFramingMode::CropFill));
    framingModeCombo_->addItem(i18n::tr("Vertical.Framing.FitBlur"),
                               static_cast<int>(VerticalFramingMode::FitBlur));
    framingModeCombo_->addItem(i18n::tr("Vertical.Framing.FitSolid"),
                               static_cast<int>(VerticalFramingMode::FitSolid));
    connect(framingModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &VerticalProgramDock::applyQuickFramingFromUi);
    row2->addWidget(framingModeCombo_, 1);

    zoomSpin_ = new QDoubleSpinBox(ctrlFrame_);
    zoomSpin_->setRange(0.25, 3.0);
    zoomSpin_->setSingleStep(0.05);
    zoomSpin_->setDecimals(2);
    zoomSpin_->setSuffix(QStringLiteral("x"));
    zoomSpin_->setFixedWidth(68);
    zoomSpin_->setToolTip(i18n::tr("Vertical.ZoomTip"));
    connect(zoomSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &VerticalProgramDock::applyQuickFramingFromUi);
    row2->addWidget(zoomSpin_, 0);
    ctrlLay->addLayout(row2);

    // Row 3: Pan X slider
    auto *row3 = new QHBoxLayout();
    row3->setSpacing(4);

    auto *panLbl = new QLabel(i18n::tr("Vertical.PanX"), ctrlFrame_);
    panLbl->setObjectName(QStringLiteral("MutedLabel"));
    row3->addWidget(panLbl);

    panXSlider_ = new QSlider(Qt::Horizontal, ctrlFrame_);
    panXSlider_->setRange(-100, 100);
    panXSlider_->setValue(0);
    panXSlider_->setToolTip(i18n::tr("Vertical.PanXTip"));
    connect(panXSlider_, &QSlider::valueChanged, this, [this]() {
        if (panXValueLabel_) {
            panXValueLabel_->setText(QStringLiteral("%1%").arg(panXSlider_->value()));
        }
        applyQuickFramingFromUi();
    });
    row3->addWidget(panXSlider_, 1);

    panXValueLabel_ = new QLabel(QStringLiteral("0%"), ctrlFrame_);
    panXValueLabel_->setObjectName(QStringLiteral("MutedLabel"));
    panXValueLabel_->setFixedWidth(34);
    panXValueLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    row3->addWidget(panXValueLabel_);

    panXResetBtn_ = new QPushButton(QStringLiteral("0"), ctrlFrame_);
    panXResetBtn_->setObjectName(QStringLiteral("VerticalHeaderBtn"));
    panXResetBtn_->setFixedSize(20, 20);
    panXResetBtn_->setCursor(Qt::PointingHandCursor);
    panXResetBtn_->setToolTip(i18n::tr("Vertical.PanResetTip"));
    connect(panXResetBtn_, &QPushButton::clicked, this, [this]() {
        if (!manager_) {
            return;
        }
        bool usingOv = false;
        VerticalFramingConfig f = manager_->effectiveFramingForActiveSource(&usingOv);
        f.panX = 0.0f;
        f.freePosition = false;
        manager_->setActiveFramingQuick(f, usingOv);
    });
    row3->addWidget(panXResetBtn_);
    ctrlLay->addLayout(row3);

    // Row 4: Independent Overlay toggle + Safe Zone preset
    auto *row4 = new QHBoxLayout();
    row4->setSpacing(4);

    overlayToggleBtn_ = new QPushButton(i18n::tr("Vertical.OverlayBtn"), ctrlFrame_);
    overlayToggleBtn_->setObjectName(QStringLiteral("VerticalOverlayBtn"));
    overlayToggleBtn_->setCheckable(true);
    overlayToggleBtn_->setFixedHeight(22);
    overlayToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(overlayToggleBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (syncing_ || !manager_) {
            return;
        }
        if (checked && !manager_->hasProVerticalCapabilities()) {
            const QSignalBlocker b(overlayToggleBtn_);
            overlayToggleBtn_->setChecked(false);
            LicenseDialog::showForFeature(this, i18n::tr("License.Gate.VerticalOverlay"));
            return;
        }
        manager_->setIndependentOverlayActive(checked);
    });
    row4->addWidget(overlayToggleBtn_, 1);

    safeZoneCombo_ = new QComboBox(ctrlFrame_);
    safeZoneCombo_->addItem(i18n::tr("Vertical.SafeZone.Off"),
                            static_cast<int>(VerticalSafeZonePreset::Off));
    safeZoneCombo_->addItem(i18n::tr("Vertical.SafeZone.Grid"),
                            static_cast<int>(VerticalSafeZonePreset::GridCenter));
    safeZoneCombo_->addItem(i18n::tr("Vertical.SafeZone.Reels"),
                            static_cast<int>(VerticalSafeZonePreset::InstagramReels));
    safeZoneCombo_->addItem(i18n::tr("Vertical.SafeZone.TikTok"),
                            static_cast<int>(VerticalSafeZonePreset::TikTok));
    safeZoneCombo_->addItem(i18n::tr("Vertical.SafeZone.Shorts"),
                            static_cast<int>(VerticalSafeZonePreset::YouTubeShorts));
    safeZoneCombo_->setToolTip(i18n::tr("Vertical.SafeZoneTip"));
    connect(safeZoneCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_ || !manager_) {
            return;
        }
        const auto preset = static_cast<VerticalSafeZonePreset>(safeZoneCombo_->currentData().toInt());
        manager_->setSafeZone(preset);
    });
    row4->addWidget(safeZoneCombo_, 1);
    ctrlLay->addLayout(row4);

    // Row 5: Synced Vertical DSK pills
    auto *row5 = new QHBoxLayout();
    row5->setSpacing(3);
    auto *dskLbl = new QLabel(QStringLiteral("DSK:"), ctrlFrame_);
    dskLbl->setObjectName(QStringLiteral("MutedLabel"));
    row5->addWidget(dskLbl);
    for (int i = 0; i < 4; ++i) {
        auto *badge = new QLabel(QStringLiteral("%1").arg(i + 1), ctrlFrame_);
        badge->setObjectName(QStringLiteral("VerticalDskBadge"));
        badge->setProperty("state", QStringLiteral("off"));
        badge->setAlignment(Qt::AlignCenter);
        badge->setFixedSize(20, 18);
        dskBadges_[static_cast<size_t>(i)] = badge;
        row5->addWidget(badge);
    }
    row5->addStretch(1);
    ctrlLay->addLayout(row5);

    shellLayout_->addWidget(ctrlFrame_);
}

void VerticalProgramDock::loadUiState()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    controlsVisible_ = settings.value(QString::fromLatin1(kControlsVisibleKey), false).toBool();
    compactMode_ = settings.value(QString::fromLatin1(kCompactModeKey), false).toBool();
}

void VerticalProgramDock::saveUiState() const
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kControlsVisibleKey), controlsVisible_);
    settings.setValue(QString::fromLatin1(kCompactModeKey), compactMode_);
}

void VerticalProgramDock::updateLayoutVisibility()
{
    const int margin = compactMode_ ? 3 : 4;
    if (shellLayout_) {
        shellLayout_->setContentsMargins(margin, margin, margin, margin);
    }
    if (headerWidget_) {
        headerWidget_->setVisible(!compactMode_);
    }
    if (outputBarWidget_) {
        outputBarWidget_->setVisible(!compactMode_);
    }
    if (ctrlFrame_) {
        ctrlFrame_->setVisible(!compactMode_ && controlsVisible_);
    }
    if (toggleControlsBtn_) {
        toggleControlsBtn_->setText(controlsVisible_ ? QStringLiteral("▾") : QStringLiteral("▸"));
    }
    if (previewWidget_) {
        previewWidget_->setCompactMenuHintEnabled(compactMode_);
    }
}

void VerticalProgramDock::setEditMode(bool enabled)
{
    if (editMode_ == enabled) {
        return;
    }
    editMode_ = enabled;
    if (editModeBtn_) {
        const QSignalBlocker b(editModeBtn_);
        editModeBtn_->setChecked(enabled);
    }
    if (previewWidget_) {
        previewWidget_->setEditMode(enabled);
    }
}

void VerticalProgramDock::showPanelContextMenu(const QPoint &globalPos)
{
    QMenu menu(this);

    QAction *editAct = menu.addAction(i18n::tr("Vertical.Menu.EditMode"));
    editAct->setCheckable(true);
    editAct->setChecked(editMode_);
    connect(editAct, &QAction::triggered, this, &VerticalProgramDock::setEditMode);

    if (manager_) {
        const VerticalEditTargetKind sel = previewWidget_ ? previewWidget_->selectedTarget() : VerticalEditTargetKind::None;
        const VerticalEditTargetKind resetKind = (editMode_ && sel != VerticalEditTargetKind::None)
            ? sel
            : VerticalEditTargetKind::Main;
        QAction *resetTargetAct = menu.addAction(
            i18n::trFmt("Vertical.Menu.ResetTarget", targetDisplayName(resetKind)));
        connect(resetTargetAct, &QAction::triggered, this, [this, resetKind]() {
            if (!manager_) {
                return;
            }
            if (resetKind == VerticalEditTargetKind::Main) {
                bool usingOv = false;
                manager_->effectiveFramingForActiveSource(&usingOv);
                manager_->resetMainTransform(usingOv);
            } else if (resetKind == VerticalEditTargetKind::Overlay) {
                manager_->resetIndependentOverlayTransform();
            } else {
                const int slot = static_cast<int>(resetKind) - static_cast<int>(VerticalEditTargetKind::Dsk1);
                manager_->resetDskTransform(slot);
            }
            if (previewWidget_) {
                previewWidget_->showHud(i18n::tr("Vertical.Hud.TransformReset"));
            }
        });
    }

    menu.addSeparator();

    QAction *showCtrlAct = menu.addAction(i18n::tr("Vertical.Menu.ShowControls"));
    showCtrlAct->setCheckable(true);
    showCtrlAct->setChecked(controlsVisible_ && !compactMode_);
    connect(showCtrlAct, &QAction::triggered, this, [this](bool checked) {
        controlsVisible_ = checked;
        if (checked) {
            compactMode_ = false;
        }
        saveUiState();
        updateLayoutVisibility();
    });

    QAction *compactAct = menu.addAction(i18n::tr("Vertical.Menu.CompactMode"));
    compactAct->setCheckable(true);
    compactAct->setChecked(compactMode_);
    connect(compactAct, &QAction::triggered, this, [this](bool checked) {
        compactMode_ = checked;
        saveUiState();
        updateLayoutVisibility();
    });

    menu.addSeparator();

    if (manager_) {
        const VerticalProgramConfig cfg = manager_->config();
        bool usingOv = false;
        const VerticalFramingConfig curFraming = manager_->effectiveFramingForActiveSource(&usingOv);

        QMenu *framingMenu = menu.addMenu(i18n::tr("Vertical.Menu.Framing"));
        auto addFramingAct = [&](const QString &text, VerticalFramingMode mode) {
            QAction *a = framingMenu->addAction(text);
            a->setCheckable(true);
            a->setChecked(curFraming.mode == mode);
            connect(a, &QAction::triggered, this, [this, mode, usingOv]() {
                if (!manager_) {
                    return;
                }
                VerticalFramingConfig next = manager_->effectiveFramingForActiveSource(nullptr);
                next.mode = mode;
                manager_->setActiveFramingQuick(next, usingOv);
            });
        };
        addFramingAct(i18n::tr("Vertical.Framing.CropFill"), VerticalFramingMode::CropFill);
        addFramingAct(i18n::tr("Vertical.Framing.FitBlur"), VerticalFramingMode::FitBlur);
        addFramingAct(i18n::tr("Vertical.Framing.FitSolid"), VerticalFramingMode::FitSolid);
        framingMenu->addSeparator();
        QAction *resetPanAct = framingMenu->addAction(i18n::tr("Vertical.Menu.ResetPan"));
        connect(resetPanAct, &QAction::triggered, this, [this, usingOv]() {
            if (!manager_) {
                return;
            }
            VerticalFramingConfig next = manager_->effectiveFramingForActiveSource(nullptr);
            next.panX = 0.0f;
            next.panY = 0.0f;
            next.freePosition = false;
            manager_->setActiveFramingQuick(next, usingOv);
        });

        QMenu *guidesMenu = menu.addMenu(i18n::tr("Vertical.Menu.SafeZones"));
        auto addGuideAct = [&](const QString &text, VerticalSafeZonePreset preset) {
            QAction *a = guidesMenu->addAction(text);
            a->setCheckable(true);
            a->setChecked(cfg.safeZone == preset);
            connect(a, &QAction::triggered, this, [this, preset]() {
                if (manager_) {
                    manager_->setSafeZone(preset);
                }
            });
        };
        addGuideAct(i18n::tr("Vertical.SafeZone.Off"), VerticalSafeZonePreset::Off);
        addGuideAct(i18n::tr("Vertical.SafeZone.Grid"), VerticalSafeZonePreset::GridCenter);
        addGuideAct(i18n::tr("Vertical.SafeZone.Reels"), VerticalSafeZonePreset::InstagramReels);
        addGuideAct(i18n::tr("Vertical.SafeZone.TikTok"), VerticalSafeZonePreset::TikTok);
        addGuideAct(i18n::tr("Vertical.SafeZone.Shorts"), VerticalSafeZonePreset::YouTubeShorts);

        const bool hasOv = !cfg.independentOverlaySceneName.isEmpty();
        QAction *ovAct = menu.addAction(i18n::tr("Vertical.OverlayBtn"));
        ovAct->setCheckable(true);
        ovAct->setEnabled(hasOv);
        ovAct->setChecked(hasOv && cfg.independentOverlayActive);
        connect(ovAct, &QAction::triggered, this, [this](bool checked) {
            if (manager_) {
                manager_->setIndependentOverlayActive(checked);
            }
        });

        menu.addSeparator();
    }

    if (manager_) {
        const bool recActive = manager_->isRecordingActive();
        const bool recStopping = manager_->isRecordingStopping();
        QAction *recAct = menu.addAction(recActive
            ? i18n::tr("Vertical.Output.StopRec")
            : i18n::tr("Vertical.Output.StartRec"));
        recAct->setEnabled(!recStopping);
        connect(recAct, &QAction::triggered, this, &VerticalProgramDock::onRecButtonClicked);

        QAction *openDirAct = menu.addAction(i18n::tr("Vertical.Output.OpenFolder"));
        connect(openDirAct, &QAction::triggered, this, [this]() {
            if (manager_) {
                QDesktopServices::openUrl(QUrl::fromLocalFile(manager_->resolvedRecordDirectory()));
            }
        });

        QAction *msAct = menu.addAction(i18n::tr("Vertical.Output.OpenMultistream"));
        connect(msAct, &QAction::triggered, this, &VerticalProgramDock::multistreamRequested);

        menu.addSeparator();
    }

    QAction *settingsAct = menu.addAction(i18n::tr("Vertical.Menu.Settings"));
    connect(settingsAct, &QAction::triggered, this, &VerticalProgramDock::openSettingsDialog);

    QMenu *moveMenu = menu.addMenu(i18n::tr("Vertical.Menu.MoveUndock"));
    ensureDockFeatures();
    if (dockController_) {
        dockController_->populatePlacementMenu(moveMenu);
    }

    QAction *hideAct = menu.addAction(i18n::tr("Vertical.Menu.HidePanel"));
    connect(hideAct, &QAction::triggered, this, &VerticalProgramDock::hideRequested);

    menu.exec(globalPos);
}

void VerticalProgramDock::applyStyle()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);

    QString qss;
    qss.reserve(3000);
    qss += QStringLiteral(
        "QWidget#VerticalProgramDock { background-color: %1; }"
        "QFrame#VerticalCardShell {"
        "  background-color: %15; border: 2px solid %16; border-radius: 7px;"
        "}"
        "QFrame#VerticalCardShell[onAir=\"true\"] {"
        "  background-color: %17; border-color: %18;"
        "}"
        "QFrame#VerticalHeaderBar {"
        "  background: %19; border-bottom: 1px solid %16; border-radius: 4px;"
        "}"
        "QFrame#VerticalHeaderBar[onAir=\"true\"] {"
        "  background: %20; border-bottom-color: %18;"
        "}"
        "QLabel#VerticalAspectBadge {"
        "  background-color: %21; color: %22; font-size: 9px; font-weight: 800;"
        "  border-radius: 3px; padding: 0px 5px;"
        "}"
        "QLabel#VerticalAspectBadge[onAir=\"true\"] {"
        "  background-color: %23; color: %24;"
        "}"
        "QLabel#VerticalHeaderTitle { color: %25; font-size: 11px; font-weight: 800; background: transparent; }"
        "QLabel#VerticalResBadge {"
        "  background-color: %3; color: %4; border: 1px solid %5;"
        "  border-radius: 4px; font-size: 9px; font-weight: 600; padding: 1px 5px;"
        "}"
        "QLabel#MutedLabel { color: %6; font-size: 10px; background: transparent; }"
        "QFrame#VerticalControlsFrame {"
        "  background-color: %7; border: 1px solid %9; border-radius: 6px;"
        "}"
        "QFrame#VerticalControlsFrame QComboBox, QFrame#VerticalControlsFrame QDoubleSpinBox {"
        "  border-radius: 4px;"
        "}"
        "QFrame#VerticalControlsFrame QSlider::groove:horizontal { height: 4px; background: %26; border-radius: 2px; }"
        "QFrame#VerticalControlsFrame QSlider::sub-page:horizontal { background: %16; border-radius: 2px; }"
        "QFrame#VerticalControlsFrame QSlider::handle:horizontal {"
        "  background: %27; border: 1px solid %28; width: 10px; height: 10px; margin: -3px 0; border-radius: 5px;"
        "}"
        "QPushButton#VerticalHeaderBtn {"
        "  background-color: %8; color: %2; border: 1px solid %9;"
        "  border-radius: 4px; font-size: 10px; font-weight: 600; padding: 1px 5px;"
        "}"
        "QPushButton#VerticalHeaderBtn:hover { background-color: %10; border-color: %16; }"
        "QPushButton#VerticalEditBtn {"
        "  background-color: %8; color: %2; border: 1px solid %9;"
        "  border-radius: 4px; font-size: 11px; font-weight: bold; padding: 0px;"
        "}"
        "QPushButton#VerticalEditBtn:hover { background-color: %10; border-color: %16; }"
        "QPushButton#VerticalEditBtn:checked {"
        "  background-color: #d97706; color: #0f172a; border-color: #f59e0b;"
        "}"
        "QPushButton#VerticalOverlayBtn {"
        "  background-color: %8; color: %2; border: 1px solid %9;"
        "  border-radius: 4px; font-size: 10px; font-weight: 600; padding: 1px 6px;"
        "}"
        "QPushButton#VerticalOverlayBtn:checked {"
        "  background-color: %11; color: %12; border-color: %13;"
        "}"
        "QPushButton#VerticalOverlayBtn:disabled { color: %14; }"
    ).arg(t.bgWindow, t.textPrimary, info.bg, info.fg, info.border, t.textMuted,
          t.bgSurface, t.bgButton, t.borderDefault)
     .arg(t.bgButtonHover, t.dskOnAirBg, t.onAirFg, t.dskOnAirBorder, t.textDisabled,
          t.verticalTintBg, t.verticalBorder, t.pgmTintBg, t.pgmBorder)
     .arg(t.verticalHeaderBg, t.pgmHeaderBg, t.verticalBadgeBg, t.verticalBadgeFg,
          t.pgmBadgeBg, t.pgmBadgeFg, t.verticalLabelFg, t.sliderGroove, t.sliderHandle)
     .arg(t.sliderHandleBorder);

    qss += QStringLiteral(
        "QPushButton#VerticalRecBtn {"
        "  background-color: %9; color: %10; border: 1px solid %11;"
        "  border-radius: 5px; font-size: 10px; font-weight: 700; padding: 1px 6px;"
        "}"
        "QPushButton#VerticalRecBtn:hover:enabled { background-color: %12; border-color: %14; }"
        "QPushButton#VerticalRecBtn:checked {"
        "  background-color: %13; color: %8; border-color: %14;"
        "}"
        "QPushButton#VerticalRecBtn:disabled { color: %15; }"
        "QPushButton#VerticalLiveBtn {"
        "  background-color: %9; color: %10; border: 1px solid %11;"
        "  border-radius: 5px; font-size: 10px; font-weight: 700; padding: 1px 6px;"
        "}"
        "QPushButton#VerticalLiveBtn:hover:enabled { background-color: %12; border-color: %18; }"
        "QPushButton#VerticalLiveBtn[liveState=\"live\"] {"
        "  background-color: %16; color: %8; border-color: %17;"
        "}"
        "QLabel#VerticalDskBadge {"
        "  border-radius: 4px; font-size: 10px; font-weight: bold;"
        "  border: 1px solid %1; background-color: %2; color: %3;"
        "}"
        "QLabel#VerticalDskBadge[state=\"configured\"] {"
        "  border-color: %4; color: %5;"
        "}"
        "QLabel#VerticalDskBadge[state=\"onair\"] {"
        "  background-color: %6; border-color: %7; color: %8;"
        "}"
    ).arg(t.borderSubtle, t.bgInput, t.textDisabled,
          t.dskOccupiedBorder, t.dskOccupiedFg,
          t.dskOnAirBg, t.dskOnAirBorder, t.onAirFg,
          t.bgButton)
     .arg(t.textPrimary, t.borderDefault, t.bgButtonHover,
          t.recBg, t.recBorder, t.textDisabled,
          t.liveBg, t.liveBorder, t.verticalBorder);

    setStyleSheet(qss);
}

void VerticalProgramDock::refreshInputCombo()
{
    if (!fixedInputCombo_ || !manager_) {
        return;
    }
    const QSignalBlocker blocker(fixedInputCombo_);
    const QString cur = manager_->config().fixedInputName;
    fixedInputCombo_->clear();
    const QStringList scenes = manager_->availableSceneNames();
    for (const QString &name : scenes) {
        fixedInputCombo_->addItem(name, name);
    }
    if (!cur.isEmpty() && !scenes.contains(cur)) {
        fixedInputCombo_->addItem(cur, cur);
    }
    const int idx = fixedInputCombo_->findData(cur);
    if (idx >= 0) {
        fixedInputCombo_->setCurrentIndex(idx);
    }
}

void VerticalProgramDock::syncUiFromManager()
{
    if (!manager_) {
        return;
    }
    syncing_ = true;

    const VerticalProgramConfig cfg = manager_->config();
    if (resBadge_) {
        resBadge_->setText(QStringLiteral("%1×%2").arg(cfg.width).arg(cfg.height));
    }

    if (sourceModeCombo_) {
        const int idx = sourceModeCombo_->findData(static_cast<int>(cfg.sourceMode));
        if (idx >= 0) {
            sourceModeCombo_->setCurrentIndex(idx);
        }
    }
    if (fixedInputCombo_) {
        refreshInputCombo();
        fixedInputCombo_->setVisible(cfg.sourceMode == VerticalSourceMode::FixedInput);
    }

    const bool proVertical = manager_->hasProVerticalCapabilities();
    bool usingOv = false;
    const VerticalFramingConfig f = manager_->effectiveFramingForActiveSource(&usingOv);
    if (perInputOverrideCheck_) {
        const QString activeScene = manager_->activeProgramSceneName();
        perInputOverrideCheck_->setEnabled(!activeScene.isEmpty());
        perInputOverrideCheck_->setChecked(proVertical && usingOv);
        perInputOverrideCheck_->setToolTip(proVertical
            ? i18n::tr("Vertical.PerInputShortTip")
            : i18n::tr("License.Gate.VerticalOverrides"));
    }
    if (framingModeCombo_) {
        const int idx = framingModeCombo_->findData(static_cast<int>(f.mode));
        if (idx >= 0) {
            framingModeCombo_->setCurrentIndex(idx);
        }
    }
    if (panXSlider_) {
        panXSlider_->setValue(static_cast<int>(std::lround(f.panX)));
    }
    if (panXValueLabel_) {
        panXValueLabel_->setText(QStringLiteral("%1%").arg(static_cast<int>(std::lround(f.panX))));
    }
    if (zoomSpin_) {
        zoomSpin_->setValue(static_cast<double>(f.zoom));
    }

    if (overlayToggleBtn_) {
        const bool hasOv = !cfg.independentOverlaySceneName.isEmpty();
        overlayToggleBtn_->setEnabled(!proVertical || hasOv);
        overlayToggleBtn_->setChecked(proVertical && hasOv && cfg.independentOverlayActive);
        if (!proVertical) {
            overlayToggleBtn_->setToolTip(i18n::tr("License.Gate.VerticalOverlay"));
        } else {
            overlayToggleBtn_->setToolTip(hasOv
                ? i18n::trFmt("Vertical.OverlayActiveTip", cfg.independentOverlaySceneName)
                : i18n::tr("Vertical.OverlayUnconfiguredTip"));
        }
    }

    if (safeZoneCombo_) {
        const int idx = safeZoneCombo_->findData(static_cast<int>(cfg.safeZone));
        if (idx >= 0) {
            safeZoneCombo_->setCurrentIndex(idx);
        }
    }
    if (previewWidget_) {
        previewWidget_->setSafeZone(cfg.safeZone);
    }

    syncing_ = false;
    syncDskIndicators();
}

void VerticalProgramDock::syncDskIndicators()
{
    if (!manager_) {
        return;
    }
    const bool proVertical = manager_->hasProVerticalCapabilities();
    for (int i = 0; i < 4; ++i) {
        QLabel *badge = dskBadges_[static_cast<size_t>(i)];
        if (!badge) {
            continue;
        }
        if (i >= 2 && !proVertical) {
            if (badge->property("state").toString() != QLatin1String("off")) {
                badge->setProperty("state", QStringLiteral("off"));
                ThemeStyle::repolish(badge);
            }
            badge->setToolTip(i18n::tr("License.Gate.VerticalDsk34"));
            continue;
        }
        const VerticalDskSlotConfig dcfg = manager_->dskSlotConfig(i);
        const bool active = manager_->isVerticalDskActive(i);
        QString state = QStringLiteral("off");
        if (active) {
            state = QStringLiteral("onair");
        } else if (dcfg.mode != VerticalDskMode::Disabled) {
            state = QStringLiteral("configured");
        }
        if (badge->property("state").toString() != state) {
            badge->setProperty("state", state);
            ThemeStyle::repolish(badge);
        }
        if (dcfg.mode == VerticalDskMode::MirrorHorizontal) {
            badge->setToolTip(i18n::trFmt("Vertical.DskBadgeMirrorTip", i + 1));
        } else if (dcfg.mode == VerticalDskMode::LinkedVerticalInput) {
            badge->setToolTip(i18n::trFmt("Vertical.DskBadgeLinkedTip", i + 1, dcfg.linkedSceneName));
        } else {
            badge->setToolTip(i18n::trFmt("Vertical.DskBadgeOffTip", i + 1));
        }
    }
}

void VerticalProgramDock::applyQuickFramingFromUi()
{
    if (syncing_ || !manager_) {
        return;
    }
    VerticalFramingConfig f = manager_->effectiveFramingForActiveSource(nullptr);
    if (framingModeCombo_) {
        f.mode = static_cast<VerticalFramingMode>(framingModeCombo_->currentData().toInt());
    }
    if (panXSlider_) {
        const float nextPanX = static_cast<float>(panXSlider_->value());
        if (std::abs(nextPanX - f.panX) > 0.5f) {
            f.freePosition = false;
        }
        f.panX = nextPanX;
    }
    if (zoomSpin_) {
        f.zoom = static_cast<float>(zoomSpin_->value());
    }
    const bool applyToInput = perInputOverrideCheck_ && perInputOverrideCheck_->isChecked();
    manager_->setActiveFramingQuick(f, applyToInput);
}

void VerticalProgramDock::onPreviewFrameAvailable()
{
    if (!manager_ || !previewWidget_) {
        return;
    }
    QImage frame;
    if (manager_->takeLatestPreviewFrame(frame)) {
        previewWidget_->updateFrame(frame);
    }
}

void VerticalProgramDock::openSettingsDialog()
{
    openSettingsDialogOnTab(0);
}

void VerticalProgramDock::openSettingsDialogOnTab(int tabIndex)
{
    if (!manager_) {
        return;
    }
    if (!settingsDialog_) {
        settingsDialog_ = new VerticalSettingsDialog(manager_.data(), window());
    }
    settingsDialog_->syncFromManager();
    if (tabIndex >= 0) {
        settingsDialog_->openTab(tabIndex);
    }
    settingsDialog_->show();
    settingsDialog_->raise();
    settingsDialog_->activateWindow();
}

QString VerticalProgramDock::formatElapsed(qint64 seconds)
{
    const qint64 s = std::max<qint64>(0, seconds);
    const qint64 h = s / 3600;
    const qint64 m = (s % 3600) / 60;
    const qint64 rem = s % 60;
    if (h > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(h, 2, 10, QLatin1Char('0'))
            .arg(m, 2, 10, QLatin1Char('0'))
            .arg(rem, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2")
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(rem, 2, 10, QLatin1Char('0'));
}

void VerticalProgramDock::syncOutputBar()
{
    if (!manager_) {
        return;
    }
    const VerticalRecordStats st = manager_->recordStats();
    const bool proVertical = manager_->hasProVerticalCapabilities();
    QString recText = proVertical ? i18n::tr("Vertical.Output.Rec") : i18n::tr("Vertical.Output.RecPro");
    if (st.stopping) {
        recText = QStringLiteral("...");
    } else if (st.active) {
        recText = st.paused
            ? QStringLiteral("❚❚ %1").arg(formatElapsed(st.elapsedSec))
            : QStringLiteral("REC %1").arg(formatElapsed(st.elapsedSec));
    }

    if (recBtn_) {
        const QSignalBlocker b(recBtn_);
        recBtn_->setEnabled(!st.stopping);
        recBtn_->setChecked(st.active);
        recBtn_->setText(recText);
        if (st.active && !st.filePath.isEmpty()) {
            recBtn_->setToolTip(st.filePath);
        } else if (!proVertical) {
            recBtn_->setToolTip(i18n::tr("License.Gate.VerticalRec"));
        } else if (!st.lastError.isEmpty()) {
            recBtn_->setToolTip(st.lastError);
        } else {
            recBtn_->setToolTip(i18n::tr("Vertical.Output.RecTip"));
        }
    }

    const int liveVCount = multistreamManager_ ? multistreamManager_->activeVerticalTargetCount() : 0;
    if (liveBtn_) {
        const QString nextState = (liveVCount > 0) ? QStringLiteral("live") : QStringLiteral("idle");
        liveBtn_->setText(liveVCount > 0
                              ? i18n::trFmt("Vertical.Output.LiveActiveFmt", liveVCount)
                              : i18n::tr("Vertical.Output.LiveIdle"));
        if (liveBtn_->property("liveState").toString() != nextState) {
            liveBtn_->setProperty("liveState", nextState);
            ThemeStyle::repolish(liveBtn_);
        }
    }

    const bool isOnAir = st.active || liveVCount > 0;
    auto syncOnAirProp = [isOnAir](QWidget *w) {
        if (w && w->property("onAir").toBool() != isOnAir) {
            w->setProperty("onAir", isOnAir);
            ThemeStyle::repolish(w);
        }
    };
    syncOnAirProp(cardShell_);
    syncOnAirProp(headerWidget_);
    syncOnAirProp(aspectBadge_);

    if (previewWidget_) {
        previewWidget_->setOutputTally(st.active, recText, liveVCount);
    }
}

void VerticalProgramDock::onRecButtonClicked()
{
    if (!manager_) {
        return;
    }
    if (manager_->isRecordingActive()) {
        manager_->stopRecording(false);
    } else if (!manager_->isRecordingStopping()) {
        if (!manager_->hasProVerticalCapabilities()) {
            LicenseDialog::showForFeature(this, i18n::tr("License.Gate.VerticalRec"));
            syncOutputBar();
            return;
        }
        if (!manager_->startRecording()) {
            const QString err = manager_->recordStats().lastError;
            if (!err.isEmpty()) {
                QMessageBox::warning(this, i18n::tr("Vertical.PanelTitle"), err);
            }
        }
    }
    syncOutputBar();
}

void VerticalProgramDock::showRecContextMenu(const QPoint &globalPos)
{
    if (!manager_) {
        return;
    }
    QMenu menu(this);
    const bool active = manager_->isRecordingActive();
    const bool stopping = manager_->isRecordingStopping();
    QAction *toggleAct = menu.addAction(active
        ? i18n::tr("Vertical.Output.StopRec")
        : i18n::tr("Vertical.Output.StartRec"));
    toggleAct->setEnabled(!stopping);
    connect(toggleAct, &QAction::triggered, this, &VerticalProgramDock::onRecButtonClicked);

    QAction *openDirAct = menu.addAction(i18n::tr("Vertical.Output.OpenFolder"));
    connect(openDirAct, &QAction::triggered, this, [this]() {
        if (manager_) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(manager_->resolvedRecordDirectory()));
        }
    });

    menu.addSeparator();
    QAction *recSettingsAct = menu.addAction(i18n::tr("Vertical.Output.RecSettings"));
    connect(recSettingsAct, &QAction::triggered, this, [this]() {
        openSettingsDialogOnTab(3);
    });

    menu.exec(globalPos);
}

void VerticalProgramDock::showLiveContextMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    bool addedVertical = false;
    if (multistreamManager_) {
        const int count = multistreamManager_->targetCount();
        for (int i = 0; i < count; ++i) {
            const MultistreamTargetConfig cfg = multistreamManager_->targetConfig(i);
            if (cfg.orientation != MultistreamVideoOrientation::Vertical) {
                continue;
            }
            addedVertical = true;
            const bool active = multistreamManager_->isTargetActive(i);
            QAction *act = menu.addAction(active
                ? i18n::trFmt("BottomBar.StreamMenuStopTarget", cfg.name)
                : i18n::trFmt("BottomBar.StreamMenuStartTarget", cfg.name));
            QPointer<MultistreamManager> mgr = multistreamManager_;
            connect(act, &QAction::triggered, this, [mgr, i, active]() {
                if (mgr) {
                    mgr->setTargetActive(i, !active);
                }
            });
        }
    }
    if (!addedVertical) {
        QAction *noneAct = menu.addAction(i18n::tr("Vertical.Output.NoVerticalTargets"));
        noneAct->setEnabled(false);
    }
    menu.addSeparator();
    QAction *openAct = menu.addAction(i18n::tr("Vertical.Output.OpenMultistream"));
    connect(openAct, &QAction::triggered, this, &VerticalProgramDock::multistreamRequested);
    menu.exec(globalPos);
}

#include "VerticalProgramDock.moc"
