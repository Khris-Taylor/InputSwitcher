#include <obs-module.h>
#include <obs-frontend-api.h>
#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/HotkeyManager.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseManager.hpp"
#include "core/MidiController.hpp"
#include "core/MultistreamManager.hpp"
#include "core/SafeCallback.hpp"
#include "core/TriggerManager.hpp"
#include "core/VerticalProgramManager.hpp"
#include "core/VideoOutputManager.hpp"
#include "core/WorkspaceLayoutManager.hpp"
#include "ui/AudioVuMeterWidget.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/PlaylistEditorDialog.hpp"
#include "ui/SourcePreviewWidget.hpp"
#include "ui/SwitcherDock.hpp"
#include "ui/ThemeStyle.hpp"
#include "ui/VerticalMixerDock.hpp"
#include "ui/VerticalProgramDock.hpp"

#include <QAction>
#include <QDockWidget>
#include <QMainWindow>
#include <QMetaObject>
#include <QPointer>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-inputswitcher", "en-US")
OBS_MODULE_AUTHOR("InputSwitcher")

namespace i18n = obs_inputswitcher::i18n;

static const char *const DOCK_ID = "inputswitcher_main";
static const char *const DOCK_TITLE_KEY = "Plugin.DockTitle.Switcher";
static const char *const MIXER_DOCK_ID = "inputswitcher_mixer";
static const char *const MIXER_DOCK_TITLE_KEY = "Plugin.DockTitle.Mixer";
static const char *const PLAYLIST_DOCK_ID = "inputswitcher_playlist";
static const char *const PLAYLIST_DOCK_TITLE_KEY = "Plugin.DockTitle.Playlist";
static const char *const VERTICAL_DOCK_ID = "inputswitcher_vertical";
static const char *const VERTICAL_DOCK_TITLE_KEY = "Plugin.DockTitle.Vertical";

static QPointer<LicenseManager> s_licenseManager = nullptr;
static QPointer<DskEngine> s_dskEngine = nullptr;
static QPointer<AudioBusManager> s_audioBusManager = nullptr;
static QPointer<VideoOutputManager> s_videoOutputManager = nullptr;
static QPointer<VerticalProgramManager> s_verticalProgramManager = nullptr;
static QPointer<MultistreamManager> s_multistreamManager = nullptr;
static QPointer<TriggerManager> s_triggerManager = nullptr;
static QPointer<HotkeyManager> s_hotkeyManager = nullptr;
static QPointer<MidiController> s_midiController = nullptr;
static QPointer<WorkspaceLayoutManager> s_layoutManager = nullptr;
static QPointer<SwitcherDock> s_dockWidget = nullptr;
static QPointer<VerticalMixerDock> s_mixerWidget = nullptr;
static QPointer<VerticalProgramDock> s_verticalWidget = nullptr;
static QPointer<QDockWidget> s_switcherHostDock = nullptr;
static QPointer<QDockWidget> s_mixerHostDock = nullptr;
static QPointer<QDockWidget> s_playlistHostDock = nullptr;
static QPointer<QDockWidget> s_verticalHostDock = nullptr;

static QDockWidget *createInternalSwitcherDock(const char *id, const char *title, QWidget *widget)
{
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw || !widget) {
        return nullptr;
    }

    auto *dock = new QDockWidget(QString::fromUtf8(title), mw);
    dock->setObjectName(QString::fromUtf8(id));
    dock->setWidget(widget);
    dock->setFloating(false);
    mw->addDockWidget(Qt::BottomDockWidgetArea, dock);
    dock->setVisible(false);

    if (QAction *toggleAct = dock->toggleViewAction()) {
        toggleAct->setVisible(false);
        toggleAct->setEnabled(false);
    }
    return dock;
}

const char *obs_module_name(void)
{
    return "InputSwitcher";
}

const char *obs_module_description(void)
{
    return i18n::cstr("Plugin.Description");
}

