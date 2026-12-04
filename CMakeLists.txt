cmake_minimum_required(VERSION 3.20)

project(rtsp-from-scratch
        VERSION 0.1.0
        DESCRIPTION "A hand written RTSP/RTP streaming server for H.264 over UDP"
        LANGUAGES C)

# --- Language and warning baseline -------------------------------------------
# C11 is the minimum this tree targets: the RTP fixed header is serialised
# byte by byte (no packed struct), the pump uses <stdatomic.h> for counters,
# and _Static_assert guards wire-format constants at compile time.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(UNIX AND NOT APPLE)
  add_compile_definitions(_POSIX_C_SOURCE=200809L _DEFAULT_SOURCE)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# Host-only on purpose. No vendor media SDK or cross toolchain is required, so
# every target builds and runs directly on the host machine.
if(CMAKE_CROSSCOMPILING)
  message(FATAL_ERROR "This project builds for the host only; no cross toolchain is used.")
endif()

find_package(Threads REQUIRED)

# pthread_condattr_setclock is POSIX but not implemented on macOS, where a
# condition variable always waits against CLOCK_REALTIME. Detect it so the pump
# can pick a clock that matches whichever behaviour the platform actually has,
# instead of assuming one and getting an instantly expired deadline.
include(CheckSymbolExists)
if(UNIX AND NOT APPLE)
  set(CMAKE_REQUIRED_DEFINITIONS "-D_POSIX_C_SOURCE=200809L")
endif()
check_symbol_exists(pthread_condattr_setclock "pthread.h" HAVE_PTHREAD_CONDATTR_SETCLOCK)
unset(CMAKE_REQUIRED_DEFINITIONS)

add_library(rtsp_warnings INTERFACE)
target_compile_options(rtsp_warnings INTERFACE
    -Wall -Wextra -Wpedantic
    -Wshadow -Wpointer-arith -Wcast-qual
    -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition)
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
  target_compile_options(rtsp_warnings INTERFACE -Wno-unused-parameter)
endif()

# --- Options -----------------------------------------------------------------
option(RTSP_ENABLE_ASAN "Build all targets with AddressSanitizer and UBSan" OFF)
option(RTSP_BUILD_ASAN_TEST "Build standalone ASAN unit test binary" ON)

if(RTSP_ENABLE_ASAN)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# --- Server executable -------------------------------------------------------
set(RTSPCORE_SOURCES
    src/util/log.c
    src/util/base64.c
    src/media/annexb.c
    src/media/sps.c
    src/media/param_sets.c
    src/media/source_file.c
    src/rtp/fu_a.c
    src/rtp/packet.c
    src/rtp/pump.c
    src/rtp/pump_thread.c
    src/rtsp/connection.c
    src/rtsp/methods.c
    src/rtsp/random_id.c
    src/rtsp/request.c
    src/rtsp/sdp.c
    src/rtsp/server.c
    src/rtsp/session.c
    src/rtsp/transport.c)

add_library(rtspcore STATIC ${RTSPCORE_SOURCES})
target_include_directories(rtspcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(rtspcore PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rtsp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rtp)
target_link_libraries(rtspcore PUBLIC rtsp_warnings Threads::Threads)
if(HAVE_PTHREAD_CONDATTR_SETCLOCK)
  target_compile_definitions(rtspcore PRIVATE HAVE_PTHREAD_CONDATTR_SETCLOCK=1)
endif()

add_executable(rtspd src/main.c)
target_link_libraries(rtspd PRIVATE rtspcore)

# Diagnostic tool: prints the parameter sets the SDP would advertise, so the
# base64 strings can be diffed against ffprobe output for the same file.
add_executable(probe_sps tools/probe_sps.c)
target_link_libraries(probe_sps PRIVATE rtspcore)

# Diagnostic: how the source groups NAL units into access units.
add_executable(probe_aus tools/probe_aus.c)
target_link_libraries(probe_aus PRIVATE rtspcore)

install(TARGETS rtspd RUNTIME DESTINATION bin)

# --- Automated tests ---------------------------------------------------------
enable_testing()
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(RTSP_SAMPLE_720P "${CMAKE_CURRENT_SOURCE_DIR}/samples/clip_720p.h264")

add_executable(test_unit tests/test_unit.c)
target_link_libraries(test_unit PRIVATE rtspcore)
add_test(NAME unit_tests COMMAND test_unit "${RTSP_SAMPLE_720P}")

if(RTSP_BUILD_ASAN_TEST AND NOT RTSP_ENABLE_ASAN AND CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  include(CheckCSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=address,undefined -fno-omit-frame-pointer")
  set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=address,undefined")
  check_c_source_compiles("int main(void) { return 0; }" HAVE_ASAN_UBSAN)
  unset(CMAKE_REQUIRED_FLAGS)
  unset(CMAKE_REQUIRED_LINK_OPTIONS)
  if(HAVE_ASAN_UBSAN)
    add_executable(test_unit_asan tests/test_unit.c ${RTSPCORE_SOURCES})
    target_include_directories(test_unit_asan PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src/rtsp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/rtp)
    target_compile_options(test_unit_asan PRIVATE
        -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined)
    target_link_options(test_unit_asan PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_unit_asan PRIVATE rtsp_warnings Threads::Threads)
    if(HAVE_PTHREAD_CONDATTR_SETCLOCK)
      target_compile_definitions(test_unit_asan PRIVATE HAVE_PTHREAD_CONDATTR_SETCLOCK=1)
    endif()
    add_test(NAME unit_tests_asan COMMAND test_unit_asan "${RTSP_SAMPLE_720P}")
  endif()
endif()

set(RTSP_TEST_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_rtsp.py")
foreach(_case smoke resume marker pause_play_race dual_clients)
  add_test(
      NAME "rtsp_${_case}"
      COMMAND "${Python3_EXECUTABLE}" "${RTSP_TEST_SCRIPT}"
              --rtspd "$<TARGET_FILE:rtspd>"
              --source "${RTSP_SAMPLE_720P}"
              --case "${_case}")
endforeach()

add_test(
    NAME rtsp_long_playback
    COMMAND "${Python3_EXECUTABLE}" "${RTSP_TEST_SCRIPT}"
            --rtspd "$<TARGET_FILE:rtspd>"
            --source "${RTSP_SAMPLE_720P}"
            --case long_playback)
set_tests_properties(rtsp_long_playback PROPERTIES TIMEOUT 120)
