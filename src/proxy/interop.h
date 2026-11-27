// DXVK's Vulkan interop on IDirect3D9 (step 1c). SISCO asks the IDirect3D9
// for {3461A81B-...} (ID3D9VkInteropInterface) to find DXVK and its Vulkan
// handles. Once DXVK runs in another process, those handles belong to the
// host and mean nothing in the game, so first find out what is used:
//
//   D3D9Proxy.ini [Proxy] Interop=log     (default) hand out a thin wrapper
//                                         that forwards everything and logs
//                                         the calling module, each method
//                                         and its results
//                 Interop=refuse          the query fails (E_NOINTERFACE), as
//                                         it would with no DXVK in the game
//                 Interop=pass            the real interface, as before
//
// The environment variable D3D9PROXY_INTEROP overrides the ini.
#pragma once

#include <windows.h>
#include <unknwn.h>

namespace proxy::interop {

// For an IDirect3D9 QueryInterface. Returns true if riid is one of DXVK's
// IDirect3D9 interop interfaces; then *out and *result are set. `parent` is
// the IDirect3D9 wrapper (the interop object's other interfaces, IUnknown
// included, are its), `real` the real IDirect3D9. `caller` is the return
// address of the game-side call, used to name the module asking.
bool query(IUnknown* parent, IUnknown* real, REFIID riid, void** out, void* caller, HRESULT* result);

}  // namespace proxy::interop
