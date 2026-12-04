# RenderHost.exe (x64): replays the game's command stream from the proxy's
# shared-memory ring through x64 DXVK. A Windows-subsystem program: it's
# started by the game, so no console window; it logs to RenderHost.log.
add_executable(RenderHost WIN32 main.cpp)
target_link_libraries(RenderHost PRIVATE replayer dbghelp)  # dbghelp: its crash dump (milestone 5b)

# The host's DXVK settings (the game's DXVK profile, which DXVK picks by exe
# name and so doesn't reach RenderHost.exe): next to the exe, where the host
# looks for them.
add_custom_command(TARGET RenderHost POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/dxvk.conf"
            "$<TARGET_FILE_DIR:RenderHost>/dxvk.conf"
    VERBATIM)
