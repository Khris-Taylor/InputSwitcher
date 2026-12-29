#include "ui/FloatingDockController.hpp"
#include "core/I18n.hpp"
#include "core/Validation.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs-frontend-api.h>

#include <QAction>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDockWidget>
#include <QEvent>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QLayout>
#include <QMainWindow>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QResizeEvent>
#include <QScreen>
#include <QSettings>
#include <QStyle>
#include <QStyleOption>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <array>
#include <map>
#include <utility>

namespace {

namespace i18n = obs_inputswitcher::i18n;

bool isXcbPlatform()
{
    return QGuiApplication::platformName().contains(QStringLiteral("xcb"), Qt::CaseInsensitive);
}

bool isWaylandPlatform()
{
    return QGuiApplication::platformName().contains(QStringLiteral("wayland"), Qt::CaseInsensitive);
}

QRect clampFloatingGeometryToScreens(const QRect &rawRect, const QSize &minSize = QSize(200, 150))
{
    if (!rawRect.isValid() || rawRect.width() <= 0 || rawRect.height() <= 0) {
        return {};
    }

    QScreen *targetScreen = QGuiApplication::screenAt(rawRect.center());
    if (!targetScreen) {
        targetScreen = QGuiApplication::screenAt(rawRect.topLeft());
    }
    if (!targetScreen) {
        for (QScreen *scr : QGuiApplication::screens()) {
            if (scr && scr->availableGeometry().intersects(rawRect)) {
                targetScreen = scr;
                break;
            }
        }
    }
    if (!targetScreen) {
        targetScreen = QGuiApplication::primaryScreen();
    }

    const int minW = std::max(200, minSize.width());
    const int minH = std::max(150, minSize.height());

    if (!targetScreen) {
        const int w = obs_inputswitcher::safeClampInt64ToInt(rawRect.width(), minW, 7680);
        const int h = obs_inputswitcher::safeClampInt64ToInt(rawRect.height(), minH, 4320);
        const int x = obs_inputswitcher::safeClampInt64ToInt(rawRect.x(), -16384, 16384);
        const int y = obs_inputswitcher::safeClampInt64ToInt(rawRect.y(), -16384, 16384);
        return QRect(x, y, w, h);
    }

    const QRect avail = targetScreen->availableGeometry();
    const int maxW = std::max(200, avail.width());
    const int maxH = std::max(150, avail.height());
    const int effMinW = std::min(minW, maxW);
    const int effMinH = std::min(minH, maxH);

    const int w = obs_inputswitcher::safeClampInt64ToInt(rawRect.width(), effMinW, maxW);
    const int h = obs_inputswitcher::safeClampInt64ToInt(rawRect.height(), effMinH, maxH);
    const int maxX = std::max(avail.left(), avail.right() - w + 1);
    const int maxY = std::max(avail.top(), avail.bottom() - h + 1);
    const int x = obs_inputswitcher::safeClampInt64ToInt(rawRect.x(), avail.left(), maxX);
    const int y = obs_inputswitcher::safeClampInt64ToInt(rawRect.y(), avail.top(), maxY);
    return QRect(x, y, w, h);
}

QSize clampDockSizeToDesktop(const QSize &rawSize)
{
    if (!rawSize.isValid() || rawSize.width() <= 0 || rawSize.height() <= 0) {
        return {};
    }

    QRect desktopUnion;
    for (QScreen *scr : QGuiApplication::screens()) {
        if (scr) {
            desktopUnion = desktopUnion.united(scr->availableGeometry());
        }
    }

    const int maxW = desktopUnion.isValid() ? obs_inputswitcher::safeClampInt64ToInt(desktopUnion.width(), 400, 7680) : 3840;
    const int maxH = desktopUnion.isValid() ? obs_inputswitcher::safeClampInt64ToInt(desktopUnion.height(), 300, 4320) : 2160;
    const int w = obs_inputswitcher::safeClampInt64ToInt(rawSize.width(), 100, maxW);
    const int h = obs_inputswitcher::safeClampInt64ToInt(rawSize.height(), 100, maxH);
    return QSize(w, h);
}

QMainWindow *resolveMainWindow(QWidget *widget)
{
    QWidget *p = widget;
    while (p) {
        if (auto *mw = qobject_cast<QMainWindow *>(p)) {
            return mw;
        }
        p = p->parentWidget();
    }
    return nullptr;
}

Qt::DockWidgetArea areaForPlacement(FloatingDockController::DockPlacement placement)
{
    switch (placement) {
    case FloatingDockController::DockPlacement::TopLeft:
        return Qt::LeftDockWidgetArea;
    case FloatingDockController::DockPlacement::TopRight:
        return Qt::RightDockWidgetArea;
    case FloatingDockController::DockPlacement::TabbedMain:
    case FloatingDockController::DockPlacement::BottomLeft:
    case FloatingDockController::DockPlacement::BottomRight:
        return Qt::BottomDockWidgetArea;
    }
    return Qt::BottomDockWidgetArea;
}

int bottomZoneRank(FloatingDockController::DockPlacement placement)
{
    switch (placement) {
    case FloatingDockController::DockPlacement::BottomLeft:
        return 0;
    case FloatingDockController::DockPlacement::TabbedMain:
        return 1;
    case FloatingDockController::DockPlacement::BottomRight:
        return 2;
    case FloatingDockController::DockPlacement::TopLeft:
    case FloatingDockController::DockPlacement::TopRight:
        return 1;
    }
    return 1;
}

QString placementLabel(FloatingDockController::DockPlacement placement)
{
    switch (placement) {
    case FloatingDockController::DockPlacement::TabbedMain:
        return i18n::tr("Dock.Position.Tabbed");
    case FloatingDockController::DockPlacement::TopLeft:
        return i18n::tr("Dock.Position.TopLeft");
    case FloatingDockController::DockPlacement::TopRight:
        return i18n::tr("Dock.Position.TopRight");
    case FloatingDockController::DockPlacement::BottomLeft:
        return i18n::tr("Dock.Position.BottomLeft");
    case FloatingDockController::DockPlacement::BottomRight:
        return i18n::tr("Dock.Position.BottomRight");
    }
    return QString();
}

struct AreaDockItem {
    QDockWidget *dock = nullptr;
    FloatingDockController::DockPlacement placement = FloatingDockController::DockPlacement::TabbedMain;
    int tabGroupId = 0;
    int layoutOrder = 0;
    bool wasFront = false;
    QSize savedSize = {};
};

void rebuildDockArea(QMainWindow *mw,
                     Qt::DockWidgetArea area,
                     std::vector<AreaDockItem> items,
                     QDockWidget *raiseTarget)
{
    if (!mw || items.empty()) {
        return;
    }

    int prevHeight = 0;
    int savedHeight = 0;
    int savedSideW = 0;
    QDockWidget *preservedFront = nullptr;
    for (AreaDockItem &item : items) {
        if (!item.dock) {
            continue;
        }
        prevHeight = std::max(prevHeight, item.dock->height());
        if (item.savedSize.height() >= 180) {
            savedHeight = std::max(savedHeight, item.savedSize.height());
        }
        if (item.savedSize.width() >= 220) {
            savedSideW = std::max(savedSideW, item.savedSize.width());
        }
        const QPoint pos = item.dock->pos();
        item.wasFront = item.dock->isVisible() && pos.x() >= -16 && pos.y() >= -16;
        if (!preservedFront && item.wasFront) {
            preservedFront = item.dock;
        }
    }

    std::sort(items.begin(), items.end(), [area](const AreaDockItem &a, const AreaDockItem &b) {
        if (area == Qt::BottomDockWidgetArea) {
            const int ra = bottomZoneRank(a.placement);
            const int rb = bottomZoneRank(b.placement);
            if (ra != rb) {
                return ra < rb;
            }
        }
        return a.layoutOrder < b.layoutOrder;
    });

    struct DockCell {
        int groupId = 0;
        FloatingDockController::DockPlacement placement = FloatingDockController::DockPlacement::TabbedMain;
        std::vector<QDockWidget *> docks;
        QSize preferredSize = {};
    };
    std::vector<DockCell> cells;

    for (const AreaDockItem &item : items) {
        if (!item.dock) {
            continue;
        }
        auto it = std::find_if(cells.begin(), cells.end(), [&](const DockCell &cell) {
            return cell.groupId == item.tabGroupId && cell.placement == item.placement;
        });
        if (it != cells.end()) {
            it->docks.push_back(item.dock);
            if (!it->preferredSize.isValid() && item.savedSize.isValid()) {
                it->preferredSize = item.savedSize;
            }
        } else {
            cells.push_back({item.tabGroupId, item.placement, {item.dock}, item.savedSize});
        }
    }

    if (cells.empty()) {
        return;
    }

    for (const AreaDockItem &item : items) {
        if (item.dock) {
            mw->removeDockWidget(item.dock);
            item.dock->setFloating(false);
        }
    }

    const Qt::Orientation splitOrient =
        (area == Qt::BottomDockWidgetArea) ? Qt::Horizontal : Qt::Vertical;

    QList<QDockWidget *> anchors;
    anchors.reserve(static_cast<int>(cells.size()));
    for (size_t i = 0; i < cells.size(); ++i) {
        QDockWidget *anchor = cells[i].docks.front();
        if (i == 0) {
            mw->addDockWidget(area, anchor);
        } else {
            mw->splitDockWidget(anchors.back(), anchor, splitOrient);
        }
        anchors.push_back(anchor);
    }

    for (size_t i = 0; i < cells.size(); ++i) {
        QDockWidget *anchor = cells[i].docks.front();
        for (size_t j = 1; j < cells[i].docks.size(); ++j) {
            mw->tabifyDockWidget(anchor, cells[i].docks[j]);
        }
        if (cells[i].docks.size() > 1) {
            anchor->raise();
        }
    }

    for (const AreaDockItem &item : items) {
        if (item.dock) {
            item.dock->setVisible(true);
        }
    }

    if (raiseTarget) {
        raiseTarget->raise();
    } else if (preservedFront) {
        preservedFront->raise();
    }

    if (area == Qt::BottomDockWidgetArea) {
        if (anchors.size() > 1) {
            const bool allHaveWidths = std::all_of(cells.begin(), cells.end(), [](const DockCell &cell) {
                return cell.preferredSize.width() >= 200;
            });
            QList<int> widths;
            widths.reserve(anchors.size());
            if (allHaveWidths) {
                for (const DockCell &cell : cells) {
                    widths.push_back(cell.preferredSize.width());
                }
            } else {
                int totalWeight = 0;
                for (const DockCell &cell : cells) {
                    totalWeight += (cell.placement == FloatingDockController::DockPlacement::TabbedMain) ? 3 : 2;
                }
                for (const DockCell &cell : cells) {
                    const int weight = (cell.placement == FloatingDockController::DockPlacement::TabbedMain) ? 3 : 2;
                    widths.push_back(std::max(260, (mw->width() * weight) / std::max(1, totalWeight)));
                }
            }
            mw->resizeDocks(anchors, widths, Qt::Horizontal);
        }
        const int maxReasonableH = std::max(300, mw->height() - 140);
        int targetHeight = 0;
        if (savedHeight >= 180 && savedHeight <= maxReasonableH) {
            targetHeight = savedHeight;
        } else if (prevHeight >= 180) {
            targetHeight = prevHeight;
        } else {
            targetHeight = std::max(280, static_cast<int>(mw->height() * 0.54));
        }
        mw->resizeDocks({anchors.front()}, {targetHeight}, Qt::Vertical);
    } else {
        const int sideW = (savedSideW >= 220)
            ? std::clamp(savedSideW, 260, std::max(480, mw->width() / 2))
            : std::clamp(mw->width() / 4, 300, 480);
        mw->resizeDocks({anchors.front()}, {sideW}, Qt::Horizontal);
        if (anchors.size() > 1) {
            const bool allHaveHeights = std::all_of(cells.begin(), cells.end(), [](const DockCell &cell) {
                return cell.preferredSize.height() >= 160;
            });
            QList<int> heights;
            heights.reserve(anchors.size());
            if (allHaveHeights) {
                for (const DockCell &cell : cells) {
                    heights.push_back(cell.preferredSize.height());
                }
            } else {
                const int eachH = std::max(220, mw->height() / (static_cast<int>(anchors.size()) * 2));
                for (qsizetype i = 0; i < anchors.size(); ++i) {
                    heights.push_back(eachH);
                }
            }
            mw->resizeDocks(anchors, heights, Qt::Vertical);
        }
    }
}

void syncMainWindowNativeDisplays(QMainWindow *mw)
{
    if (!mw) {
        return;
    }

    if (QLayout *mwLayout = mw->layout()) {
        mwLayout->activate();
    }

    QWidget *cw = mw->centralWidget();
    if (!cw) {
        mw->update();
        return;
    }

    if (QLayout *cwLayout = cw->layout()) {
        cwLayout->activate();
    }
    const QList<QLayout *> childLayouts = cw->findChildren<QLayout *>(QString(), Qt::FindDirectChildrenOnly);
    for (QLayout *lay : childLayouts) {
        if (lay) {
            lay->activate();
        }
    }

    const bool onXcb = isXcbPlatform();
    const QList<QWidget *> widgets = cw->findChildren<QWidget *>();
    for (QWidget *w : widgets) {
        if (!w || !w->isVisible()) {
            continue;
        }
        QWindow *win = w->windowHandle();
        if (!win) {
            continue;
        }
        QWidget *refParent = w->parentWidget() ? w->parentWidget()->nativeParentWidget() : mw;
        if (!refParent) {
            refParent = mw;
        }
        if (w == refParent) {
            continue;
        }
        const QPoint relPos = w->mapTo(refParent, QPoint(0, 0));
        const QRect targetGeom(relPos, w->size());
        if (onXcb) {
            // In X11 (xcb + EGL/X11), unmapping/remapping a child native QWindow on geometry changes
            // forces Xorg to discard stale subwindow pixels and emit Expose on the vacated area.
            if (win->geometry() != targetGeom) {
                win->setVisible(false);
                win->setGeometry(targetGeom);
                win->setVisible(true);
            }
            QResizeEvent resizeEv(targetGeom.size(), targetGeom.size());
            QCoreApplication::sendEvent(w, &resizeEv);
            w->update();
            win->requestUpdate();
        } else {
            win->setGeometry(targetGeom);
        }
    }

    QCoreApplication::postEvent(cw, new QEvent(QEvent::LayoutRequest));
    cw->update();
    mw->update();

    if (onXcb) {
        cw->repaint();
        mw->repaint();
        const QList<QDockWidget *> docks = mw->findChildren<QDockWidget *>();
        for (QDockWidget *dock : docks) {
            if (dock && dock->isVisible()) {
                dock->repaint();
            }
        }
    }
}

class FloatingPanelWindow : public QWidget {
public:
    explicit FloatingPanelWindow(const QString &title)
        : QWidget(nullptr,
                  Qt::Window |
                      Qt::WindowTitleHint |
                      Qt::WindowSystemMenuHint |
                      Qt::WindowMinMaxButtonsHint |
                      Qt::WindowCloseButtonHint)
    {
        setObjectName(QStringLiteral("InputSwitcherFloatingWindow"));
        setWindowTitle(title);
        ThemeStyle::applyAppIcon(this);
        setAttribute(Qt::WA_DeleteOnClose, false);
        setAttribute(Qt::WA_Hover, true);
        setMouseTracking(true);

        resizeBorder_ = isWaylandPlatform() ? 6 : 4;
        topResizeBorder_ = isWaylandPlatform() ? 4 : 3;

        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(resizeBorder_, topResizeBorder_, resizeBorder_, resizeBorder_);
        layout->setSpacing(0);

        tabWidget_ = new QTabWidget(this);
        tabWidget_->setObjectName(QStringLiteral("FloatingPanelTabs"));
        tabWidget_->setMovable(true);
        tabWidget_->setTabsClosable(false);
        tabWidget_->setDocumentMode(false);
        tabWidget_->setProperty("singleTab", true);
        if (QTabBar *tb = tabWidget_->tabBar()) {
            tb->setVisible(false);
            tb->setExpanding(false);
        }
        layout->addWidget(tabWidget_, 1);

        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    int memberCount() const
    {
        int count = 0;
        for (const auto &m : members_) {
            if (m) {
                ++count;
            }
        }
        return count;
    }

    bool containsController(const FloatingDockController *ctrl) const
    {
        if (!ctrl) {
            return false;
        }
        for (const auto &m : members_) {
            if (m.data() == ctrl) {
                return true;
            }
        }
        return false;
    }

    std::vector<FloatingDockController *> liveMembers() const
    {
        std::vector<FloatingDockController *> out;
        out.reserve(members_.size());
        for (const auto &m : members_) {
            if (m) {
                out.push_back(m.data());
            }
        }
        return out;
    }

    void addPanel(FloatingDockController *ctrl, QWidget *content, bool activate = true)
    {
        if (!ctrl || !content || !tabWidget_) {
            return;
        }
        if (!containsController(ctrl)) {
            members_.emplace_back(ctrl);
        }
        int idx = tabWidget_->indexOf(content);
        if (idx < 0) {
            idx = tabWidget_->addTab(content, ctrl->panelShortName());
        } else {
            tabWidget_->setTabText(idx, ctrl->panelShortName());
        }
        content->show();
        if (activate && idx >= 0) {
            tabWidget_->setCurrentIndex(idx);
        }
        refreshTabChrome();
    }

    void removePanel(FloatingDockController *ctrl, QWidget *content)
    {
        std::erase_if(members_, [ctrl](const QPointer<FloatingDockController> &m) {
            return !m || m.data() == ctrl;
        });
        if (tabWidget_ && content) {
            const int idx = tabWidget_->indexOf(content);
            if (idx >= 0) {
                tabWidget_->removeTab(idx);
            }
        }
        refreshTabChrome();
    }

    void focusPanel(QWidget *content)
    {
        if (tabWidget_ && content) {
            const int idx = tabWidget_->indexOf(content);
            if (idx >= 0) {
                tabWidget_->setCurrentIndex(idx);
            }
        }
        show();
        raise();
        activateWindow();
    }

    void refreshTabChrome()
    {
        std::erase_if(members_, [](const QPointer<FloatingDockController> &m) {
            return !m;
        });

        const bool multi = tabWidget_ && tabWidget_->count() > 1;
        if (tabWidget_) {
            if (QTabBar *tb = tabWidget_->tabBar()) {
                tb->setVisible(multi);
            }
            const bool singleTab = !multi;
            if (tabWidget_->property("singleTab").toBool() != singleTab) {
                tabWidget_->setProperty("singleTab", singleTab);
                ThemeStyle::repolish(tabWidget_);
            }
        }

        if (members_.size() == 1) {
            setWindowTitle(members_.front()->windowTitle());
        } else if (members_.size() > 1) {
            QStringList names;
            names.reserve(static_cast<qsizetype>(members_.size()));
            for (const auto &m : members_) {
                if (m) {
                    names.push_back(m->panelShortName());
                }
            }
            setWindowTitle(QStringLiteral("IpS — %1").arg(names.join(QStringLiteral(" + "))));
        }

        QSize minContent(320, 220);
        if (tabWidget_) {
            for (int i = 0; i < tabWidget_->count(); ++i) {
                if (QWidget *w = tabWidget_->widget(i)) {
                    minContent = minContent.expandedTo(w->minimumSizeHint());
                }
            }
        }
        const int tabBarH = (multi && tabWidget_ && tabWidget_->tabBar())
            ? tabWidget_->tabBar()->sizeHint().height()
            : 0;
        const int extraW = isMaximized() || isFullScreen() ? 0 : (resizeBorder_ * 2);
        const int extraH = (isMaximized() || isFullScreen() ? 0 : (topResizeBorder_ + resizeBorder_)) + tabBarH;
        setMinimumSize(minContent.width() + extraW, minContent.height() + extraH);
    }

protected:
    bool event(QEvent *ev) override
    {
        if (ev) {
            switch (ev->type()) {
            case QEvent::HoverEnter:
            case QEvent::HoverMove:
                if (manualResizeEdges_ == Qt::Edges()) {
                    const auto *he = static_cast<QHoverEvent *>(ev);
                    updateHoverEdges(hitTestResizeEdges(he->position().toPoint()));
                }
                break;
            case QEvent::HoverLeave:
            case QEvent::Leave:
            case QEvent::WindowDeactivate:
                if (manualResizeEdges_ == Qt::Edges()) {
                    updateHoverEdges(Qt::Edges());
                }
                break;
            case QEvent::WindowStateChange:
                if (QLayout *lay = layout()) {
                    if (isMaximized() || isFullScreen()) {
                        lay->setContentsMargins(0, 0, 0, 0);
                    } else {
                        lay->setContentsMargins(resizeBorder_, topResizeBorder_, resizeBorder_, resizeBorder_);
                    }
                }
                updateHoverEdges(Qt::Edges());
                update();
                break;
            default:
                break;
            }
        }
        return QWidget::event(ev);
    }

    void mousePressEvent(QMouseEvent *ev) override
    {
        if (ev && ev->button() == Qt::LeftButton) {
            const Qt::Edges edges = hitTestResizeEdges(ev->position().toPoint());
            if (edges != Qt::Edges()) {
                updateHoverEdges(edges);
                if (QWindow *wh = windowHandle(); wh && wh->startSystemResize(edges)) {
                    ev->accept();
                    return;
                }
                manualResizeEdges_ = edges;
                manualResizeStartGlobal_ = ev->globalPosition().toPoint();
                manualResizeStartGeom_ = geometry();
                ev->accept();
                return;
            }
        }
        QWidget::mousePressEvent(ev);
    }

    void mouseMoveEvent(QMouseEvent *ev) override
    {
        if (!ev) {
            return;
        }
        if (manualResizeEdges_ != Qt::Edges()) {
            const QPoint delta = ev->globalPosition().toPoint() - manualResizeStartGlobal_;
            QRect g = manualResizeStartGeom_;
            const QSize minSz = minimumSize().expandedTo(QSize(200, 150));
            if (manualResizeEdges_ & Qt::LeftEdge) {
                g.setLeft(std::min(g.right() - minSz.width() + 1, g.left() + delta.x()));
            }
            if (manualResizeEdges_ & Qt::RightEdge) {
                g.setRight(std::max(g.left() + minSz.width() - 1, g.right() + delta.x()));
            }
            if (manualResizeEdges_ & Qt::TopEdge) {
                g.setTop(std::min(g.bottom() - minSz.height() + 1, g.top() + delta.y()));
            }
            if (manualResizeEdges_ & Qt::BottomEdge) {
                g.setBottom(std::max(g.top() + minSz.height() - 1, g.bottom() + delta.y()));
            }
            setGeometry(g);
            ev->accept();
            return;
        }
        if (ev->buttons() == Qt::NoButton) {
            updateHoverEdges(hitTestResizeEdges(ev->position().toPoint()));
        }
        QWidget::mouseMoveEvent(ev);
    }

    void mouseReleaseEvent(QMouseEvent *ev) override
    {
        if (manualResizeEdges_ != Qt::Edges() && ev && ev->button() == Qt::LeftButton) {
            manualResizeEdges_ = Qt::Edges();
            updateHoverEdges(hitTestResizeEdges(ev->position().toPoint()));
            ev->accept();
            return;
        }
        QWidget::mouseReleaseEvent(ev);
    }

    void paintEvent(QPaintEvent *) override
    {
        QStyleOption opt;
        opt.initFrom(this);
        QPainter p(this);
        style()->drawPrimitive(QStyle::PE_Widget, &opt, &p, this);

        if (isMaximized() || isFullScreen()) {
            return;
        }

        // Subtle perimeter border so floating panel bounds remain crisp across dark & light themes
        p.setPen(QPen(borderColor_, 1));
        p.setBrush(Qt::NoBrush);
        p.drawRect(rect().adjusted(0, 0, -1, -1));

        // Subtle bottom-right diagonal resize grip indicator inside the border margin
        const int w = width();
        const int h = height();
        p.setPen(QPen(borderColor_, 1));
        for (int i = 0; i < 3; ++i) {
            const int offset = 3 + i * 3;
            p.drawLine(w - 2, h - 1 - offset, w - 1 - offset, h - 2);
        }

        // Crisp accent highlight along whichever edge/corner is currently hovered for resize
        if (hoveredEdges_ != Qt::Edges()) {
            p.setPen(QPen(accentColor_, 2));
            if (hoveredEdges_ & Qt::LeftEdge) {
                p.drawLine(1, 0, 1, h - 1);
            }
            if (hoveredEdges_ & Qt::RightEdge) {
                p.drawLine(w - 2, 0, w - 2, h - 1);
            }
            if (hoveredEdges_ & Qt::TopEdge) {
                p.drawLine(0, 1, w - 1, 1);
            }
            if (hoveredEdges_ & Qt::BottomEdge) {
                p.drawLine(0, h - 2, w - 1, h - 2);
            }
        }
    }

    void changeEvent(QEvent *event) override
    {
        QWidget::changeEvent(event);
        if (!applyingTheme_ && event &&
            (event->type() == QEvent::PaletteChange ||
             event->type() == QEvent::ApplicationPaletteChange ||
             event->type() == QEvent::StyleChange)) {
            applyTheme();
        }
    }

    void closeEvent(QCloseEvent *event) override
    {
        std::vector<QPointer<FloatingDockController>> snapshot;
        for (const auto &m : members_) {
            if (m && !m->isShuttingDown()) {
                snapshot.emplace_back(m);
            }
        }
        if (snapshot.empty()) {
            QWidget::closeEvent(event);
            return;
        }
        // Ao fechar a janela destacada pelo "X", re-acopla todos os painéis do grupo ao OBS
        event->ignore();
        QTimer::singleShot(0, snapshot.front().data(), [snapshot]() {
            for (const auto &ctrl : snapshot) {
                if (ctrl && !ctrl->isShuttingDown() && ctrl->isDetached()) {
                    ctrl->setDetached(false);
                }
            }
        });
    }

private:
    Qt::Edges hitTestResizeEdges(const QPoint &pos) const
    {
        if (isMaximized() || isFullScreen()) {
            return Qt::Edges();
        }
        const int w = width();
        const int h = height();
        const QRect inner(resizeBorder_, topResizeBorder_,
                          std::max(0, w - 2 * resizeBorder_),
                          std::max(0, h - topResizeBorder_ - resizeBorder_));
        if (inner.contains(pos)) {
            return Qt::Edges();
        }

        static constexpr int kCornerZone = 16;
        const bool inTopBand = (pos.y() < topResizeBorder_);
        const bool inBottomBand = (pos.y() >= h - resizeBorder_);
        const bool inLeftBand = (pos.x() < resizeBorder_);
        const bool inRightBand = (pos.x() >= w - resizeBorder_);

        Qt::Edges edges;
        if (inLeftBand || (pos.x() < kCornerZone && (inTopBand || inBottomBand))) {
            edges |= Qt::LeftEdge;
        }
        if (inRightBand || (pos.x() >= w - kCornerZone && (inTopBand || inBottomBand))) {
            edges |= Qt::RightEdge;
        }
        if (inTopBand || (pos.y() < kCornerZone && (inLeftBand || inRightBand))) {
            edges |= Qt::TopEdge;
        }
        if (inBottomBand || (pos.y() >= h - kCornerZone && (inLeftBand || inRightBand))) {
            edges |= Qt::BottomEdge;
        }
        return edges;
    }

    static Qt::CursorShape cursorForEdges(Qt::Edges edges)
    {
        if (((edges & Qt::TopEdge) && (edges & Qt::LeftEdge)) ||
            ((edges & Qt::BottomEdge) && (edges & Qt::RightEdge))) {
            return Qt::SizeFDiagCursor;
        }
        if (((edges & Qt::TopEdge) && (edges & Qt::RightEdge)) ||
            ((edges & Qt::BottomEdge) && (edges & Qt::LeftEdge))) {
            return Qt::SizeBDiagCursor;
        }
        if ((edges & Qt::LeftEdge) || (edges & Qt::RightEdge)) {
            return Qt::SizeHorCursor;
        }
        if ((edges & Qt::TopEdge) || (edges & Qt::BottomEdge)) {
            return Qt::SizeVerCursor;
        }
        return Qt::ArrowCursor;
    }

    void updateHoverEdges(Qt::Edges edges)
    {
        if (edges == hoveredEdges_) {
            return;
        }
        hoveredEdges_ = edges;
        if (edges != Qt::Edges()) {
            setCursor(cursorForEdges(edges));
        } else {
            unsetCursor();
        }
        update();
    }

    void applyTheme()
    {
        if (applyingTheme_) {
            return;
        }
        const ThemeStyle::ScopedGuard guard(applyingTheme_);
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        accentColor_ = QColor(t.accent);
        borderColor_ = QColor(t.borderStrong);
        setStyleSheet(QStringLiteral(
            "QWidget#InputSwitcherFloatingWindow { background-color: %1; color: %2; }"
            "QTabWidget#FloatingPanelTabs::pane { border: none; border-top: 1px solid %3; background: transparent; top: 0px; }"
            "QTabWidget#FloatingPanelTabs[singleTab=\"true\"]::pane { border: none; background: transparent; top: 0px; }"
            "QTabWidget#FloatingPanelTabs QTabBar::tab {"
            "  background-color: %4; color: %5; border: 1px solid %3; border-bottom: none;"
            "  border-top-left-radius: 4px; border-top-right-radius: 4px;"
            "  padding: 4px 12px; margin-right: 2px; margin-top: 2px; font-size: 11px; font-weight: 600;"
            "}"
            "QTabWidget#FloatingPanelTabs QTabBar::tab:selected {"
            "  background-color: %1; color: %2; border-color: %6; border-bottom: 1px solid %1;"
            "}"
            "QTabWidget#FloatingPanelTabs QTabBar::tab:hover:!selected {"
            "  background-color: %7; color: %2;"
            "}"
        ).arg(t.bgWindow, t.textPrimary, t.borderSubtle, t.bgButton, t.textSecondary, t.borderStrong, t.bgButtonHover));
        update();
    }

    std::vector<QPointer<FloatingDockController>> members_;
    QTabWidget *tabWidget_ = nullptr;
    int resizeBorder_ = 4;
    int topResizeBorder_ = 3;
    Qt::Edges hoveredEdges_;
    Qt::Edges manualResizeEdges_;
    QPoint manualResizeStartGlobal_;
    QRect manualResizeStartGeom_;
    QColor accentColor_;
    QColor borderColor_;
    bool applyingTheme_ = false;
};

} // namespace

std::vector<FloatingDockController *> FloatingDockController::s_controllers;
int FloatingDockController::s_nextGroupId = 2;
int FloatingDockController::s_nextFloatingGroupId = 1;
int FloatingDockController::s_nextOrder = 3;
bool FloatingDockController::s_applyingLayout = false;

FloatingDockController::FloatingDockController(QWidget *content,
                                               const QString &windowTitle,
                                               Qt::DockWidgetArea defaultArea,
                                               QObject *parent,
                                               const QString &explicitSettingsKey)
    : QObject(parent),
      content_(content),
      windowTitle_(windowTitle),
      explicitSettingsKey_(explicitSettingsKey.trimmed()),
      defaultArea_(defaultArea)
{
    const QString key = settingsKey();
    if (key == QLatin1String("switcher")) {
        layoutOrder_ = 1;
    } else if (key == QLatin1String("mixer")) {
        layoutOrder_ = 2;
    } else if (key == QLatin1String("playlist")) {
        layoutOrder_ = 3;
    } else {
        layoutOrder_ = ++s_nextOrder;
    }
    loadPlacementState();
    s_controllers.push_back(this);
}

FloatingDockController::~FloatingDockController()
{
    std::erase(s_controllers, this);
    prepareForShutdown();
}

void FloatingDockController::setSettingsKey(const QString &key)
{
    const QString clean = key.trimmed();
    if (clean == explicitSettingsKey_) {
        return;
    }
    explicitSettingsKey_ = clean;
    loadPlacementState();
}

void FloatingDockController::setPeerController(FloatingDockController *peer)
{
    peerController_ = peer;
}

void FloatingDockController::setCurrentPlacement(DockPlacement placement)
{
    currentPlacement_ = placement;
    tabGroupId_ = (placement == DockPlacement::TabbedMain) ? 1 : ++s_nextGroupId;
    layoutOrder_ = ++s_nextOrder;
}

QString FloatingDockController::panelShortName() const
{
    QString name = windowTitle_;
    static const QString prefixLong = QStringLiteral("InputSwitcher \u2014 ");
    static const QString prefixShort = QStringLiteral("IpS \u2014 ");
    if (name.startsWith(prefixLong)) {
        name = name.mid(prefixLong.size());
    } else if (name.startsWith(prefixShort)) {
        name = name.mid(prefixShort.size());
    }
    const int parenIdx = name.indexOf(QStringLiteral(" ("));
    if (parenIdx > 0) {
        name = name.left(parenIdx);
    }
    if (name.isEmpty() && content_) {
        name = content_->windowTitle();
    }
    return name;
}

QString FloatingDockController::settingsKey() const
{
    if (!explicitSettingsKey_.isEmpty()) {
        return explicitSettingsKey_;
    }
    if (windowTitle_.contains(QStringLiteral("Audio Mixer"), Qt::CaseInsensitive)) {
        return QStringLiteral("mixer");
    }
    if (windowTitle_.contains(QStringLiteral("Playlist"), Qt::CaseInsensitive)) {
        return QStringLiteral("playlist");
    }
    if (windowTitle_.contains(QStringLiteral("Switcher"), Qt::CaseInsensitive) ||
        windowTitle_.contains(QStringLiteral("InputSwitcher"), Qt::CaseInsensitive)) {
        return QStringLiteral("switcher");
    }

    QString fallback;
    const QString shortName = panelShortName().toLower();
    fallback.reserve(shortName.size());
    for (QChar ch : shortName) {
        if (ch.isLetterOrNumber()) {
            fallback.append(ch);
        } else if (ch == QLatin1Char(' ') || ch == QLatin1Char('_') || ch == QLatin1Char('-')) {
            fallback.append(QLatin1Char('_'));
        }
    }
    return fallback.isEmpty() ? QStringLiteral("panel") : fallback;
}

void FloatingDockController::loadPlacementState()
{
    QSettings settings(QStringLiteral("InputSwitcher"), QStringLiteral("InputSwitcher"));
    const QString prefix = QStringLiteral("dockLayout/%1/").arg(settingsKey());

    const int64_t rawPlacement = settings.value(prefix + QStringLiteral("placement"),
                                                static_cast<int>(DockPlacement::TabbedMain)).toLongLong();
    currentPlacement_ = obs_inputswitcher::safeEnumFromInt(
        rawPlacement,
        DockPlacement::TabbedMain,
        DockPlacement::BottomRight,
        DockPlacement::TabbedMain);

    tabGroupId_ = obs_inputswitcher::safeClampInt64ToInt(
        settings.value(prefix + QStringLiteral("tabGroupId"), tabGroupId_).toLongLong(),
        1,
        100000);
    floatingGroupId_ = obs_inputswitcher::safeClampInt64ToInt(
        settings.value(prefix + QStringLiteral("floatingGroupId"), 0).toLongLong(),
        0,
        100000);
    layoutOrder_ = obs_inputswitcher::safeClampInt64ToInt(
        settings.value(prefix + QStringLiteral("layoutOrder"), layoutOrder_).toLongLong(),
        1,
        100000);
    savedDetached_ = settings.value(prefix + QStringLiteral("detached"), false).toBool();
    savedFloatingGeometry_ = clampFloatingGeometryToScreens(
        settings.value(prefix + QStringLiteral("floatingGeometry")).toRect());
    savedDockSize_ = clampDockSizeToDesktop(
        settings.value(prefix + QStringLiteral("dockSize")).toSize());

    s_nextGroupId = std::max(s_nextGroupId, tabGroupId_ + 1);
    s_nextFloatingGroupId = std::max(s_nextFloatingGroupId, floatingGroupId_ + 1);
    s_nextOrder = std::max(s_nextOrder, layoutOrder_ + 1);
}

void FloatingDockController::saveAllPlacements()
{
    if (s_applyingLayout) {
        return;
    }

    // Ensure every multi-panel floating window shares a single positive floatingGroupId_
    std::map<FloatingPanelWindow *, int> winGroupIds;
    for (FloatingDockController *c : s_controllers) {
        if (!c || c->isShuttingDown() || !c->floatingWindow_) {
            continue;
        }
        auto *win = static_cast<FloatingPanelWindow *>(c->floatingWindow_.data());
        if (win->memberCount() <= 1) {
            c->floatingGroupId_ = 0;
            continue;
        }
        auto it = winGroupIds.find(win);
        if (it == winGroupIds.end()) {
            int gid = c->floatingGroupId_;
            if (gid <= 0) {
                for (FloatingDockController *m : win->liveMembers()) {
                    if (m && m->floatingGroupId_ > 0) {
                        gid = m->floatingGroupId_;
                        break;
                    }
                }
            }
            if (gid <= 0) {
                gid = ++s_nextFloatingGroupId;
            }
            winGroupIds[win] = gid;
            c->floatingGroupId_ = gid;
        } else {
            c->floatingGroupId_ = it->second;
        }
    }

    QSettings settings(QStringLiteral("InputSwitcher"), QStringLiteral("InputSwitcher"));
    for (FloatingDockController *c : s_controllers) {
        if (!c || c->isShuttingDown()) {
            continue;
        }
        c->savedDetached_ = c->isDetached();
        if (c->floatingWindow_) {
            if (c->floatingWindow_->isVisible() &&
                c->floatingWindow_->width() >= 200 &&
                c->floatingWindow_->height() >= 150) {
                c->savedFloatingGeometry_ = c->floatingWindow_->geometry();
            }
        } else if (c->hostDock_ && c->hostDock_->isVisible() &&
                   c->hostDock_->width() >= 100 && c->hostDock_->height() >= 100) {
            c->savedDockSize_ = c->hostDock_->size();
        }

        const QString prefix = QStringLiteral("dockLayout/%1/").arg(c->settingsKey());
        settings.setValue(prefix + QStringLiteral("placement"), static_cast<int>(c->currentPlacement_));
        settings.setValue(prefix + QStringLiteral("tabGroupId"), c->tabGroupId_);
        settings.setValue(prefix + QStringLiteral("floatingGroupId"), c->savedDetached_ ? c->floatingGroupId_ : 0);
        settings.setValue(prefix + QStringLiteral("layoutOrder"), c->layoutOrder_);
        settings.setValue(prefix + QStringLiteral("detached"), c->savedDetached_);
        if (c->savedFloatingGeometry_.isValid()) {
            settings.setValue(prefix + QStringLiteral("floatingGeometry"), c->savedFloatingGeometry_);
        }
        if (c->savedDockSize_.isValid()) {
            settings.setValue(prefix + QStringLiteral("dockSize"), c->savedDockSize_);
        }
    }
    settings.sync();
}

void FloatingDockController::detachFromFloatingWindowOnly(bool immediateDelete)
{
    if (!floatingWindow_) {
        return;
    }
    auto *win = static_cast<FloatingPanelWindow *>(floatingWindow_.data());
    if (win->isVisible() && win->width() >= 200 && win->height() >= 150) {
        savedFloatingGeometry_ = win->geometry();
    }
    floatingWindow_ = nullptr;

    win->removePanel(this, content_);

    if (win->memberCount() == 0) {
        win->hide();
        if (immediateDelete) {
            delete win;
        } else {
            win->deleteLater();
        }
    }
}

void FloatingDockController::removeHostDockFromMainWindow()
{
    if (!hostDock_) {
        return;
    }
    QMainWindow *mw = resolveMainWindow(hostDock_);
    const Qt::DockWidgetArea oldArea = areaForPlacement(currentPlacement_);
    const bool wasVisible = hostDock_->isVisible();
    hostDock_->setFloating(false);
    if (mw) {
        mw->removeDockWidget(hostDock_);
    }
    hostDock_->hide();

    if (mw && wasVisible && !s_applyingLayout) {
        std::vector<AreaDockItem> remaining;
        for (FloatingDockController *c : s_controllers) {
            if (!c || c == this || c->isShuttingDown() || c->isDetached() || !c->hostDock()) {
                continue;
            }
            if (c->hostDock()->isVisible() && areaForPlacement(c->currentPlacement_) == oldArea) {
                remaining.push_back({c->hostDock(), c->currentPlacement_, c->tabGroupId_, c->layoutOrder_, false, {}});
            }
        }
        rebuildDockArea(mw, oldArea, std::move(remaining), nullptr);
    }
}

void FloatingDockController::reattachWidgetToDock()
{
    if (!floatingWindow_) {
        return;
    }

    detachFromFloatingWindowOnly(false);
    floatingGroupId_ = 0;

    if (content_) {
        if (hostDock_) {
            if (originalParent_ && originalParent_ != hostDock_ && originalLayout_) {
                originalLayout_->addWidget(content_);
            } else {
                hostDock_->setWidget(content_);
            }
            hostDock_->setFloating(false);
        } else {
            content_->setParent(nullptr);
        }
        content_->show();
    }
}

void FloatingDockController::suspendForClassicMode()
{
    if (!floatingWindow_) {
        return;
    }
    reattachWidgetToDock();
    emit detachedChanged(false);
}

void FloatingDockController::prepareForShutdown()
{
    if (shuttingDown_) {
        return;
    }
    shuttingDown_ = true;

    if (floatingWindow_) {
        QWidget *oldWin = floatingWindow_.data();
        detachFromFloatingWindowOnly(true);
        if (content_ && content_->parentWidget() != hostDock_ &&
            (!originalParent_ || content_->parentWidget() == oldWin || !content_->parentWidget())) {
            if (hostDock_) {
                if (originalParent_ && originalParent_ != hostDock_ && originalLayout_) {
                    originalLayout_->addWidget(content_);
                } else {
                    hostDock_->setWidget(content_);
                }
            } else {
                content_->setParent(nullptr);
            }
        }
    }
}

void FloatingDockController::attachToCurrentHostDock()
{
    if (!content_ || floatingWindow_) {
        return;
    }

    QDockWidget *foundDock = nullptr;
    QWidget *p = content_->parentWidget();
    while (p) {
        if (auto *dock = qobject_cast<QDockWidget *>(p)) {
            foundDock = dock;
            break;
        }
        p = p->parentWidget();
    }
    if (!foundDock) {
        return;
    }

    hostDock_ = foundDock;
    originalParent_ = content_->parentWidget();
    originalLayout_ = originalParent_ ? originalParent_->layout() : nullptr;

    // Bloqueia o arrasto/flutuação nativa do QDockWidget em todas as plataformas (Wayland, X11 e Windows)
    // para que toda movimentação e destaque passe com segurança pelo FloatingPanelWindow via menu (Mover / Destacar).
    hostDock_->setFeatures(QDockWidget::NoDockWidgetFeatures);
    hostDock_->setAllowedAreas(Qt::AllDockWidgetAreas);

    // Oculta a barra de título redundante do QDockWidget (cada painel já possui seu próprio cabeçalho integrado
    // e usa FloatingDockController para mover/destacar), mantendo o windowTitle() intacto para as abas do QTabBar.
    if (!hostDock_->titleBarWidget() ||
        hostDock_->titleBarWidget()->objectName() != QLatin1String("InputSwitcherEmptyDockTitle")) {
        auto *emptyTitle = new QWidget(hostDock_);
        emptyTitle->setObjectName(QStringLiteral("InputSwitcherEmptyDockTitle"));
        emptyTitle->setFixedHeight(0);
        hostDock_->setTitleBarWidget(emptyTitle);
    }

    if (QAction *toggleAct = hostDock_->toggleViewAction()) {
        toggleAct->setVisible(false);
        toggleAct->setEnabled(false);
    }

    if (hostDock_->isFloating()) {
        hostDock_->setFloating(false);
        if (auto *mw = resolveMainWindow(hostDock_)) {
            mw->addDockWidget(defaultArea_, hostDock_);
        }
    }
}

bool FloatingDockController::isDetached() const
{
    return !floatingWindow_.isNull();
}

bool FloatingDockController::isGroupedInFloatingWindow() const
{
    if (!floatingWindow_) {
        return false;
    }
    auto *win = static_cast<FloatingPanelWindow *>(floatingWindow_.data());
    return win->memberCount() > 1;
}

void FloatingDockController::focusFloatingPanel()
{
    if (!floatingWindow_) {
        return;
    }
    auto *win = static_cast<FloatingPanelWindow *>(floatingWindow_.data());
    win->focusPanel(content_);
}

QDockWidget *FloatingDockController::hostDock() const
{
    return hostDock_.data();
}

void FloatingDockController::setDetached(bool detached)
{
    if (!content_ || shuttingDown_) {
        return;
    }

    if (detached) {
        if (floatingWindow_) {
            focusFloatingPanel();
            return;
        }

        attachToCurrentHostDock();

        auto *win = new FloatingPanelWindow(windowTitle_);
        floatingWindow_ = win;
        floatingGroupId_ = 0;

        if (originalLayout_) {
            originalLayout_->removeWidget(content_);
        }
        win->addPanel(this, content_, true);

        if (savedFloatingGeometry_.isValid()) {
            const QRect clampedGeom = clampFloatingGeometryToScreens(savedFloatingGeometry_, win->minimumSize());
            if (clampedGeom.isValid()) {
                savedFloatingGeometry_ = clampedGeom;
                win->setGeometry(clampedGeom);
            } else {
                win->resize(win->minimumSize());
            }
        } else {
            const QSize currentSize = content_->size().isValid() ? content_->size() : content_->sizeHint();
            const QSize hint = content_->sizeHint();
            const int targetW = std::max(currentSize.width(), hint.width());
            const int targetH = std::max(currentSize.height(), hint.height());
            win->resize(targetW, targetH);
        }

        removeHostDockFromMainWindow();

        win->show();
        win->raise();
        win->activateWindow();
        if (!s_applyingLayout) {
            savedDetached_ = true;
            saveAllPlacements();
        }
        emit detachedChanged(true);
        return;
    }

    // Re-acoplar no OBS
    if (!floatingWindow_) {
        return;
    }

    reattachWidgetToDock();
    savedDetached_ = false;

    if (hostDock_) {
        moveToPlacement(currentPlacement_, DockConflictMode::Tabify, nullptr);
    } else {
        saveAllPlacements();
    }

    emit detachedChanged(false);
}

void FloatingDockController::detachIntoFloatingGroup(FloatingDockController *targetFloatingPeer)
{
    if (!content_ || shuttingDown_ || !targetFloatingPeer || targetFloatingPeer == this ||
        targetFloatingPeer->isShuttingDown() || !targetFloatingPeer->floatingWindow_) {
        return;
    }

    auto *targetWin = static_cast<FloatingPanelWindow *>(targetFloatingPeer->floatingWindow_.data());
    if (floatingWindow_.data() == targetWin) {
        targetWin->focusPanel(content_);
        return;
    }

    const bool wasDetached = isDetached();
    if (!wasDetached) {
        attachToCurrentHostDock();
        if (originalLayout_) {
            originalLayout_->removeWidget(content_);
        }
        removeHostDockFromMainWindow();
    } else {
        detachFromFloatingWindowOnly(false);
    }

    if (targetFloatingPeer->floatingGroupId_ <= 0) {
        targetFloatingPeer->floatingGroupId_ = ++s_nextFloatingGroupId;
    }
    floatingGroupId_ = targetFloatingPeer->floatingGroupId_;

    floatingWindow_ = targetWin;
    targetWin->addPanel(this, content_, true);
    targetWin->show();
    targetWin->raise();
    targetWin->activateWindow();

    if (!s_applyingLayout) {
        savedDetached_ = true;
        saveAllPlacements();
    }
    if (!wasDetached) {
        emit detachedChanged(true);
    }
}

void FloatingDockController::separateFromFloatingGroup()
{
    if (!content_ || shuttingDown_ || !isGroupedInFloatingWindow()) {
        return;
    }

    const QRect baseGeom = floatingWindow_->geometry();
    detachFromFloatingWindowOnly(false);
    floatingGroupId_ = 0;

    auto *win = new FloatingPanelWindow(windowTitle_);
    floatingWindow_ = win;
    win->addPanel(this, content_, true);

    const QRect targetGeom = clampFloatingGeometryToScreens(baseGeom.translated(28, 28), win->minimumSize());
    if (targetGeom.isValid()) {
        savedFloatingGeometry_ = targetGeom;
        win->setGeometry(targetGeom);
    } else {
        win->resize(win->minimumSize());
    }

    win->show();
    win->raise();
    win->activateWindow();

    if (!s_applyingLayout) {
        savedDetached_ = true;
        saveAllPlacements();
    }
}

void FloatingDockController::moveToPlacement(DockPlacement placement,
                                             DockConflictMode conflictMode,
                                             FloatingDockController *targetPeer)
{
    if (shuttingDown_) {
        return;
    }

    bool detachedChangedToFalse = false;
    if (isDetached()) {
        reattachWidgetToDock();
        savedDetached_ = false;
        detachedChangedToFalse = true;
    }

    attachToCurrentHostDock();
    if (!hostDock_) {
        if (detachedChangedToFalse) {
            saveAllPlacements();
            emit detachedChanged(false);
        }
        return;
    }

    QMainWindow *mw = resolveMainWindow(hostDock_);
    if (!mw) {
        if (detachedChangedToFalse) {
            saveAllPlacements();
            emit detachedChanged(false);
        }
        return;
    }

    mw->setDockOptions(mw->dockOptions() | QMainWindow::AllowTabbedDocks | QMainWindow::AllowNestedDocks);
    mw->setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
    mw->setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);

