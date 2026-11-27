# RenderHost.exe (x64): replays the game's command stream from the proxy's
# shared-memory ring through x64 DXVK. A Windows-subsystem program: it's
# started by the game, so no console window; it logs to RenderHost.log.
add_executable(RenderHost WIN32 main.cpp)
target_link_libraries(RenderHost PRIVATE replayer)
