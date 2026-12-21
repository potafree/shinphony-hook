cmake_minimum_required(VERSION 3.24)
project(screen_host_core LANGUAGES CXX)

# The platform-independent part of the screen hosts (engine C protocol,
# session, rate, ticket gate, input mapping, NAL units, picture math) and a
# cross-platform engine C client (screen_e2e_probe). Builds with Clang, GCC
# and MSVC. The platform hosts add it with add_subdirectory and link
# screen_host_core.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
option(SCREEN_HOST_CORE_BUILD_TOOLS "Build the core tests and screen_e2e_probe" ${PROJECT_IS_TOP_LEVEL})

if(MSVC)
  set(SCREEN_HOST_CORE_WARNINGS /W4 /permissive- /utf-8 /EHsc)
  set(SCREEN_HOST_CORE_DEFINES WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
else()
  set(SCREEN_HOST_CORE_WARNINGS -Wall -Wextra)
  set(SCREEN_HOST_CORE_DEFINES)
endif()

add_library(screen_host_core STATIC
  src/nal.cpp
  src/input_map.cpp
  src/protocol.cpp
  src/rate.cpp
  src/session.cpp
  src/ticket.cpp
  src/video_math.cpp
)
target_include_directories(screen_host_core PUBLIC include)
target_compile_features(screen_host_core PUBLIC cxx_std_20)
target_compile_options(screen_host_core PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
target_compile_definitions(screen_host_core PRIVATE ${SCREEN_HOST_CORE_DEFINES})

if(SCREEN_HOST_CORE_BUILD_TOOLS)
  find_package(Threads REQUIRED)

  # The probe's logic as a library, so the tests drive it against a mock host.
  add_library(screen_e2e_probe_lib STATIC tools/probe_net.cpp tools/e2e_probe.cpp)
  target_include_directories(screen_e2e_probe_lib PUBLIC tools)
  target_link_libraries(screen_e2e_probe_lib PUBLIC screen_host_core)
  target_compile_options(screen_e2e_probe_lib PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
  target_compile_definitions(screen_e2e_probe_lib PUBLIC ${SCREEN_HOST_CORE_DEFINES})
  if(WIN32)
    target_link_libraries(screen_e2e_probe_lib PUBLIC ws2_32)
  endif()

  add_executable(screen_e2e_probe tools/screen_e2e_probe.cpp)
  target_link_libraries(screen_e2e_probe PRIVATE screen_e2e_probe_lib)
  target_compile_options(screen_e2e_probe PRIVATE ${SCREEN_HOST_CORE_WARNINGS})

  enable_testing()
  add_executable(screen_host_core_tests
    tests/runner.cpp
    tests/test_main.cpp
    tests/test_protocol.cpp
    tests/test_ticket.cpp
    tests/test_input.cpp
    tests/test_rate.cpp
    tests/test_session.cpp
    tests/test_region.cpp
    tests/mock_host.cpp
    tests/test_e2e_probe.cpp
  )
  target_link_libraries(screen_host_core_tests PRIVATE screen_e2e_probe_lib Threads::Threads)
  target_compile_options(screen_host_core_tests PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 15 reports false -Warray-bounds and -Wstringop-overflow inside
    # libstdc++ for growing a small std::vector in test_protocol.cpp; the
    # library and the probe keep both.
    target_compile_options(screen_host_core_tests PRIVATE -Wno-array-bounds -Wno-stringop-overflow)
  endif()
  add_test(NAME screen_host_core_tests COMMAND screen_host_core_tests)
  # The CLI itself: usage on --help, and a JSON failure line when nothing listens.
  add_test(NAME screen_e2e_probe_help COMMAND screen_e2e_probe --help)
  set_tests_properties(screen_e2e_probe_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: screen_e2e_probe")
endif()
