# Capture replayer (milestone 2c): plays a proxy capture on a D3D9 device in
# its own process. Built for both architectures: x64 is the point (the render
# host's side of the protocol), x86 replays through the game's x86 DXVK.
# Shares protocol.h and the generated decoder with the proxy. The core
# (replayer.cpp) is a library, so RenderHost.exe replays the live stream with
# the same code.
add_library(replayer STATIC replayer.cpp)
target_include_directories(replayer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/proxy)
# dxguid: IID constants only. D3D9 itself is loaded at run time (--d3d9).
target_link_libraries(replayer PUBLIC dxguid)

add_executable(replay main.cpp)
target_link_libraries(replay PRIVATE replayer)
