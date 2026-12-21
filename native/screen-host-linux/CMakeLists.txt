cmake_minimum_required(VERSION 3.24)
project(screen_host_linux LANGUAGES C CXX)

# The Linux (Wayland) screen host: XDG desktop portal (RemoteDesktop +
# ScreenCast + Clipboard) -> PipeWire -> VA-API (or OpenH264) -> engine C,
# on top of ../screen-host-core. Every library it links is MIT, BSD or
# LGPL (dynamic): see README.md.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(SCREEN_HOST_BUILD_TOOLS "Build the tests, bench and tools" ${PROJECT_IS_TOP_LEVEL})

set(SCREEN_HOST_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../screen-host-core")
if(NOT TARGET screen_host_core)
  # The probe library drives the end-to-end test against this host.
  set(SCREEN_HOST_CORE_BUILD_TOOLS ${SCREEN_HOST_BUILD_TOOLS} CACHE BOOL "" FORCE)
  add_subdirectory("${SCREEN_HOST_CORE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/screen-host-core")
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SHS_DEPS REQUIRED IMPORTED_TARGET
  libpipewire-0.3 libva libva-drm libdrm openh264 gio-2.0 gio-unix-2.0 xkbcommon libpng libei-1.0)

set(SCREEN_HOST_LINUX_WARNINGS -Wall -Wextra)

add_library(screen_host_linux STATIC
  src/clock_posix.cpp
  src/posix_fs.cpp
  src/ticket_watcher_posix.cpp
  src/server_posix.cpp
  src/bitstream.cpp
  src/color.cpp
  src/synthetic_source.cpp
  src/encoder.cpp
  src/encoder_openh264.cpp
  src/encoder_vaapi.cpp
  src/portal_token.cpp
  src/keymap_linux.cpp
  src/text_linux.cpp
  src/cursor_linux.cpp
  src/clipboard_linux.cpp
  src/desktop_state_linux.cpp
  src/input_linux.cpp
  src/eis_linux.cpp
  src/portal_linux.cpp
  src/capture_pipewire.cpp
  src/pipeline_linux.cpp
  src/host_linux.cpp
)
target_include_directories(screen_host_linux PUBLIC include)
target_link_libraries(screen_host_linux PUBLIC screen_host_core Threads::Threads PRIVATE PkgConfig::SHS_DEPS)
target_compile_options(screen_host_linux PRIVATE ${SCREEN_HOST_LINUX_WARNINGS})

if(SCREEN_HOST_BUILD_TOOLS)
  enable_testing()

  add_executable(screen_host_linux_tests
    ${SCREEN_HOST_CORE_DIR}/tests/runner.cpp
    tests/test_util.cpp
    tests/test_ticket_watcher_posix.cpp
    tests/test_server_posix.cpp
    tests/test_portal_token.cpp
    tests/test_bitstream.cpp
    tests/test_color.cpp
    tests/test_encoder_openh264.cpp
    tests/test_encoder_vaapi.cpp
    tests/test_host_linux.cpp
    tests/test_keymap_linux.cpp
    tests/test_text_linux.cpp
    tests/test_cursor_linux.cpp
    tests/test_clipboard_linux.cpp
    tests/fake_bus.cpp
    tests/test_desktop_state_linux.cpp
    tests/test_input_linux.cpp
    tests/test_host_input_linux.cpp
    tests/test_e2e_record.cpp
    tools/e2e_record.cpp
  )
  target_include_directories(screen_host_linux_tests PRIVATE ${SCREEN_HOST_CORE_DIR}/tests tests)
  # libeis (MIT) plays the compositor's EIS server for the libei backend's
  # test; without it that test is not built.
  pkg_check_modules(SHS_EIS_SERVER IMPORTED_TARGET libeis-1.0)
  if(SHS_EIS_SERVER_FOUND)
    target_sources(screen_host_linux_tests PRIVATE tests/test_eis_linux.cpp)
    target_link_libraries(screen_host_linux_tests PRIVATE PkgConfig::SHS_EIS_SERVER)
  else()
    message(STATUS "libeis-1.0 not found: the libei backend test is not built")
  endif()
  # The OpenH264 decoder checks what the encoders wrote.
  target_link_libraries(screen_host_linux_tests PRIVATE screen_host_linux screen_e2e_probe_lib PkgConfig::SHS_DEPS)
  target_compile_options(screen_host_linux_tests PRIVATE ${SCREEN_HOST_LINUX_WARNINGS})
  add_test(NAME screen_host_linux_tests COMMAND screen_host_linux_tests)

  add_executable(screen_host_bench bench/screen_host_bench.cpp)
  target_link_libraries(screen_host_bench PRIVATE screen_host_linux)
  target_compile_options(screen_host_bench PRIVATE ${SCREEN_HOST_LINUX_WARNINGS})

  add_executable(screen_host_run tools/screen_host_run.cpp)
  target_link_libraries(screen_host_run PRIVATE screen_host_linux)
  target_compile_options(screen_host_run PRIVATE ${SCREEN_HOST_LINUX_WARNINGS})

  # The tools' command lines, and the software encoder end to end.
  add_test(NAME screen_host_bench_openh264
    COMMAND screen_host_bench --synthetic 640x360 --fps 30 --seconds 1 --encoder openh264)
  set_tests_properties(screen_host_bench_openh264 PROPERTIES PASS_REGULAR_EXPRESSION "\"ok\":true")
  add_test(NAME screen_host_run_help COMMAND screen_host_run --help)
  set_tests_properties(screen_host_run_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: screen_host_run")

  # The end-to-end target window (GTK 3, LGPL, dynamic; a test aid only).
  pkg_check_modules(SHS_GTK3 IMPORTED_TARGET gtk+-3.0)
  if(SHS_GTK3_FOUND)
    add_executable(e2e_target tools/e2e_target.cpp tools/e2e_record.cpp)
    target_link_libraries(e2e_target PRIVATE PkgConfig::SHS_GTK3)
    target_compile_options(e2e_target PRIVATE ${SCREEN_HOST_LINUX_WARNINGS})
    add_test(NAME e2e_target_help COMMAND e2e_target --help)
    set_tests_properties(e2e_target_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: e2e_target --work-dir")
  else()
    message(STATUS "gtk+-3.0 not found: the end-to-end target is not built")
  endif()
endif()