    auto isActiveController = [this](const FloatingDockController *c) {
        return c && c != this && !c->isShuttingDown() && !c->isDetached() &&
               c->hostDock() && c->hostDock()->isVisible();
    };

    if (targetPeer && (!isActiveController(targetPeer) || targetPeer->currentPlacement_ != placement)) {
        targetPeer = nullptr;
    }

    if (!targetPeer) {
        if (placement == DockPlacement::TabbedMain && isActiveController(peerController_) &&
            peerController_->currentPlacement_ == DockPlacement::TabbedMain) {
            targetPeer = peerController_.data();
        } else {
            for (FloatingDockController *c : s_controllers) {
                if (isActiveController(c) && c->currentPlacement_ == placement) {
                    targetPeer = c;
                    break;
                }
            }
        }
    }

    const Qt::DockWidgetArea oldArea = areaForPlacement(currentPlacement_);
    const Qt::DockWidgetArea newArea = areaForPlacement(placement);
    const bool isOppositeSideSwap =
        (oldArea == Qt::LeftDockWidgetArea && newArea == Qt::RightDockWidgetArea) ||
        (oldArea == Qt::RightDockWidgetArea && newArea == Qt::LeftDockWidgetArea);

    const bool suppressUpdates = !isXcbPlatform();
    if (suppressUpdates) {
        mw->setUpdatesEnabled(false);
    }
    mw->removeDockWidget(hostDock_);
    hostDock_->setFloating(false);

