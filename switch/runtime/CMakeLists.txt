# SPDX-License-Identifier: GPL-2.0-or-later
# PC (host) build of the portable runtime linked with the generated game units.
# The generated units come from tools/gen_game.sh (out/generated, git-ignored).
# For the Switch build see the top-level switch/Makefile (later phase).
cmake_minimum_required(VERSION 3.25)
project(fepor_runtime_host LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Generated code needs clang (ext_vector_type, musttail)")
endif()

set(GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../out/generated" CACHE PATH "Generated game units (git-ignored)")

set(CORE_SOURCES
  src/clock.cpp
  src/trace.cpp
  src/machine.cpp
  src/boot.cpp
  src/disc_copy.cpp
  src/rvz.cpp
  src/zstd.cpp
  src/forecast.cpp
  src/difficulty.cpp
  src/enemy_range.cpp
  src/state.cpp
  src/state_file.cpp
  src/interp.cpp
  src/jpeg.cpp
  src/abi.cpp
  src/native.cpp
  src/sched.cpp
  src/intr.cpp
  src/hle.cpp
  src/hw.cpp
  src/gx.cpp
  src/tex.cpp
  src/render.cpp
  src/tev_glsl.cpp
  ../render/frame_queue.cpp
  ../render/texture_pack.cpp
  src/di.cpp
  src/exi.cpp
  src/card.cpp
  src/si.cpp
  src/dsp.cpp
  src/ax.cpp
  src/ai.cpp
  ../third_party/fepor/fp.cpp
  ${GEN_DIR}/dispatch.cpp
)

file(GLOB GEN_UNITS CONFIGURE_DEPENDS "${GEN_DIR}/unit_*.cpp")
list(LENGTH GEN_UNITS unit_count)
if(unit_count LESS 1)
  message(FATAL_ERROR "no generated units in ${GEN_DIR}: run tools/gen_game.sh first")
endif()

add_executable(fepor-rt-host host/host_main.cpp host/tev_dump_sink.cpp ${CORE_SOURCES} ${GEN_UNITS})
target_include_directories(fepor-rt-host PRIVATE include ../include ${GEN_DIR})
# -O0 keeps the first build fast (about 30 MB of generated C++); the GX decoder,
# texture decode, frame queue and software renderer are optimised (per draw/pixel work).
set(FEPOR_HOST_OPT "-O0" CACHE STRING "Host optimisation for runtime and generated units (profiling builds use -O2)")
target_compile_options(fepor-rt-host PRIVATE ${FEPOR_HOST_OPT} -fno-omit-frame-pointer)
set_source_files_properties(src/gx.cpp src/tex.cpp src/render.cpp src/tev_glsl.cpp ../render/frame_queue.cpp PROPERTIES COMPILE_OPTIONS "-O2")
find_package(Threads REQUIRED)
target_link_libraries(fepor-rt-host PRIVATE Threads::Threads)

# Producer-side check for the Switch renderer: the game runs with the frame sink
# and a consumer thread validates every queued event (no deko3d, no GPU).
add_executable(fepor-queue-test host/queue_test.cpp ${CORE_SOURCES} ${GEN_UNITS})
target_include_directories(fepor-queue-test PRIVATE include ../include ../render ${GEN_DIR})
target_compile_options(fepor-queue-test PRIVATE ${FEPOR_HOST_OPT} -fno-omit-frame-pointer)
set_source_files_properties(src/gx.cpp src/tex.cpp ../render/frame_queue.cpp PROPERTIES COMPILE_OPTIONS "-O2")
target_link_libraries(fepor-queue-test PRIVATE Threads::Threads)

add_executable(fepor-tev-selftest host/tev_selftest.cpp src/tev_glsl.cpp)
target_include_directories(fepor-tev-selftest PRIVATE include ../include)
target_compile_options(fepor-tev-selftest PRIVATE -O2)
