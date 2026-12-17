cmake_minimum_required(VERSION 3.20)

project(anispaper LANGUAGES C CXX)

include(CTest)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(XRANDR REQUIRED IMPORTED_TARGET xrandr)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(PROBE_PROTOCOL ${CMAKE_CURRENT_SOURCE_DIR}/src/probe/protocols/wlr-layer-shell-unstable-v1.xml)
set(PROBE_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(PROBE_PROTOCOL_HEADER ${PROBE_GENERATED_DIR}/wlr-layer-shell-unstable-v1-client-protocol.h)
set(PROBE_PROTOCOL_CODE ${PROBE_GENERATED_DIR}/wlr-layer-shell-unstable-v1-protocol.c)
set(VIEWPORTER_PROTOCOL ${CMAKE_CURRENT_SOURCE_DIR}/src/probe/protocols/viewporter.xml)
set(VIEWPORTER_PROTOCOL_HEADER ${PROBE_GENERATED_DIR}/viewporter-client-protocol.h)
set(VIEWPORTER_PROTOCOL_CODE ${PROBE_GENERATED_DIR}/viewporter-protocol.c)
set(OUTPUT_ORDER_PROTOCOL ${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/protocols/kde-output-order-v1.xml)
set(OUTPUT_ORDER_HEADER ${PROBE_GENERATED_DIR}/kde-output-order-v1-client-protocol.h)
set(OUTPUT_ORDER_CODE ${PROBE_GENERATED_DIR}/kde-output-order-v1-protocol.c)

add_custom_command(
    OUTPUT ${PROBE_PROTOCOL_HEADER} ${PROBE_PROTOCOL_CODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
    COMMAND ${WAYLAND_SCANNER} client-header ${PROBE_PROTOCOL} ${PROBE_PROTOCOL_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${PROBE_PROTOCOL} ${PROBE_PROTOCOL_CODE}
    DEPENDS ${PROBE_PROTOCOL}
    VERBATIM
)
add_custom_command(
    OUTPUT ${VIEWPORTER_PROTOCOL_HEADER} ${VIEWPORTER_PROTOCOL_CODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
    COMMAND ${WAYLAND_SCANNER} client-header ${VIEWPORTER_PROTOCOL} ${VIEWPORTER_PROTOCOL_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${VIEWPORTER_PROTOCOL} ${VIEWPORTER_PROTOCOL_CODE}
    DEPENDS ${VIEWPORTER_PROTOCOL}
    VERBATIM
)
add_custom_command(
    OUTPUT ${OUTPUT_ORDER_HEADER} ${OUTPUT_ORDER_CODE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
    COMMAND ${WAYLAND_SCANNER} client-header ${OUTPUT_ORDER_PROTOCOL} ${OUTPUT_ORDER_HEADER}
    COMMAND ${WAYLAND_SCANNER} private-code ${OUTPUT_ORDER_PROTOCOL} ${OUTPUT_ORDER_CODE}
    DEPENDS ${OUTPUT_ORDER_PROTOCOL}
    VERBATIM
)

add_executable(anispaper-layer-shell-probe
    src/probe/main.cpp
    src/probe/protocols/xdg-popup-stub.c
    ${PROBE_PROTOCOL_CODE}
    ${PROBE_PROTOCOL_HEADER}
)
set_source_files_properties(${PROBE_PROTOCOL_CODE} PROPERTIES GENERATED TRUE)
target_compile_features(anispaper-layer-shell-probe PRIVATE cxx_std_20)
target_include_directories(anispaper-layer-shell-probe PRIVATE ${PROBE_GENERATED_DIR})
target_link_libraries(anispaper-layer-shell-probe PRIVATE PkgConfig::WAYLAND_CLIENT)
target_compile_options(anispaper-layer-shell-probe PRIVATE -Wall -Wextra -Wpedantic)

# Zero-Qt wlr-layer-shell background presenter for Hyprland, Sway, Niri, River,
# Labwc, and Wayfire.  Reads frames straight from /dev/shm/anispaper-<OUTPUT>.
add_executable(anis-paper-layer
    src/layer_shell/main.cpp
    src/probe/protocols/xdg-popup-stub.c
    ${PROBE_PROTOCOL_CODE}
    ${PROBE_PROTOCOL_HEADER}
    ${VIEWPORTER_PROTOCOL_CODE}
    ${VIEWPORTER_PROTOCOL_HEADER}
)
set_source_files_properties(${VIEWPORTER_PROTOCOL_CODE} PROPERTIES GENERATED TRUE)
target_compile_features(anis-paper-layer PRIVATE cxx_std_20)
target_include_directories(anis-paper-layer PRIVATE ${PROBE_GENERATED_DIR})
target_link_libraries(anis-paper-layer PRIVATE PkgConfig::WAYLAND_CLIENT)
target_compile_options(anis-paper-layer PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(anis-paper-layer PROPERTIES AUTOMOC OFF AUTORCC OFF)

find_package(Threads REQUIRED)
find_package(Qt6 6.2 REQUIRED COMPONENTS Core Network Gui Widgets WebEngineCore WebEngineWidgets WebChannel Quick Qml QuickControls2 DBus)
find_package(KF6Auth 6.0 QUIET)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
pkg_check_modules(LIBVA QUIET IMPORTED_TARGET libva libva-drm)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Dedicated, zero-Qt, zero-OpenGL, zero-libmpv video wallpaper renderer child.
# Uses FFmpeg + VA-API DRM hardware decode/VPP (with clean software fallback)
# writing RGBA8888 directly into POSIX SHM.
add_executable(anis-paper-video-engine
    src/video_engine/main.cpp
)
target_compile_features(anis-paper-video-engine PRIVATE cxx_std_20)
target_link_libraries(anis-paper-video-engine PRIVATE
    PkgConfig::FFMPEG
    PkgConfig::JPEG
    Threads::Threads
    ${CMAKE_DL_LIBS}
)
if(LIBVA_FOUND)
  target_link_libraries(anis-paper-video-engine PRIVATE PkgConfig::LIBVA)
  target_compile_definitions(anis-paper-video-engine PRIVATE ANISPAPER_HAVE_VAAPI=1)
endif()
target_compile_options(anis-paper-video-engine PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(anis-paper-video-engine PROPERTIES AUTOMOC OFF AUTORCC OFF)

# Offscreen Wallpaper Engine scene renderer child (vendored engine).  The
# child runs in its own process so scene parsing/shaders/GL never touch the
# daemon or plasmashell.
option(ANISPAPER_ENABLE_SCENE_ENGINE "Build the offscreen scene wallpaper engine child" ON)
if(ANISPAPER_ENABLE_SCENE_ENGINE)
  set(GLFW_BUILD_X11 ON CACHE BOOL "" FORCE)
  set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  # kissfft re-enables BUILD_SHARED_LIBS internally unless KISSFFT_STATIC is
  # set; keep the scene engine child fully self-contained.
  set(KISSFFT_STATIC ON CACHE BOOL "" FORCE)
  set(KISSFFT_TEST OFF CACHE BOOL "" FORCE)
  set(KISSFFT_TOOLS OFF CACHE BOOL "" FORCE)
  set(KISSFFT_PKGCONFIG OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/glfw EXCLUDE_FROM_ALL)
  add_subdirectory(third_party/linux-wallpaperengine EXCLUDE_FROM_ALL)
  add_executable(anis-paper-scene-engine src/scene_engine/main.cpp)
  target_compile_features(anis-paper-scene-engine PRIVATE cxx_std_20)
  # The engine registers its GLFW driver through __attribute__((constructor)),
  # which a static library would drop when no symbol is referenced.
  target_link_libraries(anis-paper-scene-engine PRIVATE
      -Wl,--whole-archive wallpaperengine-core -Wl,--no-whole-archive
      PkgConfig::JPEG)
endif()

add_library(anispaper-bridge STATIC
    src/bridge/frame_protocol.h
    src/bridge/frame_bridge.h
    src/bridge/frame_bridge.cpp
)
target_compile_features(anispaper-bridge PUBLIC cxx_std_20)
target_link_libraries(anispaper-bridge PUBLIC Qt6::Core Qt6::Gui)
target_compile_options(anispaper-bridge PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(anispaper-bridge PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Dedicated web wallpaper worker so Chromium/QtWebEngine is never linked into
# anis-paperd or loaded during video/scene playback.
add_executable(anis-paper-web-engine
    src/renderers/web_engine_main.cpp
    src/common/wayland_monitor.h
    src/common/wayland_monitor.cpp
    src/renderers/renderer.h
    src/renderers/shm_frame_transport.h
    src/renderers/shm_frame_transport.cpp
    src/renderers/static_image_renderer.h
    src/renderers/static_image_renderer.cpp
    src/renderers/web_renderer.h
    src/renderers/web_renderer.cpp
    src/renderers/renderer_child.h
    src/renderers/renderer_child.cpp
)
target_compile_features(anis-paper-web-engine PRIVATE cxx_std_20)
target_link_libraries(anis-paper-web-engine PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::WebEngineCore
    Qt6::WebEngineWidgets
    Qt6::WebChannel
    anispaper-bridge
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XRANDR
    PkgConfig::X11
)
target_compile_options(anis-paper-web-engine PRIVATE -Wall -Wextra -Wpedantic)

add_executable(anis-paperd
    src/daemon/main.cpp
    src/daemon/compositor_backend.h
    src/daemon/compositor_backend.cpp
    src/daemon/hyprland_occlusion_watcher.h
    src/daemon/hyprland_occlusion_watcher.cpp
    src/daemon/plasma_login_manager.h
    src/daemon/plasma_login_manager.cpp
    src/daemon/plasma_login_wallpaper.h
    src/daemon/plasma_login_wallpaper.cpp
    src/daemon/plasma_wallpaper_activator.h
    src/daemon/plasma_wallpaper_activator.cpp
    src/common/gpu_vendor.h
    src/common/gpu_vendor.cpp
    src/common/wayland_monitor.h
    src/common/wayland_monitor.cpp
    src/renderers/renderer.h
    src/renderers/static_image_renderer.h
    src/renderers/static_image_renderer.cpp
    src/renderers/scene_renderer.h
    src/renderers/scene_renderer.cpp
    src/renderers/isolated_renderer.h
    src/renderers/isolated_renderer.cpp
    src/renderers/renderer_manager.h
    src/renderers/renderer_manager.cpp
    src/renderers/renderer_child.h
    src/renderers/child_launcher.h
    src/renderers/child_launcher.cpp
)
target_compile_features(anis-paperd PRIVATE cxx_std_20)
target_link_libraries(anis-paperd PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::DBus
    Qt6::Gui
    anispaper-bridge
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XRANDR
    PkgConfig::X11
)
target_compile_definitions(anis-paperd PRIVATE
    ANISPAPER_BUILD_BIN_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    ANISPAPER_INSTALL_BIN_DIR="${CMAKE_INSTALL_PREFIX}/bin"
    ANISPAPER_INSTALL_DATA_DIR="${CMAKE_INSTALL_PREFIX}/share"
)
if(KF6Auth_FOUND)
  target_link_libraries(anis-paperd PRIVATE KF6::AuthCore)
  target_compile_definitions(anis-paperd PRIVATE ANISPAPER_HAVE_KF6AUTH=1)
endif()
target_compile_options(anis-paperd PRIVATE -Wall -Wextra -Wpedantic)

add_executable(anispaper-plasma-output-map
    src/daemon/plasma_output_map_helper.cpp
    src/daemon/plasma_wallpaper_activator.h
    src/daemon/plasma_wallpaper_activator.cpp
    ${OUTPUT_ORDER_CODE}
    ${OUTPUT_ORDER_HEADER})
set_source_files_properties(${OUTPUT_ORDER_CODE} PROPERTIES GENERATED TRUE)
target_compile_features(anispaper-plasma-output-map PRIVATE cxx_std_20)
target_include_directories(anispaper-plasma-output-map PRIVATE ${PROBE_GENERATED_DIR})
target_link_libraries(anispaper-plasma-output-map PRIVATE Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
target_compile_options(anispaper-plasma-output-map PRIVATE -Wall -Wextra -Wpedantic)
add_dependencies(anis-paperd anispaper-plasma-output-map anis-paper-video-engine anis-paper-web-engine anis-paper-layer)

add_executable(anis-paper-ui
    src/ui/main.cpp
    src/ui/rpc_client.h
    src/ui/rpc_client.cpp
    src/ui/catalog_model.h
    src/ui/catalog_model.cpp
    src/ui/anispaper-ui.qrc
)
target_compile_features(anis-paper-ui PRIVATE cxx_std_20)
target_link_libraries(anis-paper-ui PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Widgets
    Qt6::WebEngineWidgets
    Qt6::WebChannel
)
target_compile_options(anis-paper-ui PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(anis-paper-ui PRIVATE
    ANISPAPER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# This QML extension registers image://anispaper on the Plasma wallpaper
# engine. Keep its build-tree layout identical to the installed local module
# so the dummy QQuickView test exercises the real dynamic plugin.
set(ANISPAPER_FRAME_QML_BUILD_DIR
    ${CMAKE_CURRENT_BINARY_DIR}/qml/org/anispaper/frame)
file(MAKE_DIRECTORY ${ANISPAPER_FRAME_QML_BUILD_DIR})
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/plasma/org.anispaper.frame/contents/ui/org/anispaper/frame/qmldir
    ${ANISPAPER_FRAME_QML_BUILD_DIR}/qmldir
    COPYONLY)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/plasma/org.anispaper.frame/contents/ui/org/anispaper/frame/FrameBridgeSupport.qml
    ${ANISPAPER_FRAME_QML_BUILD_DIR}/FrameBridgeSupport.qml
    COPYONLY)
add_library(anispaperframeprovider MODULE
    src/plasma/frame_image_provider.h
    src/plasma/frame_image_provider.cpp
    src/plasma/anispaper_frame_plugin.cpp
)
target_compile_features(anispaperframeprovider PRIVATE cxx_std_20)
target_link_libraries(anispaperframeprovider PRIVATE anispaper-bridge Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml)
target_compile_options(anispaperframeprovider PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(anispaperframeprovider PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${ANISPAPER_FRAME_QML_BUILD_DIR}
    RUNTIME_OUTPUT_DIRECTORY ${ANISPAPER_FRAME_QML_BUILD_DIR}
)

install(TARGETS anis-paperd anis-paper-video-engine anis-paper-web-engine anis-paper-layer anispaper-plasma-output-map anis-paper-ui RUNTIME DESTINATION bin)
install(FILES packaging/applications/org.anispaper.ui.desktop DESTINATION share/applications)
install(FILES packaging/plasma/AnisStarlight.colors DESTINATION share/color-schemes)
if(ANISPAPER_ENABLE_SCENE_ENGINE)
  install(TARGETS anis-paper-scene-engine RUNTIME DESTINATION bin)
endif()
install(PROGRAMS tools/sddm/anispaper-sddm-install
        DESTINATION libexec/anispaper)
install(PROGRAMS packaging/systemd/anis-paperd-session-wrapper
        DESTINATION libexec/anispaper)
install(FILES assets/anispaper/fallback.jpg DESTINATION share/anispaper)
install(FILES assets/anis-star.png DESTINATION share/icons/hicolor/256x256/apps)
install(TARGETS anispaperframeprovider
    LIBRARY DESTINATION share/plasma/wallpapers/org.anispaper.frame/contents/ui/org/anispaper/frame
    RUNTIME DESTINATION share/plasma/wallpapers/org.anispaper.frame/contents/ui/org/anispaper/frame)
install(FILES
    packaging/plasma/org.anispaper.frame/metadata.desktop
    packaging/plasma/org.anispaper.frame/metadata.json
    DESTINATION share/plasma/wallpapers/org.anispaper.frame)
install(FILES
    packaging/plasma/org.anispaper.frame/contents/config/main.xml
    DESTINATION share/plasma/wallpapers/org.anispaper.frame/contents/config)
install(FILES
    packaging/plasma/org.anispaper.frame/contents/ui/main.qml
    DESTINATION share/plasma/wallpapers/org.anispaper.frame/contents/ui)
install(FILES
    packaging/plasma/org.anispaper.frame/contents/ui/org/anispaper/frame/qmldir
    packaging/plasma/org.anispaper.frame/contents/ui/org/anispaper/frame/FrameBridgeSupport.qml
    DESTINATION share/plasma/wallpapers/org.anispaper.frame/contents/ui/org/anispaper/frame)
# KWin script: reports fullscreen/maximized windows to the daemon over D-Bus so
# occluded wallpapers can pause.  KWin exposes no window-state protocol to
# ordinary Wayland clients, so this has to run inside the compositor.  The user
# still has to enable it once (System Settings > Window Management > KWin
# Scripts, or kwriteconfig6 --file kwinrc --group Plugins --key
# anispaper-fullscreenEnabled true).
install(FILES packaging/kwin/anispaper-fullscreen/metadata.json
    DESTINATION share/kwin/scripts/anispaper-fullscreen)
install(FILES packaging/kwin/anispaper-fullscreen/contents/code/main.js
    DESTINATION share/kwin/scripts/anispaper-fullscreen/contents/code)
# Name the user unit following the XDG/systemd app-<desktop-id>.service
# convention so KDE Plasma System Monitor (libksysguard ApplicationDataModel)
# groups anis-paperd and all renderer children under "AnisPaper" with the
# anis-star icon from org.anispaper.ui.desktop.  Alias=anispaper.service keeps
# all existing systemctl/journalctl commands working.
configure_file(packaging/systemd/anispaper.service.in app-org.anispaper.ui.service @ONLY)
# User units are discovered under $XDG_DATA_HOME/systemd/user.  With
# --prefix ~/.local this expands to ~/.local/share/systemd/user, not lib/.
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/app-org.anispaper.ui.service DESTINATION share/systemd/user)
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME sddm_helper
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/sddm_helper_test.py)
  add_test(NAME plasma_output_map_env_contract
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/plasma_output_map_env_contract.py
              ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME session_wrapper
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/session_wrapper_test.py)
  add_executable(anispaper-plasma-login-manager-test
      tests/plasma_login_manager_test.cpp
      src/daemon/plasma_login_manager.h
      src/daemon/plasma_login_manager.cpp)
  target_compile_features(anispaper-plasma-login-manager-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-plasma-login-manager-test PRIVATE Qt6::Core)
  target_compile_options(anispaper-plasma-login-manager-test PRIVATE -Wall -Wextra -Wpedantic)
  # The repository's FUSE-backed workspace is mounted noexec for direct test
  # binaries.  Running through the native ELF loader preserves the same test
  # process and also works on ordinary executable filesystems.
  find_program(ANISPAPER_ELF_LOADER NAMES ld-linux-x86-64.so.2
      PATHS /lib64 /lib NO_DEFAULT_PATH)
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME plasma_login_manager
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-plasma-login-manager-test>)
  else()
    add_test(NAME plasma_login_manager
        COMMAND $<TARGET_FILE:anispaper-plasma-login-manager-test>)
  endif()
  add_executable(anispaper-static-image-test
      tests/static_image_renderer_test.cpp
      src/renderers/renderer.h
      src/renderers/static_image_renderer.h
      src/renderers/static_image_renderer.cpp)
  target_compile_features(anispaper-static-image-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-static-image-test PRIVATE Qt6::Core Qt6::Gui)
  target_compile_options(anispaper-static-image-test PRIVATE -Wall -Wextra -Wpedantic)
  add_test(NAME static_image_renderer
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/static_image_renderer_test.py
              $<TARGET_FILE:anispaper-static-image-test>)
  add_executable(anispaper-scene-transport-bridge-test
      tests/scene_transport_bridge_test.cpp)
  # Keep the deterministic mid-copy hook out of the bridge linked by the
  # daemon and Plasma provider.  This test-only library has the identical
  # public ABI, with instrumentation compiled solely for this executable.
  add_library(anispaper-bridge-test STATIC
      src/bridge/frame_protocol.h
      src/bridge/frame_bridge.h
      src/bridge/frame_bridge.cpp)
  target_compile_features(anispaper-bridge-test PUBLIC cxx_std_20)
  target_link_libraries(anispaper-bridge-test PUBLIC Qt6::Core Qt6::Gui)
  target_compile_definitions(anispaper-bridge-test PRIVATE ANISPAPER_BRIDGE_TESTING=1)
  target_compile_options(anispaper-bridge-test PRIVATE -Wall -Wextra -Wpedantic)
  set_target_properties(anispaper-bridge-test PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_features(anispaper-scene-transport-bridge-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-scene-transport-bridge-test PRIVATE anispaper-bridge-test Qt6::Core Qt6::Gui)
  target_compile_definitions(anispaper-scene-transport-bridge-test PRIVATE ANISPAPER_BRIDGE_TESTING=1)
  target_compile_options(anispaper-scene-transport-bridge-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME scene_transport_bridge
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-scene-transport-bridge-test>)
  else()
    add_test(NAME scene_transport_bridge
        COMMAND $<TARGET_FILE:anispaper-scene-transport-bridge-test>)
  endif()
  add_executable(anispaper-isolated-renderer-cleanup-test
      tests/isolated_renderer_cleanup_test.cpp
      src/renderers/renderer.h
      src/renderers/isolated_renderer.h
      src/renderers/isolated_renderer.cpp
      src/renderers/child_launcher.h
      src/renderers/child_launcher.cpp
      src/common/wayland_monitor.h
      src/common/wayland_monitor.cpp)
  target_compile_features(anispaper-isolated-renderer-cleanup-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-isolated-renderer-cleanup-test PRIVATE
      anispaper-bridge Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
  target_compile_definitions(anispaper-isolated-renderer-cleanup-test PRIVATE
      ANISPAPER_ISOLATED_RENDERER_TESTING=1)
  target_compile_options(anispaper-isolated-renderer-cleanup-test PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(anispaper-scene-session-recovery-test
      tests/scene_session_recovery_test.cpp
      src/renderers/renderer.h
      src/renderers/isolated_renderer.h src/renderers/isolated_renderer.cpp
      src/renderers/child_launcher.h src/renderers/child_launcher.cpp
      src/renderers/renderer_manager.h src/renderers/renderer_manager.cpp
      src/renderers/scene_renderer.h src/renderers/scene_renderer.cpp
      src/renderers/static_image_renderer.h src/renderers/static_image_renderer.cpp
      src/common/wayland_monitor.h src/common/wayland_monitor.cpp)
  target_compile_features(anispaper-scene-session-recovery-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-scene-session-recovery-test PRIVATE
      anispaper-bridge Qt6::Core Qt6::Gui Qt6::DBus PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
  find_program(ANISPAPER_DBUS_RUN_SESSION dbus-run-session)
  if(ANISPAPER_DBUS_RUN_SESSION)
    if(ANISPAPER_ELF_LOADER)
      add_test(NAME scene_session_recovery COMMAND ${ANISPAPER_DBUS_RUN_SESSION} --
          ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-scene-session-recovery-test>)
    else()
      add_test(NAME scene_session_recovery COMMAND ${ANISPAPER_DBUS_RUN_SESSION} --
          $<TARGET_FILE:anispaper-scene-session-recovery-test>)
    endif()
    set_tests_properties(scene_session_recovery PROPERTIES TIMEOUT 60)
  endif()
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME isolated_renderer_cleanup
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-isolated-renderer-cleanup-test>)
  else()
    add_test(NAME isolated_renderer_cleanup
        COMMAND $<TARGET_FILE:anispaper-isolated-renderer-cleanup-test>)
  endif()
  add_executable(anispaper-plasma-wallpaper-activator-test
      tests/plasma_wallpaper_activator_test.cpp
      src/daemon/plasma_wallpaper_activator.h
      src/daemon/plasma_wallpaper_activator.cpp)
  target_compile_features(anispaper-plasma-wallpaper-activator-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-plasma-wallpaper-activator-test PRIVATE Qt6::Core Qt6::DBus)
  target_compile_options(anispaper-plasma-wallpaper-activator-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME plasma_wallpaper_activator
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-plasma-wallpaper-activator-test>)
  else()
    add_test(NAME plasma_wallpaper_activator
        COMMAND $<TARGET_FILE:anispaper-plasma-wallpaper-activator-test>)
  endif()
  add_executable(anispaper-gpu-vendor-test
      tests/gpu_vendor_test.cpp
      src/common/gpu_vendor.h
      src/common/gpu_vendor.cpp)
  target_compile_features(anispaper-gpu-vendor-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-gpu-vendor-test PRIVATE Qt6::Core)
  target_compile_options(anispaper-gpu-vendor-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME gpu_vendor
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-gpu-vendor-test>)
  else()
    add_test(NAME gpu_vendor
        COMMAND $<TARGET_FILE:anispaper-gpu-vendor-test>)
    endif()
    add_executable(anispaper-wallpaper-properties-test
        tests/wallpaper_properties_test.cpp
        src/renderers/wallpaper_properties.h)
    target_compile_features(anispaper-wallpaper-properties-test PRIVATE cxx_std_20)
    target_link_libraries(anispaper-wallpaper-properties-test PRIVATE Qt6::Core)
    target_compile_options(anispaper-wallpaper-properties-test PRIVATE -Wall -Wextra -Wpedantic)
    if(ANISPAPER_ELF_LOADER)
      add_test(NAME wallpaper_properties
          COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-wallpaper-properties-test>)
    else()
      add_test(NAME wallpaper_properties
          COMMAND $<TARGET_FILE:anispaper-wallpaper-properties-test>)
    endif()
  add_test(NAME f1_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f1_integration.py $<TARGET_FILE:anis-paperd>)
  set_tests_properties(f1_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME f2_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f2_integration.py $<TARGET_FILE:anis-paperd>)
  set_tests_properties(f2_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME f2_renderer_child COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f2_renderer_child.py $<TARGET_FILE:anis-paperd>)
  set_tests_properties(f2_renderer_child PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(anispaper-f3-plugin-smoke tests/f3_plugin_smoke.cpp)
  target_compile_features(anispaper-f3-plugin-smoke PRIVATE cxx_std_20)
  target_link_libraries(anispaper-f3-plugin-smoke PRIVATE anispaper-bridge Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml)
  target_compile_definitions(anispaper-f3-plugin-smoke PRIVATE
      ANISPAPER_FRAME_QML_IMPORT_PATH="${CMAKE_CURRENT_BINARY_DIR}/qml"
      ANISPAPER_FRAME_QML_SOURCE_DIR="${ANISPAPER_FRAME_QML_BUILD_DIR}")
  target_compile_options(anispaper-f3-plugin-smoke PRIVATE -Wall -Wextra -Wpedantic)
  add_dependencies(anispaper-f3-plugin-smoke anispaperframeprovider)
  add_test(NAME f3_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f3_integration.py $<TARGET_FILE:anis-paperd> $<TARGET_FILE:anispaper-f3-plugin-smoke>)
  set_tests_properties(f3_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME f4_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/f4_integration.py $<TARGET_FILE:anis-paperd>)
  set_tests_properties(f4_integration PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME audio_fps_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/audio_fps_contract.py)
  add_test(NAME web_sandbox_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/web_sandbox_contract.py)
  add_test(NAME ui_preview_cards_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_preview_cards_contract.py)
  add_test(NAME game_pause_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/game_pause_contract.py)
  add_test(NAME gaming_blacklist_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/gaming_blacklist_contract.py)
  add_test(NAME signal_shutdown_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/signal_shutdown_contract.py)
  add_test(NAME occlusion_pause COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/occlusion_pause_test.py)
  add_test(NAME scene_framing_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/scene_framing_contract.py)
  add_test(NAME runtime_optimizations_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/runtime_optimizations_contract.py)
  if(ANISPAPER_ENABLE_SCENE_ENGINE)
    add_executable(anispaper-scene-framing-test
        tests/scene_framing_test.cpp
        third_party/linux-wallpaperengine/src/WallpaperEngine/Logging/Log.cpp
        third_party/linux-wallpaperengine/src/WallpaperEngine/Render/WallpaperState.cpp)
    target_compile_features(anispaper-scene-framing-test PRIVATE cxx_std_20)
    target_include_directories(anispaper-scene-framing-test PRIVATE
        third_party/linux-wallpaperengine/src
        third_party/glfw/include)
    if(ANISPAPER_ELF_LOADER)
      add_test(NAME scene_framing
          COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-scene-framing-test>)
    else()
      add_test(NAME scene_framing
          COMMAND $<TARGET_FILE:anispaper-scene-framing-test>)
    endif()
  endif()
  add_test(NAME video_engine_memory COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/video_engine_memory_test.py $<TARGET_FILE:anis-paperd> $<TARGET_FILE:anis-paper-video-engine>)

  add_executable(anispaper-hyprland-backend-test
      tests/hyprland_backend_test.cpp
      src/daemon/compositor_backend.h
      src/daemon/compositor_backend.cpp
      src/daemon/hyprland_occlusion_watcher.h
      src/daemon/hyprland_occlusion_watcher.cpp
      src/common/wayland_monitor.h
      src/common/wayland_monitor.cpp)
  target_compile_features(anispaper-hyprland-backend-test PRIVATE cxx_std_20)
  target_link_libraries(anispaper-hyprland-backend-test PRIVATE
      Qt6::Core Qt6::Network PkgConfig::WAYLAND_CLIENT PkgConfig::XRANDR PkgConfig::X11)
  target_compile_options(anispaper-hyprland-backend-test PRIVATE -Wall -Wextra -Wpedantic)
  if(ANISPAPER_ELF_LOADER)
    add_test(NAME hyprland_backend
        COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-hyprland-backend-test>)
  else()
    add_test(NAME hyprland_backend
        COMMAND $<TARGET_FILE:anispaper-hyprland-backend-test>)
  endif()

  pkg_check_modules(WAYLAND_SERVER QUIET IMPORTED_TARGET wayland-server)
  if(WAYLAND_SERVER_FOUND)
    set(PROBE_SERVER_HEADER ${PROBE_GENERATED_DIR}/wlr-layer-shell-unstable-v1-server-protocol.h)
    set(VIEWPORTER_SERVER_HEADER ${PROBE_GENERATED_DIR}/viewporter-server-protocol.h)
    add_custom_command(
        OUTPUT ${PROBE_SERVER_HEADER}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
        COMMAND ${WAYLAND_SCANNER} server-header ${PROBE_PROTOCOL} ${PROBE_SERVER_HEADER}
        DEPENDS ${PROBE_PROTOCOL}
        VERBATIM
    )
    add_custom_command(
        OUTPUT ${VIEWPORTER_SERVER_HEADER}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PROBE_GENERATED_DIR}
        COMMAND ${WAYLAND_SCANNER} server-header ${VIEWPORTER_PROTOCOL} ${VIEWPORTER_SERVER_HEADER}
        DEPENDS ${VIEWPORTER_PROTOCOL}
        VERBATIM
    )
    add_executable(anispaper-layer-shell-e2e-test
        tests/layer_shell_e2e_test.cpp
        src/probe/protocols/xdg-popup-stub.c
        ${PROBE_PROTOCOL_CODE}
        ${PROBE_SERVER_HEADER}
        ${VIEWPORTER_PROTOCOL_CODE}
        ${VIEWPORTER_SERVER_HEADER})
    target_compile_features(anispaper-layer-shell-e2e-test PRIVATE cxx_std_20)
    target_include_directories(anispaper-layer-shell-e2e-test PRIVATE ${PROBE_GENERATED_DIR})
    target_link_libraries(anispaper-layer-shell-e2e-test PRIVATE PkgConfig::WAYLAND_SERVER)
    target_compile_options(anispaper-layer-shell-e2e-test PRIVATE -Wall -Wextra -Wpedantic)
    set_target_properties(anispaper-layer-shell-e2e-test PROPERTIES AUTOMOC OFF AUTORCC OFF)
    add_dependencies(anispaper-layer-shell-e2e-test anis-paper-layer)
    if(ANISPAPER_ELF_LOADER)
      add_test(NAME layer_shell_e2e
          COMMAND ${ANISPAPER_ELF_LOADER} $<TARGET_FILE:anispaper-layer-shell-e2e-test>
                  $<TARGET_FILE:anis-paper-layer> ${ANISPAPER_ELF_LOADER})
    else()
      add_test(NAME layer_shell_e2e
          COMMAND $<TARGET_FILE:anispaper-layer-shell-e2e-test>
                  $<TARGET_FILE:anis-paper-layer>)
    endif()
    set_tests_properties(layer_shell_e2e PROPERTIES TIMEOUT 30)
  endif()
endif()