    currentPlacement_ = placement;
    savedDockSize_ = QSize();
    if (targetPeer && (placement == DockPlacement::TabbedMain || conflictMode == DockConflictMode::Tabify)) {
        tabGroupId_ = targetPeer->tabGroupId_;
    } else if (placement == DockPlacement::TabbedMain) {
        tabGroupId_ = 1;
    } else {
        tabGroupId_ = ++s_nextGroupId;
    }
    layoutOrder_ = ++s_nextOrder;

    auto collectAreaItems = [](Qt::DockWidgetArea area, QDockWidget *includeDock) {
        std::vector<AreaDockItem> items;
        for (FloatingDockController *c : s_controllers) {
            if (!c || c->isShuttingDown() || c->isDetached() || !c->hostDock()) {
                continue;
            }
            const bool active = (includeDock && c->hostDock() == includeDock) || c->hostDock()->isVisible();
            if (!active) {
                continue;
            }
            if (areaForPlacement(c->currentPlacement_) == area) {
                items.push_back({c->hostDock(), c->currentPlacement_, c->tabGroupId_, c->layoutOrder_, false, {}});
            }
        }
        return items;
    };

    if (isOppositeSideSwap) {
        // Phase 1: collapse the vacated side dock area and let Wayland/X11 commit
        // the central viewport geometry change before docking on the opposite side.
        hostDock_->hide();
        rebuildDockArea(mw, oldArea, collectAreaItems(oldArea, nullptr), nullptr);
        if (suppressUpdates) {
            mw->setUpdatesEnabled(true);
        }
        syncMainWindowNativeDisplays(mw);

        if (detachedChangedToFalse) {
            emit detachedChanged(false);
        }

        QPointer<FloatingDockController> guard(this);
        QPointer<QMainWindow> mwGuard(mw);
        QTimer::singleShot(16, this, [guard, mwGuard, newArea, collectAreaItems, suppressUpdates]() {
            if (!guard || guard->isShuttingDown() || guard->isDetached() || !guard->hostDock() || !mwGuard) {
                return;
            }

            if (suppressUpdates) {
                mwGuard->setUpdatesEnabled(false);
            }
            rebuildDockArea(mwGuard.data(), newArea, collectAreaItems(newArea, guard->hostDock()), guard->hostDock());
            guard->hostDock()->setVisible(true);
            guard->hostDock()->raise();
            if (suppressUpdates) {
                mwGuard->setUpdatesEnabled(true);
            }
            syncMainWindowNativeDisplays(mwGuard.data());

            QTimer::singleShot(32, mwGuard.data(), [mwGuard]() {
                if (mwGuard) {
                    syncMainWindowNativeDisplays(mwGuard.data());
                }
            });
            QTimer::singleShot(100, mwGuard.data(), [mwGuard]() {
                if (mwGuard) {
                    syncMainWindowNativeDisplays(mwGuard.data());
                }
            });

            saveAllPlacements();
            QTimer::singleShot(80, guard.data(), [guard]() {
                if (guard && !guard->isShuttingDown() && !s_applyingLayout &&
                    !guard->isDetached() && guard->hostDock() && guard->hostDock()->isVisible()) {
                    FloatingDockController::saveAllPlacements();
                }
            });
        });
        return;
    }

