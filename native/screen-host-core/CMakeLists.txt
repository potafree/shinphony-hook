cmake_minimum_required(VERSION 3.24)
project(screen_host_core LANGUAGES CXX)

# The platform-independent part of the screen hosts (engine C protocol,
# session, rate, ticket gate, input mapping, NAL units, picture math). Builds with Clang, GCC
# and MSVC. The platform hosts add it with add_subdirectory and link
# screen_host_core.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
option(SCREEN_HOST_CORE_BUILD_TOOLS "Build the core tests" ${PROJECT_IS_TOP_LEVEL})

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
  )
  target_link_libraries(screen_host_core_tests PRIVATE screen_host_core)
  target_compile_options(screen_host_core_tests PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
  add_test(NAME screen_host_core_tests COMMAND screen_host_core_tests)
endif()