static void on_frontend_event(enum obs_frontend_event event, void *private_data)
{
    Q_UNUSED(private_data);

    obs_inputswitcher::safeInvoke("plugin-main::on_frontend_event", [event]() {
        switch (event) {
        case OBS_FRONTEND_EVENT_FINISHED_LOADING:
            if (!s_audioBusManager) {
                s_audioBusManager = new AudioBusManager();
                s_audioBusManager->setDskEngine(s_dskEngine.data());
                s_audioBusManager->initialize();
            }
            if (!s_layoutManager) {
                s_layoutManager = new WorkspaceLayoutManager();
            }
            if (!s_videoOutputManager) {
                s_videoOutputManager = new VideoOutputManager();
                s_videoOutputManager->setDskEngine(s_dskEngine.data());
                s_videoOutputManager->setAudioBusManager(s_audioBusManager.data());
                s_videoOutputManager->initialize();
            }
            if (!s_multistreamManager) {
                s_multistreamManager = new MultistreamManager();
                s_multistreamManager->setAudioBusManager(s_audioBusManager.data());
                s_multistreamManager->initialize();
            }
            if (s_licenseManager) {
                s_licenseManager->setBroadcastActiveCallback([]() -> bool {
                    if (obs_frontend_streaming_active() || obs_frontend_recording_active()) {
                        return true;
                    }
                    if (s_multistreamManager && s_multistreamManager->isAnyTargetActive()) {
                        return true;
                    }
                    if (s_verticalProgramManager && s_verticalProgramManager->isRecordingActive()) {
                        return true;
                    }
                    if (s_videoOutputManager && s_videoOutputManager->activeOutputCount() > 0) {
                        return true;
                    }
                    return false;
                });
            }
            if (!s_triggerManager) {
                s_triggerManager = new TriggerManager();
                s_triggerManager->setDskEngine(s_dskEngine.data());
                s_triggerManager->setAudioBusManager(s_audioBusManager.data());
                s_triggerManager->setVideoOutputManager(s_videoOutputManager.data());
                s_triggerManager->setMultistreamManager(s_multistreamManager.data());
            }
            s_layoutManager->setDskEngine(s_dskEngine.data());
            s_layoutManager->setAudioBusManager(s_audioBusManager.data());
            s_layoutManager->setVideoOutputManager(s_videoOutputManager.data());
            s_layoutManager->setMultistreamManager(s_multistreamManager.data());
            if (!s_mixerWidget) {
                s_mixerWidget = new VerticalMixerDock(s_audioBusManager.data());
                s_mixerHostDock = createInternalSwitcherDock(
                    MIXER_DOCK_ID, i18n::cstr(MIXER_DOCK_TITLE_KEY), s_mixerWidget.data());
                if (s_mixerHostDock) {
                    s_mixerWidget->ensureDockFeatures();
                    s_layoutManager->setMixerWidget(s_mixerWidget.data());
                }
            }
            if (!s_dockWidget) {
                s_dockWidget = new SwitcherDock(s_dskEngine.data(), s_layoutManager.data());
                s_dockWidget->setAudioBusManager(s_audioBusManager.data());
                if (s_verticalWidget) {
            delete s_verticalWidget.data();
            s_verticalWidget = nullptr;
        }
        if (s_mixerWidget) {
                    s_mixerWidget->setInputManager(s_dockWidget->inputManager());
                }
                if (s_videoOutputManager) {
                    s_videoOutputManager->setInputManager(s_dockWidget->inputManager());
                }
                if (!s_verticalProgramManager) {
                    s_verticalProgramManager = new VerticalProgramManager();
                    s_verticalProgramManager->setDskEngine(s_dskEngine.data());
                    s_verticalProgramManager->setInputManager(s_dockWidget->inputManager());
                    s_verticalProgramManager->setAudioBusManager(s_audioBusManager.data());
                    s_verticalProgramManager->setMultistreamManager(s_multistreamManager.data());
                    s_verticalProgramManager->initialize();
                }
                if (s_videoOutputManager) {
                    s_videoOutputManager->setVerticalProgramManager(s_verticalProgramManager.data());
                }
                if (s_multistreamManager) {
                    s_multistreamManager->setVerticalProgramManager(s_verticalProgramManager.data());
                }
                if (s_triggerManager) {
                    s_triggerManager->setVerticalProgramManager(s_verticalProgramManager.data());
                    s_triggerManager->setInputManager(s_dockWidget->inputManager());
                    s_triggerManager->initialize();
                    s_dockWidget->setTriggerManager(s_triggerManager.data());
                    s_layoutManager->setTriggerManager(s_triggerManager.data(), s_dockWidget->inputManager());
                }
                if (!s_midiController) {
                    s_midiController = new MidiController();
                    s_midiController->initialize();
                }
                if (!s_hotkeyManager) {
                    s_hotkeyManager = new HotkeyManager();
                    s_hotkeyManager->setInputManager(s_dockWidget->inputManager());
                    s_hotkeyManager->setDskEngine(s_dskEngine.data());
                    s_hotkeyManager->setAudioBusManager(s_audioBusManager.data());
                    s_hotkeyManager->setVideoOutputManager(s_videoOutputManager.data());
                    s_hotkeyManager->setVerticalProgramManager(s_verticalProgramManager.data());
                    s_hotkeyManager->setMultistreamManager(s_multistreamManager.data());
                    s_hotkeyManager->setTriggerManager(s_triggerManager.data());
                    s_hotkeyManager->setLayoutManager(s_layoutManager.data());
                    s_hotkeyManager->setMidiController(s_midiController.data());
                    s_hotkeyManager->initialize();
                    s_layoutManager->setHotkeyManager(s_hotkeyManager.data());
                }
                const char *switcherTitle = i18n::cstr(DOCK_TITLE_KEY);
                s_switcherHostDock = createInternalSwitcherDock(DOCK_ID, switcherTitle, s_dockWidget.data());
                if (s_switcherHostDock) {
                    if (s_mixerWidget && s_mixerWidget->dockController() && s_dockWidget->dockController()) {
                        s_mixerWidget->dockController()->setPeerController(s_dockWidget->dockController());
                        s_dockWidget->dockController()->setPeerController(s_mixerWidget->dockController());
                    }
                    if (PlaylistEditorDialog *plEditor = s_dockWidget->playlistEditorWidget()) {
                        s_playlistHostDock = createInternalSwitcherDock(
                            PLAYLIST_DOCK_ID, i18n::cstr(PLAYLIST_DOCK_TITLE_KEY), plEditor);
                        if (s_playlistHostDock) {
                            if (plEditor->dockController() && s_dockWidget->dockController()) {
                                plEditor->dockController()->setPeerController(s_dockWidget->dockController());
                            }
                            plEditor->ensureDockFeatures();
                            s_layoutManager->setPlaylistWidget(plEditor);
                        }
                    }
                    if (!s_verticalWidget && s_verticalProgramManager) {
                        s_verticalWidget = new VerticalProgramDock(s_verticalProgramManager.data());
                        s_verticalWidget->setMultistreamManager(s_multistreamManager.data());
                        s_verticalHostDock = createInternalSwitcherDock(
                            VERTICAL_DOCK_ID, i18n::cstr(VERTICAL_DOCK_TITLE_KEY), s_verticalWidget.data());
                        if (s_verticalHostDock) {
                            s_verticalWidget->ensureDockFeatures();
                            if (s_verticalWidget->dockController() && s_dockWidget->dockController()) {
                                s_verticalWidget->dockController()->setPeerController(s_dockWidget->dockController());
                            }
                            s_layoutManager->setVerticalWidget(
                                s_verticalWidget.data(), s_verticalProgramManager.data());
                        }
                    }
                    s_dockWidget->ensureDockFeatures();
                    s_layoutManager->initialize(s_dockWidget.data());
                    blog(LOG_INFO, "[InputSwitcher] Dock '%s' registered internally for InputSwitcher Mode", DOCK_ID);
                } else {
                    blog(LOG_ERROR, "[InputSwitcher] Failed to create internal dock '%s'", DOCK_ID);
                }
            }
            break;

        case OBS_FRONTEND_EVENT_EXIT:
            SourcePreviewWidget::shutdownRenderHub();
            VideoOutputManager::shutdownRenderHub();
            VerticalProgramManager::shutdownRenderHub();
            if (s_hotkeyManager) {
                s_hotkeyManager->shutdown();
            }
            if (s_midiController) {
                s_midiController->shutdown();
            }
            if (s_triggerManager) {
                s_triggerManager->shutdown();
            }
            if (s_videoOutputManager) {
                s_videoOutputManager->shutdown();
            }
            if (s_multistreamManager) {
                s_multistreamManager->shutdown();
            }
            if (s_verticalProgramManager) {
                s_verticalProgramManager->shutdown();
            }
            if (s_audioBusManager) {
                s_audioBusManager->shutdown();
            }
            if (s_dskEngine) {
                s_dskEngine->shutdown();
            }
            if (s_layoutManager) {
                s_layoutManager->shutdown();
            }
            if (s_licenseManager) {
                s_licenseManager->shutdown();
            }
            break;

        case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
            if (s_dockWidget) {
                QMetaObject::invokeMethod(
                    s_dockWidget,
                    [dock = s_dockWidget]() {
                        if (dock) {
                            dock->updateStudioModeState(true);
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;

        case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
            if (s_dockWidget) {
                QMetaObject::invokeMethod(
                    s_dockWidget,
                    [dock = s_dockWidget]() {
                        if (dock) {
                            dock->updateStudioModeState(false);
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;

        default:
            break;
        }
    });
}

bool obs_module_load(void)
{
    return obs_inputswitcher::safeInvokeRet("plugin-main::obs_module_load", false, []() {
        blog(LOG_INFO, "[InputSwitcher] Plugin loaded successfully (v%s)", PLUGIN_VERSION);
        InputManager::registerEarlySaveCallback();
        AudioBusManager::registerEarlySaveCallback();
        AudioBusManager::registerOffAirRouterSource();
        AudioBusManager::registerBusFxHostSource();
        VerticalProgramManager::registerEarlySaveCallback();
        TriggerManager::registerEarlySaveCallback();
        HotkeyManager::registerEarlySaveCallback();
        if (!s_licenseManager) {
            s_licenseManager = new LicenseManager();
            s_licenseManager->initialize();
        }
        if (!s_dskEngine) {
            s_dskEngine = new DskEngine();
            s_dskEngine->initialize();
        }
        obs_frontend_add_event_callback(on_frontend_event, nullptr);
        return true;
    });
}

void obs_module_unload(void)
{
    obs_inputswitcher::safeInvoke("plugin-main::obs_module_unload", []() {
        SourcePreviewWidget::shutdownRenderHub();
        VideoOutputManager::shutdownRenderHub();
        VerticalProgramManager::shutdownRenderHub();

        HotkeyManager::unregisterEarlySaveCallback();
        TriggerManager::unregisterEarlySaveCallback();
        VerticalProgramManager::unregisterEarlySaveCallback();
        AudioBusManager::unregisterEarlySaveCallback();
        InputManager::unregisterEarlySaveCallback();
        obs_frontend_remove_event_callback(on_frontend_event, nullptr);

        if (s_layoutManager) {
            s_layoutManager->shutdown();
            delete s_layoutManager.data();
            s_layoutManager = nullptr;
        }

        if (s_verticalWidget) {
            delete s_verticalWidget.data();
            s_verticalWidget = nullptr;
        }
        if (s_mixerWidget) {
            delete s_mixerWidget.data();
            s_mixerWidget = nullptr;
        }

        if (s_dockWidget) {
            delete s_dockWidget.data();
            s_dockWidget = nullptr;
        }

        auto destroyHostDock = [](QPointer<QDockWidget> &hostDock) {
            if (!hostDock) {
                return;
            }
            if (auto *mw = qobject_cast<QMainWindow *>(hostDock->parentWidget())) {
                mw->removeDockWidget(hostDock.data());
            }
            delete hostDock.data();
            hostDock = nullptr;
        };
        destroyHostDock(s_verticalHostDock);
        destroyHostDock(s_playlistHostDock);
        destroyHostDock(s_mixerHostDock);
        destroyHostDock(s_switcherHostDock);

        if (s_hotkeyManager) {
            s_hotkeyManager->shutdown();
            delete s_hotkeyManager.data();
            s_hotkeyManager = nullptr;
        }

        if (s_midiController) {
            s_midiController->shutdown();
            delete s_midiController.data();
            s_midiController = nullptr;
        }

        if (s_triggerManager) {
            s_triggerManager->shutdown();
            delete s_triggerManager.data();
            s_triggerManager = nullptr;
        }

        if (s_videoOutputManager) {
            s_videoOutputManager->shutdown();
            delete s_videoOutputManager.data();
            s_videoOutputManager = nullptr;
        }
        if (s_multistreamManager) {
            s_multistreamManager->shutdown();
            delete s_multistreamManager.data();
            s_multistreamManager = nullptr;
        }
        if (s_verticalProgramManager) {
            s_verticalProgramManager->shutdown();
            delete s_verticalProgramManager.data();
            s_verticalProgramManager = nullptr;
        }

        if (s_audioBusManager) {
            s_audioBusManager->shutdown();
            delete s_audioBusManager.data();
            s_audioBusManager = nullptr;
        }

        if (s_dskEngine) {
            s_dskEngine->shutdown();
            delete s_dskEngine.data();
            s_dskEngine = nullptr;
        }

        if (s_licenseManager) {
            s_licenseManager->shutdown();
            delete s_licenseManager.data();
            s_licenseManager = nullptr;
        }

        AudioVuMeterWidget::shutdownSharedClock();
        ThemeStyle::shutdown();

        blog(LOG_INFO, "[InputSwitcher] Plugin unloaded");
    });
}
