# Capture replayer (milestone 2c): plays a proxy capture on a D3D9 device in
# its own process. Built for both architectures: x64 is the point (the render
# host's side of the protocol), x86 replays through the game's x86 DXVK.
# Shares protocol.h and the generated decoder with the proxy.
add_executable(replay main.cpp)
target_include_directories(replay PRIVATE ${CMAKE_SOURCE_DIR}/src/proxy)
# dxguid: IID constants only. D3D9 itself is loaded at run time (--d3d9).
target_link_libraries(replay PRIVATE dxguid)
