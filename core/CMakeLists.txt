# nes1 core: the portable emulator core (C++17 inside, C API outside, include/nrt.h) and its headless tool nes1-run.
#
#   cmake -S core -B build/core -DCMAKE_BUILD_TYPE=Release && cmake --build build/core -j
#
# Builds with GCC/Clang (Linux) and MSVC. The core has no host dependencies (no allocation, files or printing).
cmake_minimum_required(VERSION 3.16)
project(nes1core C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(nes1core STATIC
  src/nrt_apu.cpp
  src/nrt_audio.cpp
  src/nrt_video.cpp
  src/nrt_cpu.cpp
  src/nrt_ppu.cpp
  src/nrt_mapper.cpp
  src/nrt_machine.cpp)
target_include_directories(nes1core PUBLIC include)
target_compile_features(nes1core PUBLIC cxx_std_17)
if(MSVC)
  target_compile_options(nes1core PRIVATE /W4 /WX /wd4127 /GR-)
else()
  target_compile_options(nes1core PRIVATE -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
endif()

# nes1-run: the headless tool. Today it has the dump mode of nes1 and FCEUX (`<rom> --dump DIR --frames N --input FILE
# ...`, see doc/state_dump.md), writing the same NESDUMP files, so tool/compare_dumps.py compares it with either.
# The record, trace and call modes for nesrecomp1 are added next (see core/README.md).
add_executable(nes1-run tools/nes1_run.cpp)
target_link_libraries(nes1-run PRIVATE nes1core)
target_include_directories(nes1-run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)      # common/nesdump.h
target_compile_definitions(nes1-run PRIVATE _CRT_SECURE_NO_WARNINGS)
if(MSVC)
  target_compile_options(nes1-run PRIVATE /W4 /WX)
else()
  target_compile_options(nes1-run PRIVATE -Wall -Wextra -Werror)
endif()

# Two machines interleaved must not share state (the core's isolation test).
add_executable(nes1-isolation-test tools/isolation_test.cpp)
target_link_libraries(nes1-isolation-test PRIVATE nes1core)
target_compile_definitions(nes1-isolation-test PRIVATE _CRT_SECURE_NO_WARNINGS)
if(NOT MSVC)
  target_compile_options(nes1-isolation-test PRIVATE -Wall -Wextra -Werror)
endif()
