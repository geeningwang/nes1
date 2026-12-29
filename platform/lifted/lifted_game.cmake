# lifted_game.cmake - builds a lifted NES game on nes1's shared runtime (nesrecomp1 roadmap L2, decision D10).
#
# Included by the CMakeLists.txt that nesrecomp1's `package` writes into a game's lifted_c/ folder, after it has set:
#   NRT_GAME_NAME      program name (e.g. pacman)
#   NRT_GAME_SOURCES   the lifted C files, the generated main loop and game_entry.c
#   NRT_GAME_INCLUDES  include directories of the lifted C
#   NRT_RUNTIME        this runtime's root (the copy of nes1's core/, platform/lifted/, common/)
#   NRT_ROM            the game's .nes file (graphics, mirroring; preloaded into the web build)
#   NRT_GAME_TITLE     window title (optional)
# Targets: <name>-headless (always), <name> (SDL2 window when SDL2 is found; with Emscripten: <name>.html/.js/.wasm/.data).
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

file(GLOB NRT_CORE_SOURCES ${NRT_RUNTIME}/core/src/*.cpp)
add_library(nrt_lifted_runtime STATIC ${NRT_CORE_SOURCES} ${NRT_RUNTIME}/core/lifted/nrt_lifted_host.cpp)
target_include_directories(nrt_lifted_runtime PUBLIC ${NRT_RUNTIME}/core/include ${NRT_RUNTIME}/core/lifted ${NRT_RUNTIME}
                           PRIVATE ${NRT_RUNTIME}/core/src)

# an object library: the runtime calls into the game (entry, NMI handler, RAM), so a static library would depend on the link order
add_library(${NRT_GAME_NAME}_game OBJECT ${NRT_GAME_SOURCES})
target_include_directories(${NRT_GAME_NAME}_game PUBLIC ${NRT_GAME_INCLUDES})
if(NOT MSVC)
  # The lifted C indexes some RAM views past their nominal length on purpose (see the game's README).
  target_compile_options(${NRT_GAME_NAME}_game PRIVATE -Wall -Wno-unused-function -fno-strict-aliasing)
endif()

add_executable(${NRT_GAME_NAME}-headless ${NRT_RUNTIME}/platform/lifted/lifted_headless.cpp)
target_link_libraries(${NRT_GAME_NAME}-headless PRIVATE ${NRT_GAME_NAME}_game nrt_lifted_runtime)
target_include_directories(${NRT_GAME_NAME}-headless PRIVATE ${NRT_RUNTIME})

if(NOT NRT_GAME_TITLE)
  set(NRT_GAME_TITLE ${NRT_GAME_NAME})
endif()
if(EMSCRIPTEN)
  add_executable(${NRT_GAME_NAME} ${NRT_RUNTIME}/platform/lifted/lifted_sdl.cpp)
  target_link_libraries(${NRT_GAME_NAME} PRIVATE ${NRT_GAME_NAME}_game nrt_lifted_runtime)
  target_compile_options(${NRT_GAME_NAME} PRIVATE -sUSE_SDL=2)
  target_link_options(${NRT_GAME_NAME} PRIVATE -sUSE_SDL=2 -sASYNCIFY -sALLOW_MEMORY_GROWTH=1
                      --preload-file ${NRT_ROM}@game.nes)
  set_target_properties(${NRT_GAME_NAME} PROPERTIES SUFFIX ".html")
else()
  find_package(SDL2 QUIET)
  if(SDL2_FOUND)
    add_executable(${NRT_GAME_NAME} ${NRT_RUNTIME}/platform/lifted/lifted_sdl.cpp)
    target_link_libraries(${NRT_GAME_NAME} PRIVATE ${NRT_GAME_NAME}_game nrt_lifted_runtime)
    if(TARGET SDL2::SDL2)
      target_link_libraries(${NRT_GAME_NAME} PRIVATE SDL2::SDL2)
    else()
      target_include_directories(${NRT_GAME_NAME} PRIVATE ${SDL2_INCLUDE_DIRS})
      target_link_libraries(${NRT_GAME_NAME} PRIVATE ${SDL2_LIBRARIES})
    endif()
    if(TARGET SDL2::SDL2main)
      target_link_libraries(${NRT_GAME_NAME} PRIVATE SDL2::SDL2main)
    endif()
  else()
    message(STATUS "SDL2 not found: only ${NRT_GAME_NAME}-headless is built")
  endif()
endif()
if(TARGET ${NRT_GAME_NAME})
  target_compile_definitions(${NRT_GAME_NAME} PRIVATE NRT_GAME_TITLE="${NRT_GAME_TITLE}")
endif()