    if (oldArea != newArea) {
        rebuildDockArea(mw, oldArea, collectAreaItems(oldArea, nullptr), nullptr);
    }
    rebuildDockArea(mw, newArea, collectAreaItems(newArea, hostDock_), hostDock_);

    hostDock_->setVisible(true);
    hostDock_->raise();
    if (suppressUpdates) {
        mw->setUpdatesEnabled(true);
    }
    syncMainWindowNativeDisplays(mw);

    QPointer<QMainWindow> mwGuard(mw);
    QTimer::singleShot(32, mw, [mwGuard]() {
        if (mwGuard) {
            syncMainWindowNativeDisplays(mwGuard.data());
        }
    });
    if (oldArea == Qt::LeftDockWidgetArea || oldArea == Qt::RightDockWidgetArea ||
        newArea == Qt::LeftDockWidgetArea || newArea == Qt::RightDockWidgetArea) {
        QTimer::singleShot(100, mw, [mwGuard]() {
            if (mwGuard) {
                syncMainWindowNativeDisplays(mwGuard.data());
            }
        });
    }

    if (detachedChangedToFalse) {
        emit detachedChanged(false);
    }

    saveAllPlacements();
    QPointer<FloatingDockController> guard(this);
    QTimer::singleShot(80, this, [guard]() {
        if (guard && !guard->isShuttingDown() && !s_applyingLayout &&
            !guard->isDetached() && guard->hostDock() && guard->hostDock()->isVisible()) {
            FloatingDockController::saveAllPlacements();
        }
    });
}

