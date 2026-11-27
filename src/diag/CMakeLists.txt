include(FetchContent)

# MinHook (BSD-2-Clause), pinned to a release tag. Only its sources are used;
# SOURCE_SUBDIR points at a folder that doesn't exist so its own CMake
# project isn't added.
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.3
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  do-not-build)
FetchContent_MakeAvailable(minhook)

add_library(minhook STATIC
    ${minhook_SOURCE_DIR}/src/buffer.c
    ${minhook_SOURCE_DIR}/src/hook.c
    ${minhook_SOURCE_DIR}/src/trampoline.c
    ${minhook_SOURCE_DIR}/src/hde/hde32.c)
target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)
target_compile_options(minhook PRIVATE /W0)

add_library(AddrSpaceDiag SHARED main.cpp modules.cpp tracker.cpp)
set_target_properties(AddrSpaceDiag PROPERTIES SUFFIX ".asi")
target_link_libraries(AddrSpaceDiag PRIVATE minhook psapi version)
# Keep frame pointers in our own code: the caller stack walk starts from
# inside our hooks.
target_compile_options(AddrSpaceDiag PRIVATE /Oy-)

if(GTAIV_DIR)
    add_custom_command(TARGET AddrSpaceDiag POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${GTAIV_DIR}/plugins"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:AddrSpaceDiag>" "${GTAIV_DIR}/plugins/"
        COMMENT "Deploying AddrSpaceDiag.asi to ${GTAIV_DIR}/plugins")
endif()

# Test harness: loads a plugin into a throwaway 32-bit process.
add_executable(loadtest loadtest.cpp)
