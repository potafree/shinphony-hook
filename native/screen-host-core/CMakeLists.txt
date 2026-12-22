cmake_minimum_required(VERSION 3.24)
project(screen_host_core LANGUAGES CXX)

# The platform-independent part of the screen hosts (engine C protocol,
# session, rate, ticket gate, input mapping, NAL units, picture math, the UDP
# media fast path and its C ABI, include/screen_host/shs_udp.h) and a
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
  src/udp_crypto.cpp
  src/udp_wire.cpp
  src/udp_fec.cpp
  src/udp_sharder.cpp
  src/udp_pacer.cpp
  src/udp_rate.cpp
  src/udp_session.cpp
  src/udp_socket.cpp
  src/shs_udp.cpp
)
target_include_directories(screen_host_core PUBLIC include)
target_compile_features(screen_host_core PUBLIC cxx_std_20)
target_compile_options(screen_host_core PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
target_compile_definitions(screen_host_core PRIVATE ${SCREEN_HOST_CORE_DEFINES})
find_package(Threads REQUIRED)
# The UDP media socket's receive thread; Winsock and the system RNG on Windows.
target_link_libraries(screen_host_core PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(screen_host_core PUBLIC ws2_32 bcrypt)
endif()

if(SCREEN_HOST_CORE_BUILD_TOOLS)

  # The probe's logic as a library, so the tests drive it against a mock host.
  # The loopback host (the real Session and UDP socket, synthetic video) is
  # in it too, for the UDP end-to-end tests and screen_udp_loopback_host.
  add_library(screen_e2e_probe_lib STATIC tools/probe_net.cpp tools/e2e_probe.cpp tools/loopback_host.cpp)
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

  # A host to run screen_e2e_probe --udp against on any machine.
  add_executable(screen_udp_loopback_host tools/screen_udp_loopback_host.cpp)
  target_link_libraries(screen_udp_loopback_host PRIVATE screen_e2e_probe_lib)
  target_compile_options(screen_udp_loopback_host PRIVATE ${SCREEN_HOST_CORE_WARNINGS})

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
    tests/test_udp_crypto_replay.cpp
    tests/test_udp_mtu_and_pacing.cpp
    tests/test_fec_nack_loss_sim.cpp
    tests/test_delay_gradient_ssh_coexistence.cpp
    tests/test_udp_host_session.cpp
    tests/test_udp_e2e.cpp
  )
  # The golden vectors the iOS client checks byte for byte.
  target_compile_definitions(screen_host_core_tests PRIVATE
    SHS_UDP_VECTORS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/test_vectors/udp_media_v1.json")
  target_link_libraries(screen_host_core_tests PRIVATE screen_e2e_probe_lib Threads::Threads)
  target_compile_options(screen_host_core_tests PRIVATE ${SCREEN_HOST_CORE_WARNINGS})
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 15 reports false -Warray-bounds and -Wstringop-overflow inside
    # libstdc++ for growing a small std::vector in test_protocol.cpp; the
    # library and the probe keep both.
    target_compile_options(screen_host_core_tests PRIVATE -Wno-array-bounds -Wno-stringop-overflow)
  endif()
  add_test(NAME screen_host_core_tests COMMAND screen_host_core_tests)

  # Writes test_vectors/udp_media_v1.json (deterministic; the tests check the
  # committed file against the code).
  add_executable(udp_media_vectors tools/udp_media_vectors.cpp)
  target_link_libraries(udp_media_vectors PRIVATE screen_host_core)
  target_compile_options(udp_media_vectors PRIVATE ${SCREEN_HOST_CORE_WARNINGS})

  # shs_udp.h must stay plain C: a C translation unit drives a session.
  enable_language(C)
  add_executable(shs_udp_abi_smoke tests/test_udp_abi.c)
  set_target_properties(shs_udp_abi_smoke PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
                                                     LINKER_LANGUAGE CXX)
  target_link_libraries(shs_udp_abi_smoke PRIVATE screen_host_core)
  if(MSVC)
    target_compile_options(shs_udp_abi_smoke PRIVATE /W4)
  else()
    target_compile_options(shs_udp_abi_smoke PRIVATE -Wall -Wextra -pedantic)
  endif()
  add_test(NAME shs_udp_abi_smoke COMMAND shs_udp_abi_smoke)
  # The CLI itself: usage on --help, and a JSON failure line when nothing listens.
  add_test(NAME screen_e2e_probe_help COMMAND screen_e2e_probe --help)
  set_tests_properties(screen_e2e_probe_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: screen_e2e_probe")
  add_test(NAME screen_udp_loopback_host_help COMMAND screen_udp_loopback_host --help)
  set_tests_properties(screen_udp_loopback_host_help PROPERTIES PASS_REGULAR_EXPRESSION "usage: screen_udp_loopback_host")
endif()