void FloatingDockController::applySavedLayout(QMainWindow *mw)
{
    if (!mw) {
        return;
    }

    s_applyingLayout = true;

    const bool suppressUpdates = !isXcbPlatform();
    if (suppressUpdates) {
        mw->setUpdatesEnabled(false);
    }
    mw->setDockOptions(mw->dockOptions() | QMainWindow::AllowTabbedDocks | QMainWindow::AllowNestedDocks);
    mw->setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);
    mw->setCorner(Qt::BottomLeftCorner, Qt::BottomDockWidgetArea);
    mw->setCorner(Qt::BottomRightCorner, Qt::BottomDockWidgetArea);

    for (FloatingDockController *c : s_controllers) {
        if (!c || c->isShuttingDown()) {
            continue;
        }
        if (!c->panelVisible_) {
            c->detachFromFloatingWindowOnly(true);
            if (QDockWidget *dock = c->hostDock()) {
                mw->removeDockWidget(dock);
                dock->setVisible(false);
            }
            continue;
        }
        c->attachToCurrentHostDock();
        if (QDockWidget *dock = c->hostDock()) {
            mw->removeDockWidget(dock);
            dock->setFloating(false);
        }
    }

    static constexpr std::array<Qt::DockWidgetArea, 3> kAreas = {
        Qt::LeftDockWidgetArea,
        Qt::RightDockWidgetArea,
        Qt::BottomDockWidgetArea,
    };

    for (Qt::DockWidgetArea area : kAreas) {
        std::vector<AreaDockItem> items;
        QDockWidget *raiseTarget = nullptr;
        for (FloatingDockController *c : s_controllers) {
            if (!c || c->isShuttingDown() || !c->panelVisible_ || c->savedDetached_ || !c->hostDock()) {
                continue;
            }
            if (areaForPlacement(c->currentPlacement_) == area) {
                items.push_back({c->hostDock(), c->currentPlacement_, c->tabGroupId_, c->layoutOrder_, false, c->savedDockSize_});
                if (c->settingsKey() == QLatin1String("switcher")) {
                    raiseTarget = c->hostDock();
                }
            }
        }
        rebuildDockArea(mw, area, std::move(items), raiseTarget);
    }

    if (suppressUpdates) {
        mw->setUpdatesEnabled(true);
    }
    syncMainWindowNativeDisplays(mw);

    QPointer<QMainWindow> mwGuard(mw);
    QTimer::singleShot(32, mw, [mwGuard]() {
        if (mwGuard) {
            syncMainWindowNativeDisplays(mwGuard.data());
        }
    });
    QTimer::singleShot(100, mw, [mwGuard]() {
        if (mwGuard) {
            syncMainWindowNativeDisplays(mwGuard.data());
        }
    });

    std::map<int, FloatingDockController *> restoredGroups;
    for (FloatingDockController *c : s_controllers) {
        if (!c || c->isShuttingDown() || !c->panelVisible_ || !c->savedDetached_) {
            continue;
        }
        if (c->floatingGroupId_ > 0) {
            auto it = restoredGroups.find(c->floatingGroupId_);
            if (it != restoredGroups.end() && it->second && it->second->isDetached()) {
                c->detachIntoFloatingGroup(it->second);
                continue;
            }
            const int savedGid = c->floatingGroupId_;
            c->setDetached(true);
            c->floatingGroupId_ = savedGid;
            restoredGroups[savedGid] = c;
        } else {
            c->setDetached(true);
        }
    }

    s_applyingLayout = false;
}

