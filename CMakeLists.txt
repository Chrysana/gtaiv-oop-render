cmake_minimum_required(VERSION 3.25)
project(gtaiv_oopr LANGUAGES C CXX)

# One source tree, two architectures. A Visual Studio build tree targets a
# single platform, so the 32-bit parts (everything that loads inside
# GTAIV.exe) and the 64-bit render host are configured as separate presets.
# See CMakePresets.json.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static CRT: anything dropped into the game folder must not depend on
# whichever VC++ redistributable the player happens to have.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_options(/utf-8 $<$<COMPILE_LANGUAGE:CXX>:/W4> $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# Optional: path to the folder containing GTAIV.exe. When set, 32-bit
# plugins are copied into its plugins\ folder after each build. Left empty,
# nothing outside the build tree is touched.
set(GTAIV_DIR "" CACHE PATH "Folder containing GTAIV.exe (optional deploy target)")

# Headers shared by both architectures (fixed-width layouts only).
include_directories(src/common)

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(STATUS "Configuring 32-bit (in-game) targets")
    add_subdirectory(src/diag)
    add_subdirectory(src/proxy)
    add_subdirectory(src/replay)  # also 32-bit: replays small captures through the game's own x86 DXVK
else()
    message(STATUS "Configuring 64-bit targets (render host, monitor, replayer)")
    add_subdirectory(src/host)
    add_subdirectory(src/monitor)
    add_subdirectory(src/replay)
endif()
add_subdirectory(src/proto/window)  # builds the half that matches this architecture
