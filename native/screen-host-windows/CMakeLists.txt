cmake_minimum_required(VERSION 3.24)
project(screen_host_windows LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# On its own: static runtime and the tests and tools. Inside the Hook App's
# Windows runner (add_subdirectory) it follows the app's runtime and builds
# only the libraries.
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
option(SCREEN_HOST_BUILD_TOOLS "Build the tests, bench and tools" ${PROJECT_IS_TOP_LEVEL})

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8 /EHsc)
  add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
endif()

# Platform-independent pieces (../screen-host-core): built and tested
# everywhere. Its own tests and screen_e2e_probe build when it is configured on
# its own; here its test sources also go into screen_host_tests.
set(SCREEN_HOST_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../screen-host-core")
if(NOT TARGET screen_host_core)
  add_subdirectory("${SCREEN_HOST_CORE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/screen-host-core")
endif()

if(SCREEN_HOST_BUILD_TOOLS)
enable_testing()
add_executable(screen_host_tests
  ${SCREEN_HOST_CORE_DIR}/tests/runner.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_main.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_protocol.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_ticket.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_input.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_rate.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_session.cpp
  ${SCREEN_HOST_CORE_DIR}/tests/test_region.cpp
  tests/test_e2e_record.cpp
  tools/e2e_record.cpp)
target_include_directories(screen_host_tests PRIVATE ${SCREEN_HOST_CORE_DIR}/tests)
target_link_libraries(screen_host_tests PRIVATE screen_host_core)
add_test(NAME screen_host_tests COMMAND screen_host_tests)
endif()

if(WIN32)
  # Windows host: capture, convert, encode.
  add_library(screen_host_win STATIC
    src/d3d.cpp
    src/capture_dxgi.cpp
    src/convert_d3d.cpp
    src/encoder_mf.cpp
    src/ticket_watcher_win.cpp
    src/input_win.cpp
    src/server_win.cpp
    src/cursor_win.cpp
    src/pipeline_win.cpp
    src/host_win.cpp
  )
  target_include_directories(screen_host_win PUBLIC include)
  target_link_libraries(screen_host_win PUBLIC screen_host_core d3d11 dxgi mfplat mfuuid strmiids ole32 advapi32 user32 imm32 ws2_32 windowscodecs wtsapi32 bcrypt)

  if(SCREEN_HOST_BUILD_TOOLS)
  # The bench runs as a GUI-subsystem program so a scheduled task in the
  # signed-in session shows no console window; it writes its result with --out.
  add_executable(screen_host_bench WIN32 bench/bench_main.cpp bench/animate.cpp)
  target_link_libraries(screen_host_bench PRIVATE screen_host_win user32 gdi32 winmm)
  target_link_options(screen_host_bench PRIVATE /ENTRY:mainCRTStartup)

  # Test tools: the host on its own (GUI subsystem: no console window when a
  # scheduled task starts it) and an engine C probe client.
  add_executable(screen_host_run WIN32 tools/host_run.cpp)
  target_link_libraries(screen_host_run PRIVATE screen_host_win)
  target_link_options(screen_host_run PRIVATE /ENTRY:wmainCRTStartup)
  add_executable(screen_host_probe tools/probe.cpp)
  target_link_libraries(screen_host_probe PRIVATE screen_host_win)

  # The end-to-end target window (Win32/GDI only) and its --help check. A
  # console-subsystem program so --help prints; it frees the console on start.
  add_executable(e2e_target tools/e2e_target.cpp tools/e2e_record.cpp)
  target_link_libraries(e2e_target PRIVATE user32 gdi32 winmm)
  add_test(NAME e2e_target_help COMMAND e2e_target --help)
  set_tests_properties(e2e_target_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: e2e_target --work-dir")

  target_sources(screen_host_tests PRIVATE tests/test_ticket_watcher_win.cpp tests/test_input_win.cpp tests/test_server_win.cpp tests/test_cursor.cpp
    tests/test_host_win.cpp tests/test_convert_win.cpp)
  target_link_libraries(screen_host_tests PRIVATE screen_host_win advapi32)
  endif()
endif()