void FloatingDockController::populatePlacementMenu(QMenu *menu)
{
    if (!menu) {
        return;
    }

    QPointer<FloatingDockController> guard(this);

    QAction *tabAct = menu->addAction(placementLabel(DockPlacement::TabbedMain));
    tabAct->setCheckable(true);
    tabAct->setChecked(!isDetached() && currentPlacement_ == DockPlacement::TabbedMain);
    connect(tabAct, &QAction::triggered, this, [guard]() {
        QTimer::singleShot(0, guard.data(), [guard]() {
            if (guard) {
                guard->moveToPlacement(DockPlacement::TabbedMain);
            }
        });
    });

    menu->addSeparator();

    static constexpr DockPlacement kQuadrants[] = {
        DockPlacement::TopLeft,
        DockPlacement::TopRight,
        DockPlacement::BottomLeft,
        DockPlacement::BottomRight,
    };

    for (DockPlacement placement : kQuadrants) {
        const QString baseLabel = placementLabel(placement);

        // Agrupa outros painéis ativos já nessa posição pelo tabGroupId_
        std::vector<FloatingDockController *> occupants;
        for (FloatingDockController *c : s_controllers) {
            if (!c || c == this || c->isShuttingDown() || !c->panelVisible_ || c->isDetached() || !c->hostDock()) {
                continue;
            }
            if (c->hostDock()->isVisible() && c->currentPlacement_ == placement) {
                occupants.push_back(c);
            }
        }

        if (occupants.empty()) {
            QAction *act = menu->addAction(baseLabel);
            act->setCheckable(true);
            act->setChecked(!isDetached() && currentPlacement_ == placement);
            connect(act, &QAction::triggered, this, [guard, placement]() {
                QTimer::singleShot(0, guard.data(), [guard, placement]() {
                    if (guard) {
                        guard->moveToPlacement(placement, DockConflictMode::Tabify, nullptr);
                    }
                });
            });
            continue;
        }

        struct GroupInfo {
            int groupId = 0;
            FloatingDockController *anchor = nullptr;
            QStringList names;
        };
        std::vector<GroupInfo> groups;
        for (FloatingDockController *occ : occupants) {
            auto it = std::find_if(groups.begin(), groups.end(), [occ](const GroupInfo &g) {
                return g.groupId == occ->tabGroupId_;
            });
            if (it != groups.end()) {
                it->names.push_back(occ->panelShortName());
            } else {
                groups.push_back({occ->tabGroupId_, occ, {occ->panelShortName()}});
            }
        }

        const QString listSep = i18n::tr("Dock.ListJoinSep");
        for (const GroupInfo &group : groups) {
            const QString joinedNames = group.names.join(listSep);
            QAction *tabWithAct = menu->addAction(
                i18n::trFmt("Dock.JoinTabsWith", baseLabel, joinedNames));
            tabWithAct->setCheckable(true);
            tabWithAct->setChecked(!isDetached() && currentPlacement_ == placement &&
                                   tabGroupId_ == group.groupId);
            QPointer<FloatingDockController> anchorPtr(group.anchor);
            connect(tabWithAct, &QAction::triggered, this, [guard, placement, anchorPtr]() {
                QTimer::singleShot(0, guard.data(), [guard, placement, anchorPtr]() {
                    if (guard) {
                        guard->moveToPlacement(placement, DockConflictMode::Tabify, anchorPtr.data());
                    }
                });
            });
        }

        const QString splitLabel = (groups.size() == 1)
            ? i18n::trFmt("Dock.SplitBeside", baseLabel, groups.front().names.join(listSep))
            : i18n::trFmt("Dock.Split", baseLabel);
        QAction *splitAct = menu->addAction(splitLabel);
        splitAct->setCheckable(true);
        const bool isSplitHere = !isDetached() && currentPlacement_ == placement &&
                                 std::none_of(groups.begin(), groups.end(), [this](const GroupInfo &g) {
                                     return g.groupId == tabGroupId_;
                                 });
        splitAct->setChecked(isSplitHere);
        QPointer<FloatingDockController> firstAnchor(groups.front().anchor);
        connect(splitAct, &QAction::triggered, this, [guard, placement, firstAnchor]() {
            QTimer::singleShot(0, guard.data(), [guard, placement, firstAnchor]() {
                if (guard) {
                    guard->moveToPlacement(placement, DockConflictMode::Split, firstAnchor.data());
                }
            });
        });
    }

    menu->addSeparator();

    // Agrupamento em abas com outras janelas destacadas abertas
    std::vector<FloatingPanelWindow *> seenFloatingWins;
    const QString joinSep = i18n::tr("Dock.ListJoinSep");
    for (FloatingDockController *c : s_controllers) {
        if (!c || c == this || c->isShuttingDown() || !c->panelVisible_ || !c->floatingWindow_) {
            continue;
        }
        auto *win = static_cast<FloatingPanelWindow *>(c->floatingWindow_.data());
        if (win == floatingWindow_.data() ||
            std::find(seenFloatingWins.begin(), seenFloatingWins.end(), win) != seenFloatingWins.end()) {
            continue;
        }
        seenFloatingWins.push_back(win);
        QStringList memberNames;
        for (FloatingDockController *m : win->liveMembers()) {
            if (m && !m->isShuttingDown()) {
                memberNames.push_back(m->panelShortName());
            }
        }
        if (memberNames.isEmpty()) {
            continue;
        }
        QPointer<FloatingDockController> targetGuard(c);
        QAction *joinFloatAct = menu->addAction(
            i18n::trFmt("Dock.JoinFloatingTabsWith", memberNames.join(joinSep)));
        connect(joinFloatAct, &QAction::triggered, this, [guard, targetGuard]() {
            QTimer::singleShot(0, guard.data(), [guard, targetGuard]() {
                if (guard && targetGuard) {
                    guard->detachIntoFloatingGroup(targetGuard.data());
                }
            });
        });
    }

    if (isGroupedInFloatingWindow()) {
        QAction *sepFloatAct = menu->addAction(i18n::tr("Dock.SeparateFloatingWindow"));
        connect(sepFloatAct, &QAction::triggered, this, [guard]() {
            QTimer::singleShot(0, guard.data(), [guard]() {
                if (guard) {
                    guard->separateFromFloatingGroup();
                }
            });
        });
    }

    if (isDetached()) {
        QAction *dockAct = menu->addAction(i18n::tr("Dock.RedockPanel"));
        connect(dockAct, &QAction::triggered, this, [guard]() {
            QTimer::singleShot(0, guard.data(), [guard]() {
                if (guard) {
                    guard->setDetached(false);
                }
            });
        });
    } else {
        QAction *floatAct = menu->addAction(i18n::tr("Dock.UndockPanel"));
        connect(floatAct, &QAction::triggered, this, [guard]() {
            QTimer::singleShot(0, guard.data(), [guard]() {
                if (guard) {
                    guard->setDetached(true);
                }
            });
        });
    }
}

void FloatingDockController::beginSystemDrag()
{
    if (!floatingWindow_) {
        return;
    }
    if (QWindow *wh = floatingWindow_->windowHandle()) {
        wh->startSystemMove();
    }
}

void FloatingDockController::setPanelVisible(bool visible)
{
    if (panelVisible_ == visible) {
        return;
    }
    panelVisible_ = visible;
    if (shuttingDown_) {
        return;
    }
    if (!visible) {
        saveAllPlacements();
        detachFromFloatingWindowOnly(false);
        if (QDockWidget *dock = hostDock()) {
            if (QMainWindow *mw = resolveMainWindow(dock)) {
                mw->removeDockWidget(dock);
            }
            dock->setVisible(false);
        }
        return;
    }
    QMainWindow *mw = resolveMainWindow(hostDock_ ? static_cast<QWidget *>(hostDock_.data()) : content_.data());
    if (!mw) {
        mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    }
    if (mw) {
        FloatingDockController::applySavedLayout(mw);
    }
}
