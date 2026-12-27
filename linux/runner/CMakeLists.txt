cmake_minimum_required(VERSION 3.13)
project(runner LANGUAGES CXX C)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Define the application target. To change its name, change BINARY_NAME in the
# top-level CMakeLists.txt, not the value here, or `flutter run` will no longer
# work.

# Any new source files that you add to the application should be added here.
# --- Vendored libpcap for LocalBlaster ---
# We want a STATIC lib only, no shared .so, no extra tools/tests built.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build libpcap as static lib only" FORCE)
set(DISABLE_DBUS ON CACHE BOOL "We don't need D-Bus capture support" FORCE)
option(BUILD_WITH_LIBNL "Use libnl for Linux netlink capture support" ON)

add_subdirectory(libpcap EXCLUDE_FROM_ALL)

add_executable(${BINARY_NAME}
  "main.cc"
  "my_application.cc"
  "logs.cc"
  "password_manager.cc"
  "AvalancheEngine.cc"

  "layer2_engine.cc"
  "dart_bridge_init.cc"
  "Notification.cc"
  "wifi_controller.cc"
  "protocol.cc"
  "AdbManager.cc"
  "dancer_helper.cc"
  "connection_handler.cc"
  "FileManager.cc"
  "FileBrowser.cc"
  "clipboard_watcher.cc"
  "dart_api_dl.c"
  "Loader.cc"
  "DaemonSocketManager.cc"
  "SocketManager.cc"
  "SingleInstance.cc"
  "ActiveWindow.cc"
  "NotificationHistory.cc"
  "VideoManager.cc"
  "Reconstruction.cc"
  "${FLUTTER_MANAGED_DIR}/generated_plugin_registrant.cc"
)

# LocalBlaster — built by its own build.sh (many small files, own static libpcap), binary copied to the build root.
file(GLOB LOCALBLASTER_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/LocalBlaster/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/LocalBlaster/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/LocalBlaster/build.sh"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/LocalBlaster"
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/LocalBlaster/build.sh"
    COMMAND ${CMAKE_COMMAND} -E copy
        "${CMAKE_CURRENT_SOURCE_DIR}/LocalBlaster/build/LocalBlaster"
        "${CMAKE_BINARY_DIR}/LocalBlaster"
    DEPENDS ${LOCALBLASTER_SOURCES}
    VERBATIM
)
add_custom_target(LocalBlaster ALL DEPENDS "${CMAKE_BINARY_DIR}/LocalBlaster")

# CASHMEM — standalone static executable, Centralized Admin Shared Memory daemon.
# No pcap, no openssl, no sdbus — pure POSIX only.
add_executable(CASHMEM "CASHMEM.cc")
target_compile_options(CASHMEM PRIVATE -O3)
target_link_options(CASHMEM PRIVATE -static-libstdc++ -static-libgcc)

# usbc — USB bulk transport HAL. Shared library loaded by LocalBlaster at
# runtime via dlopen("/data/admin/lib64/usbc.so") on Android or selfDir/usbc.so
# on PC. Same 4-function interface on both sides. Links against system libusb.
add_library(usbc SHARED "usbc.c")
set_target_properties(usbc PROPERTIES PREFIX "" OUTPUT_NAME "usbc")
target_compile_options(usbc PRIVATE -O2)

# (Removed hardcoded bundle installs, moved to top-level CMakeLists.txt)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)
target_link_libraries(usbc PRIVATE ${LIBUSB_LIBRARIES} pthread)
target_include_directories(usbc PRIVATE ${LIBUSB_INCLUDE_DIRS})

# Apply the standard set of build settings. This can be removed for applications
# that need different build settings.
apply_standard_settings(${BINARY_NAME})
target_link_options(${BINARY_NAME} PRIVATE -rdynamic)

# Add preprocessor definitions for the application ID.
add_definitions(-DAPPLICATION_ID="${APPLICATION_ID}")

# Add dependency libraries. Add any application-specific dependencies here.
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENSSL REQUIRED openssl)
pkg_check_modules(SDBUSCPP REQUIRED sdbus-c++)
pkg_check_modules(FFMPEG REQUIRED libavcodec libavutil libswscale)


target_link_libraries(${BINARY_NAME} PRIVATE flutter)
target_link_libraries(${BINARY_NAME} PRIVATE PkgConfig::GTK)
target_link_libraries(${BINARY_NAME} PRIVATE ${OPENSSL_LIBRARIES})
target_include_directories(${BINARY_NAME} PRIVATE ${OPENSSL_INCLUDE_DIRS})
target_link_libraries(${BINARY_NAME} PRIVATE ${SDBUSCPP_LIBRARIES})
target_include_directories(${BINARY_NAME} PRIVATE ${SDBUSCPP_INCLUDE_DIRS})
target_link_libraries(${BINARY_NAME} PRIVATE ${FFMPEG_LIBRARIES})
target_include_directories(${BINARY_NAME} PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(${BINARY_NAME} PRIVATE pcap_static)
target_link_libraries(${BINARY_NAME} PRIVATE pthread)


# ssid_picker — standalone popup binary, separate from the main Ladmin runner,
# launched as a subprocess by wifi_controller.cc when multiple Admin SSIDs are found.
pkg_check_modules(GTK3 REQUIRED gtk+-3.0)
add_executable(ssid_picker "ssid_picker.cc")
target_link_libraries(ssid_picker PRIVATE ${GTK3_LIBRARIES})
target_include_directories(ssid_picker PRIVATE ${GTK3_INCLUDE_DIRS})

# phoneview — standalone phone screen viewer. Reads one CASHMEM block,
# renders frames (raw RGBA or H.265 decoded) in a resizable GTK3 window.
# Usage: phoneview <video|image> <raw|h265> <block>
add_executable(phoneview "phoneview.cc" "H265Decoder.cc")
target_link_libraries(phoneview PRIVATE ${GTK3_LIBRARIES} ${FFMPEG_LIBRARIES})
target_include_directories(phoneview PRIVATE ${GTK3_INCLUDE_DIRS} ${FFMPEG_INCLUDE_DIRS})
add_custom_command(TARGET phoneview POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:phoneview>
        ${CMAKE_BINARY_DIR}/bundle/phoneview
)

# netcon — standalone TCP daemon over Tailscale for PC
add_executable(netcon
    "NetCon/Main.cc"
    "NetCon/Config.cc"
    "NetCon/Daemon.cc"
    "NetCon/SocketManager.cc"
)
target_link_libraries(netcon PRIVATE pthread)

# (Removed hardcoded bundle installs, moved to top-level CMakeLists.txt)

target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_SOURCE_DIR}")