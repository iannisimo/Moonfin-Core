cmake_minimum_required(VERSION 3.13)
# C for the Wayland protocol code wayland-scanner generates.
project(runner LANGUAGES C CXX)

# Define the application target. To change its name, change BINARY_NAME in the
# top-level CMakeLists.txt, not the value here, or `flutter run` will no longer
# work.
#
# Any new source files that you add to the application should be added here.
add_executable(${BINARY_NAME}
  "main.cc"
  "my_application.cc"
  "native_game.cc"
  "hdr_video_window.cc"
  "${CMAKE_CURRENT_BINARY_DIR}/color-management-v1-protocol.c"
  "${CMAKE_CURRENT_BINARY_DIR}/viewporter-protocol.c"
  "${FLUTTER_MANAGED_DIR}/generated_plugin_registrant.cc"
)

# The HDR video surface (hdr_video_window.cc): Wayland subsurface, EGL, and
# mpv's render API. libmpv is the one media_kit_libs_linux already links.
find_package(PkgConfig REQUIRED)
pkg_check_modules(HDR_VIDEO REQUIRED IMPORTED_TARGET
  wayland-client wayland-egl egl mpv)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.41)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
foreach(protocol
    "staging/color-management/color-management-v1"
    "stable/viewporter/viewporter")
  get_filename_component(name "${protocol}" NAME)
  set(xml "${WAYLAND_PROTOCOLS_DIR}/${protocol}.xml")
  add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h"
           "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c"
    COMMAND "${WAYLAND_SCANNER}" client-header "${xml}"
            "${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h"
    COMMAND "${WAYLAND_SCANNER}" private-code "${xml}"
            "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c"
    DEPENDS "${xml}")
endforeach()

# Apply the standard set of build settings. This can be removed for applications
# that need different build settings.
apply_standard_settings(${BINARY_NAME})

# Add preprocessor definitions for the application ID.
add_definitions(-DAPPLICATION_ID="${APPLICATION_ID}")

# Add dependency libraries. Add any application-specific dependencies here.
target_link_libraries(${BINARY_NAME} PRIVATE flutter)
target_link_libraries(${BINARY_NAME} PRIVATE PkgConfig::GTK)
target_link_libraries(${BINARY_NAME} PRIVATE libretro_host lh_audio)

target_link_libraries(${BINARY_NAME} PRIVATE PkgConfig::HDR_VIDEO)

target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_SOURCE_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}")
