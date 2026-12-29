cmake_minimum_required(VERSION 3.24)

project(obs-inputswitcher VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Never bake local build/SDK paths (e.g. /var/lib/flatpak/...) into distributed binaries.
set(CMAKE_SKIP_INSTALL_RPATH ON)
set(CMAKE_BUILD_WITH_INSTALL_RPATH OFF)

find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_path(AVFORMAT_INCLUDE_DIR
    NAMES libavformat/avformat.h
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES include
)
find_library(AVFORMAT_LIBRARY
    NAMES avformat
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES lib lib64
)
find_path(AVUTIL_INCLUDE_DIR
    NAMES libavutil/avutil.h
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES include
)
find_library(AVUTIL_LIBRARY
    NAMES avutil
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES lib lib64
)
find_path(AVCODEC_INCLUDE_DIR
    NAMES libavcodec/avcodec.h
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES include
)
find_library(AVCODEC_LIBRARY
    NAMES avcodec
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES lib lib64
)
find_path(SWSCALE_INCLUDE_DIR
    NAMES libswscale/swscale.h
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES include
)
find_library(SWSCALE_LIBRARY
    NAMES swscale
    HINTS ${CMAKE_PREFIX_PATH}
    PATH_SUFFIXES lib lib64
)
if(UNIX AND NOT APPLE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
    pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
endif()

add_library(${PROJECT_NAME} MODULE
    src/plugin-main.cpp
    src/core/AudioBusManager.cpp
    src/core/AudioBusManager.hpp
    src/core/AudioOutputRouter.cpp
    src/core/AudioOutputRouter.hpp
    src/core/DskEngine.cpp
    src/core/DskEngine.hpp
    src/core/GpuMonitor.cpp
    src/core/GpuMonitor.hpp
    src/core/HotkeyManager.cpp
    src/core/HotkeyManager.hpp
    src/core/I18n.hpp
    src/core/InputManager.cpp
    src/core/InputManager.hpp
    src/core/InputLayerManager.cpp
    src/core/InputLayerManager.hpp
    src/core/LicenseGate.hpp
    src/core/LicenseManager.cpp
    src/core/LicenseManager.hpp
    src/core/MediaController.cpp
    src/core/MediaController.hpp
    src/core/MediaProbe.cpp
    src/core/MediaProbe.hpp
    src/core/MidiController.cpp
    src/core/MidiController.hpp
    src/core/MultistreamManager.cpp
    src/core/MultistreamManager.hpp
    src/core/ObsCompat.hpp
    src/core/PlaylistController.cpp
    src/core/PlaylistController.hpp
    src/core/SafeCallback.hpp
    src/core/TriggerManager.cpp
    src/core/TriggerManager.hpp
    src/core/Validation.hpp
    src/core/VerticalProgramManager.cpp
    src/core/VerticalProgramManager.hpp
    src/core/VideoOutputManager.cpp
    src/core/VideoOutputManager.hpp
    src/core/WorkspaceLayoutManager.cpp
    src/core/WorkspaceLayoutManager.hpp
    src/third_party/monocypher/monocypher.c
    src/third_party/monocypher/monocypher.h
    src/third_party/monocypher/monocypher-ed25519.c
    src/third_party/monocypher/monocypher-ed25519.h
    src/ui/AddInputDialog.cpp
    src/ui/AddInputDialog.hpp
    src/ui/AudioRoutingDialog.cpp
    src/ui/AudioRoutingDialog.hpp
    src/ui/AudioVuMeterWidget.cpp
    src/ui/AudioVuMeterWidget.hpp
    src/ui/BottomControlBar.cpp
    src/ui/BottomControlBar.hpp
    src/ui/CenterTransitionPanel.cpp
    src/ui/CenterTransitionPanel.hpp
    src/ui/FloatingDockController.cpp
    src/ui/FloatingDockController.hpp
    src/ui/InputCardWidget.cpp
    src/ui/InputCardWidget.hpp
    src/ui/InputLayersDialog.cpp
    src/ui/InputLayersDialog.hpp
    src/ui/LicenseDialog.cpp
    src/ui/LicenseDialog.hpp
    src/ui/MultistreamDialog.cpp
    src/ui/MultistreamDialog.hpp
    src/ui/ObsEncoderPropsDialog.cpp
    src/ui/ObsEncoderPropsDialog.hpp
    src/ui/PlaylistEditorDialog.cpp
    src/ui/PlaylistEditorDialog.hpp
    src/ui/PreviewSelectionBar.cpp
    src/ui/PreviewSelectionBar.hpp
    src/ui/ShortcutsDialog.cpp
    src/ui/ShortcutsDialog.hpp
    src/ui/SourcePreviewWidget.cpp
    src/ui/SourcePreviewWidget.hpp
    src/ui/SwitcherDock.cpp
    src/ui/SwitcherDock.hpp
    src/ui/ThemeStyle.cpp
    src/ui/ThemeStyle.hpp
    src/ui/TriggerManagerDialog.cpp
    src/ui/TriggerManagerDialog.hpp
    src/ui/VerticalMixerDock.cpp
    src/ui/VerticalMixerDock.hpp
    src/ui/VerticalProgramDock.cpp
    src/ui/VerticalProgramDock.hpp
    src/ui/VerticalSettingsDialog.cpp
    src/ui/VerticalSettingsDialog.hpp
    src/ui/VideoOutputsDialog.cpp
    src/ui/VideoOutputsDialog.hpp
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set_target_properties(${PROJECT_NAME} PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    PLUGIN_NAME="${PROJECT_NAME}"
    PLUGIN_VERSION="${PROJECT_VERSION}"
)

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /W4 /utf-8)
    set_source_files_properties(
        src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c
        PROPERTIES COMPILE_OPTIONS "/W0"
    )
else()
    target_compile_options(${PROJECT_NAME} PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -fstack-protector-strong
        -Wformat
        -Wformat-security
        $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>:-U_FORTIFY_SOURCE>
        $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>:-D_FORTIFY_SOURCE=2>
    )
    set_source_files_properties(
        src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c
        PROPERTIES COMPILE_OPTIONS "-Wno-pedantic;-Wno-sign-conversion"
    )
endif()

if(UNIX AND NOT APPLE)
    target_link_options(${PROJECT_NAME} PRIVATE
        -Wl,-z,relro,-z,now
        -Wl,-z,noexecstack
    )
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE
    OBS::libobs
    OBS::obs-frontend-api
    Qt6::Widgets
)
if(AVFORMAT_INCLUDE_DIR AND AVFORMAT_LIBRARY AND AVUTIL_INCLUDE_DIR AND AVUTIL_LIBRARY)
    target_compile_definitions(${PROJECT_NAME} PRIVATE HAS_FFMPEG_AVFORMAT=1)
    target_include_directories(${PROJECT_NAME} PRIVATE
        ${AVFORMAT_INCLUDE_DIR}
        ${AVUTIL_INCLUDE_DIR}
    )
    target_link_libraries(${PROJECT_NAME} PRIVATE
        ${AVFORMAT_LIBRARY}
        ${AVUTIL_LIBRARY}
    )
endif()
if(AVCODEC_INCLUDE_DIR AND AVCODEC_LIBRARY AND SWSCALE_INCLUDE_DIR AND SWSCALE_LIBRARY)
    target_compile_definitions(${PROJECT_NAME} PRIVATE HAS_FFMPEG_VIDEO_DECODE=1)
    target_include_directories(${PROJECT_NAME} PRIVATE
        ${AVCODEC_INCLUDE_DIR}
        ${SWSCALE_INCLUDE_DIR}
    )
    target_link_libraries(${PROJECT_NAME} PRIVATE
        ${AVCODEC_LIBRARY}
        ${SWSCALE_LIBRARY}
    )
endif()
if(UNIX AND NOT APPLE)
    target_compile_definitions(${PROJECT_NAME} PRIVATE HAS_ALSA_MIDI=1)
    target_link_libraries(${PROJECT_NAME} PRIVATE
        PkgConfig::PULSE
        PkgConfig::ALSA
        ${CMAKE_DL_LIBS}
    )
endif()

if(WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        HAS_WINMM_MIDI=1
        HAS_WASAPI_AUDIO=1
    )
    target_link_libraries(${PROJECT_NAME} PRIVATE
        advapi32
        iphlpapi
        winmm
        ole32
        uuid
        avrt
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|aarch64)$")
        set(OBS_PLUGIN_OS_ARCH "windows-arm64")
    else()
        set(OBS_PLUGIN_OS_ARCH "windows-x64")
    endif()
elseif(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        set(OBS_PLUGIN_OS_ARCH "macos-arm64")
    else()
        set(OBS_PLUGIN_OS_ARCH "macos-x86_64")
    endif()
else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(OBS_PLUGIN_OS_ARCH "linux-aarch64")
    else()
        set(OBS_PLUGIN_OS_ARCH "linux-x86_64")
    endif()
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/data/manifest.json.in"
    "${CMAKE_CURRENT_BINARY_DIR}/data/manifest.json"
    @ONLY
)

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/data/locale"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/data/locale"
        "${CMAKE_CURRENT_BINARY_DIR}/data/locale"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/data/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/data/icons"
        "${CMAKE_CURRENT_BINARY_DIR}/data/icons"
    COMMENT "Copying InputSwitcher locale and icon files to build directory"
)

