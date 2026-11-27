# Cross-process window prototype (see ROADMAP.md, milestone 3's biggest risk).
# The owner is 32-bit like GTAIV.exe; the renderer is 64-bit like the future
# render host. Each preset builds its half.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_executable(WinTestOwner owner.cpp)
else()
    add_executable(WinTestRender render.cpp)
endif()
