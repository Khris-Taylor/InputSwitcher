#pragma once

#include <QImage>
#include <QWidget>
#include <obs.hpp>

#include <memory>

class QHideEvent;
class QMouseEvent;
class QPaintEvent;
class QShowEvent;

class SourcePreviewWidget : public QWidget {
    Q_OBJECT

public:
    struct RenderState;

    static void shutdownRenderHub();

    explicit SourcePreviewWidget(OBSWeakSource weakSource, QWidget *parent = nullptr);
    ~SourcePreviewWidget() override;

    void setViewportVisible(bool visible);
    bool isViewportVisible() const { return viewportVisible_; }

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;

private slots:
    void onFrameReady();

private:
    void updateEffectiveVisibility();
    void setShowingActive(bool active);

    std::shared_ptr<RenderState> state_;
    QImage displayImage_;
    bool widgetVisible_ = false;
    bool viewportVisible_ = true;
    bool showingIncremented_ = false;
};