include(GNUInstallDirs)

if(WIN32)
    set(_obs_default_layout "windows-v33")
else()
    set(_obs_default_layout "system-v33")
endif()

set(OBS_INSTALL_LAYOUT "${_obs_default_layout}" CACHE STRING
    "Install layout: system-v33 | system-v32 | flatpak-ext-v33 | flatpak-ext-v32 | user-legacy | windows-v33"
)
set_property(CACHE OBS_INSTALL_LAYOUT PROPERTY STRINGS
    system-v33 system-v32 flatpak-ext-v33 flatpak-ext-v32 user-legacy windows-v33
)

option(OBS_USER_PLUGIN_LAYOUT
    "Deprecated alias for OBS_INSTALL_LAYOUT=user-legacy"
    OFF
)
if(OBS_USER_PLUGIN_LAYOUT)
    set(OBS_INSTALL_LAYOUT "user-legacy")
endif()

if(OBS_INSTALL_LAYOUT STREQUAL "system-v33")
    set(_obs_lib_dest "${CMAKE_INSTALL_LIBDIR}/obs-modules/plugins")
    set(_obs_bin_dest "${CMAKE_INSTALL_BINDIR}")
    set(_obs_data_dest "${CMAKE_INSTALL_DATAROOTDIR}/obs/obs-modules/plugins/${PROJECT_NAME}")
