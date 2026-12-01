# D3D9 pass-through proxy, built as vulkan.dll: it takes the place of DXVK in
# FusionFix's renderer chain (game -> FusionFix d3d9.dll -> vulkan.dll).
# The wrapper bodies in generated/ come from tools/gen_d3d9_wrappers.py.
add_library(D3D9Proxy SHARED exports.cpp proxy.cpp wrappers.cpp loopback.cpp shadow.cpp cache.cpp capture.cpp interop.cpp host.cpp staging.cpp transient_staging.cpp adapter.cpp device_queries.cpp
    deferred_creates.cpp exports.def)
set_target_properties(D3D9Proxy PROPERTIES OUTPUT_NAME vulkan)
target_include_directories(D3D9Proxy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# dxguid: IID constants only (static). Never link d3d9.lib: the proxy must not
# import the system d3d9.dll.
target_link_libraries(D3D9Proxy PRIVATE dxguid)

# Test program: renders through the proxy outside the game.
add_executable(proxytest proxytest.cpp)
target_link_libraries(proxytest PRIVATE dxguid)