elseif(OBS_INSTALL_LAYOUT STREQUAL "system-v32")
    set(_obs_lib_dest "${CMAKE_INSTALL_LIBDIR}/obs-plugins")
    set(_obs_bin_dest "${CMAKE_INSTALL_BINDIR}")
    set(_obs_data_dest "${CMAKE_INSTALL_DATAROOTDIR}/obs/obs-plugins/${PROJECT_NAME}")
elseif(OBS_INSTALL_LAYOUT STREQUAL "flatpak-ext-v33")
    set(_obs_lib_dest "lib/obs-modules/plugins")
    set(_obs_bin_dest "bin")
    set(_obs_data_dest "share/obs/obs-modules/plugins/${PROJECT_NAME}")
elseif(OBS_INSTALL_LAYOUT STREQUAL "flatpak-ext-v32")
    set(_obs_lib_dest "lib/obs-plugins")
    set(_obs_bin_dest "bin")
    set(_obs_data_dest "share/obs/obs-plugins/${PROJECT_NAME}")
elseif(OBS_INSTALL_LAYOUT STREQUAL "user-legacy")
    set(_obs_lib_dest "bin/64bit")
    set(_obs_bin_dest "bin/64bit")
    set(_obs_data_dest "data")
elseif(OBS_INSTALL_LAYOUT STREQUAL "windows-v33")
    set(_obs_lib_dest ".")
    set(_obs_bin_dest ".")
    set(_obs_data_dest "data")
else()
    message(FATAL_ERROR "Unsupported OBS_INSTALL_LAYOUT: '${OBS_INSTALL_LAYOUT}'")
endif()

install(TARGETS ${PROJECT_NAME}
    LIBRARY DESTINATION "${_obs_lib_dest}"
    RUNTIME DESTINATION "${_obs_bin_dest}"
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/data/manifest.json"
    DESTINATION "${_obs_data_dest}"
)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/locale/"
    DESTINATION "${_obs_data_dest}/locale"
    FILES_MATCHING PATTERN "*.ini"
)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/"
    DESTINATION "${_obs_data_dest}/icons"
    FILES_MATCHING PATTERN "*.png"
)

set(CPACK_PACKAGE_NAME "${PROJECT_NAME}")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VENDOR "InputSwitcher")
set(CPACK_PACKAGE_CONTACT "InputSwitcher <support@inputswitcher.app>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Input-centered live production switcher plugin for OBS Studio"
)
# Official OBS PPA obs-studio bundles libobs.so.0 inside obs-studio and sets Conflicts: libobs0,
# whereas Ubuntu universe splits libobs0t64. Disable shlibdeps so one .deb installs cleanly on both.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS OFF)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "video")

if(OBS_INSTALL_LAYOUT STREQUAL "system-v33")
    set(_obs_default_deb_depends
        "obs-studio (>= 33.0), libqt6widgets6t64 | libqt6widgets6, libpulse0, libasound2t64 | libasound2"
    )
else()
    set(_obs_default_deb_depends
        "obs-studio (>= 32.0), obs-studio (<< 33.0~), libqt6widgets6t64 | libqt6widgets6, libpulse0, libasound2t64 | libasound2, libavformat60, libavcodec60, libavutil58, libswscale7"
    )
endif()
set(OBS_DEB_DEPENDS "${_obs_default_deb_depends}" CACHE STRING
    "Debian package Depends line for obs-studio version constraint"
)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "${OBS_DEB_DEPENDS}")

if(WIN32)
    set(CPACK_GENERATOR "ZIP")
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
    set(CPACK_PACKAGE_FILE_NAME "${PROJECT_NAME}-${PROJECT_VERSION}-${OBS_PLUGIN_OS_ARCH}")
endif()

include(CPack)

option(INPUTSWITCHER_BUILD_TESTS "Build automated C++ unit and headless Qt UI tests" OFF)
if(INPUTSWITCHER_BUILD_TESTS)
    enable_testing()

    add_executable(test_core_unit
        tests/test_core_unit.cpp
        src/core/GpuMonitor.cpp
        src/core/GpuMonitor.hpp
        src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c
    )
    target_include_directories(test_core_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_core_unit PRIVATE OBS::libobs Qt6::Core)
    if(UNIX AND NOT APPLE)
        target_link_libraries(test_core_unit PRIVATE ${CMAKE_DL_LIBS})
    endif()
    if(WIN32)
        target_compile_definitions(test_core_unit PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(test_core_unit PRIVATE advapi32 iphlpapi ole32 uuid)
    endif()
    set_source_files_properties(
        src/third_party/monocypher/monocypher.c
        src/third_party/monocypher/monocypher-ed25519.c
        PROPERTIES COMPILE_OPTIONS "-Wno-pedantic;-Wno-sign-conversion"
    )
    add_test(NAME core_unit COMMAND test_core_unit)

    add_executable(test_ui_headless
        tests/test_ui_headless.cpp
        src/ui/ThemeStyle.cpp
        src/ui/ThemeStyle.hpp
    )
    target_include_directories(test_ui_headless PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ui_headless PRIVATE OBS::libobs OBS::obs-frontend-api Qt6::Widgets)
    add_test(NAME ui_headless COMMAND test_ui_headless)
    set_tests_properties(ui_headless PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
