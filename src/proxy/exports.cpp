// Loads the real D3D9 implementation (DXVK, renamed) and provides the
// proxy's exports. Direct3DCreate9 returns a wrapped IDirect3D9; every other
// export is a naked jump into the real DLL, so its signature doesn't matter.
//
// With GameDxvk=0 (loopback.h, step 4c part 4b) DXVK isn't loaded: the jumps
// go to the stubs below instead, which have DXVK's signatures (they're
// stdcall: each must take its arguments off the stack) and give its answers
// when nothing is registered (no annotations, no shader validator, no 9On12).

#include <windows.h>
#include <d3d9.h>

#include <string>

#include "proxy.h"

namespace {

enum : int {
    kD3DPERF_BeginEvent, kD3DPERF_EndEvent, kD3DPERF_GetStatus, kD3DPERF_QueryRepeatFrame,
    kD3DPERF_SetMarker, kD3DPERF_SetOptions, kD3DPERF_SetRegion, kDebugSetLevel, kDebugSetMute,
    kDirect3D9EnableMaximizedWindowedModeShim, kDirect3DCreate9, kDirect3DCreate9Ex, kDirect3DCreate9On12,
    kDirect3DCreate9On12Ex, kDirect3DShaderValidatorCreate9, kPSGPError, kPSGPSampleTexture, kProcCount
};
const char* const kProcNames[kProcCount] = {
    "D3DPERF_BeginEvent", "D3DPERF_EndEvent", "D3DPERF_GetStatus", "D3DPERF_QueryRepeatFrame",
    "D3DPERF_SetMarker", "D3DPERF_SetOptions", "D3DPERF_SetRegion", "DebugSetLevel", "DebugSetMute",
    "Direct3D9EnableMaximizedWindowedModeShim", "Direct3DCreate9", "Direct3DCreate9Ex", "Direct3DCreate9On12",
    "Direct3DCreate9On12Ex", "Direct3DShaderValidatorCreate9", "PSGPError", "PSGPSampleTexture",
};

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
HMODULE g_real;

// ---- the exports without DXVK (GameDxvk=0) ----
int WINAPI stubBeginEvent(D3DCOLOR, LPCWSTR) { return 0; }
int WINAPI stubEndEvent() { return 0; }
DWORD WINAPI stubGetStatus() { return 0; }
BOOL WINAPI stubQueryRepeatFrame() { return FALSE; }
void WINAPI stubSetMarker(D3DCOLOR, LPCWSTR) {}
void WINAPI stubSetOptions(DWORD) {}
void WINAPI stubSetRegion(D3DCOLOR, LPCWSTR) {}
int WINAPI stubDebugSetLevel() { return 0; }
void WINAPI stubDebugSetMute() {}
int WINAPI stubMaximizedWindowedModeShim(UINT) { return 0; }
IDirect3D9* WINAPI stubCreate9On12(UINT, void*, UINT) { return nullptr; }
HRESULT WINAPI stubCreate9On12Ex(UINT, void*, UINT, IDirect3D9Ex** out)
{
    if (out) *out = nullptr;
    return D3DERR_NOTAVAILABLE;
}
void* WINAPI stubShaderValidatorCreate9() { return nullptr; }
void WINAPI stubPSGPError(void*, DWORD, UINT) {}
void WINAPI stubPSGPSampleTexture(void*, UINT, void*, UINT, void*) {}

void useStubs()
{
    g_proxyProcs[kD3DPERF_BeginEvent] = reinterpret_cast<FARPROC>(&stubBeginEvent);
    g_proxyProcs[kD3DPERF_EndEvent] = reinterpret_cast<FARPROC>(&stubEndEvent);
    g_proxyProcs[kD3DPERF_GetStatus] = reinterpret_cast<FARPROC>(&stubGetStatus);
    g_proxyProcs[kD3DPERF_QueryRepeatFrame] = reinterpret_cast<FARPROC>(&stubQueryRepeatFrame);
    g_proxyProcs[kD3DPERF_SetMarker] = reinterpret_cast<FARPROC>(&stubSetMarker);
    g_proxyProcs[kD3DPERF_SetOptions] = reinterpret_cast<FARPROC>(&stubSetOptions);
    g_proxyProcs[kD3DPERF_SetRegion] = reinterpret_cast<FARPROC>(&stubSetRegion);
    g_proxyProcs[kDebugSetLevel] = reinterpret_cast<FARPROC>(&stubDebugSetLevel);
    g_proxyProcs[kDebugSetMute] = reinterpret_cast<FARPROC>(&stubDebugSetMute);
    g_proxyProcs[kDirect3D9EnableMaximizedWindowedModeShim] = reinterpret_cast<FARPROC>(&stubMaximizedWindowedModeShim);
    g_proxyProcs[kDirect3DCreate9On12] = reinterpret_cast<FARPROC>(&stubCreate9On12);
    g_proxyProcs[kDirect3DCreate9On12Ex] = reinterpret_cast<FARPROC>(&stubCreate9On12Ex);
    g_proxyProcs[kDirect3DShaderValidatorCreate9] = reinterpret_cast<FARPROC>(&stubShaderValidatorCreate9);
    g_proxyProcs[kPSGPError] = reinterpret_cast<FARPROC>(&stubPSGPError);
    g_proxyProcs[kPSGPSampleTexture] = reinterpret_cast<FARPROC>(&stubPSGPSampleTexture);
    // Direct3DCreate9 and Direct3DCreate9Ex are hand-written below.
}

void fail(const std::wstring& message)
{
    proxy::log("FATAL: %s", proxy::narrow(message).c_str());
    MessageBoxW(nullptr, message.c_str(), L"D3D9 proxy (vulkan.dll)", MB_ICONERROR | MB_OK);
}

BOOL CALLBACK loadReal(PINIT_ONCE, PVOID, PVOID*)
{
    proxy::lb::init();  // decides GameDxvk (and the mode) before DXVK would load
    if (!proxy::lb::g_gameDxvk) {
        useStubs();
        proxy::log("real D3D9: none (GameDxvk=0): D3DPERF_* and the other exports are the proxy's stubs");
        return TRUE;
    }
    const std::wstring dir = proxy::moduleDir();
    wchar_t name[MAX_PATH];
    GetPrivateProfileStringW(L"Proxy", L"Real", L"dxvk_d3d9.dll", name, MAX_PATH, (dir + L"D3D9Proxy.ini").c_str());
    const std::wstring path = dir + name;

    g_real = LoadLibraryW(path.c_str());
    if (!g_real) {
        fail(L"Could not load the real D3D9 implementation:\n" + path +
             L"\n\nInstalling the proxy means renaming DXVK's vulkan.dll to dxvk_d3d9.dll first."
             L" See README.md.");
        return TRUE;
    }
    if (g_real == proxy::self()) {
        fail(L"The 'real' D3D9 DLL is the proxy itself: " + path);
        g_real = nullptr;
        return TRUE;
    }
    for (int i = 0; i < kProcCount; ++i) {
        g_proxyProcs[i] = GetProcAddress(g_real, kProcNames[i]);
        if (!g_proxyProcs[i]) proxy::log("warning: the real DLL has no export %s", kProcNames[i]);
    }
    proxy::log("real D3D9: %s", proxy::narrow(path).c_str());
    return TRUE;
}

}  // namespace

extern "C" FARPROC g_proxyProcs[kProxyProcCount] = {};
static_assert(kProcCount == kProxyProcCount, "export table size");

extern "C" void __cdecl proxyEnsureLoaded() { InitOnceExecuteOnce(&g_once, loadReal, nullptr, nullptr); }

// Naked forwarders: preserve every register, make sure the real DLL is
// loaded, then jump to the real function with the caller's stack untouched.
#define FORWARD(name, index)                                         \
    extern "C" __declspec(naked) void proxy_##name()                 \
    {                                                                \
        __asm pushad                                                 \
        __asm call proxyEnsureLoaded                                 \
        __asm popad                                                  \
        __asm jmp dword ptr [g_proxyProcs + 4 * index]               \
    }

FORWARD(D3DPERF_BeginEvent, 0)
FORWARD(D3DPERF_EndEvent, 1)
FORWARD(D3DPERF_GetStatus, 2)
FORWARD(D3DPERF_QueryRepeatFrame, 3)
FORWARD(D3DPERF_SetMarker, 4)
FORWARD(D3DPERF_SetOptions, 5)
FORWARD(D3DPERF_SetRegion, 6)
FORWARD(DebugSetLevel, 7)
FORWARD(DebugSetMute, 8)
FORWARD(Direct3D9EnableMaximizedWindowedModeShim, 9)
FORWARD(Direct3DCreate9On12, 12)
FORWARD(Direct3DCreate9On12Ex, 13)
FORWARD(Direct3DShaderValidatorCreate9, 14)
FORWARD(PSGPError, 15)
FORWARD(PSGPSampleTexture, 16)

static_assert(kDirect3DCreate9 == 10 && kDirect3DCreate9Ex == 11 && kPSGPSampleTexture == 16,
              "FORWARD indices must match the enum");

extern "C" IDirect3D9* WINAPI proxy_Direct3DCreate9(UINT sdkVersion)
{
    proxyEnsureLoaded();
    if (!proxy::lb::g_gameDxvk) {  // the proxy's own IDirect3D9: the render host answers it
        IDirect3D9* d3d = proxy::wrapDirect3D9(nullptr);
        proxy::log("Direct3DCreate9(SDK %u) -> %p%s", sdkVersion, static_cast<void*>(d3d),
                   d3d ? ", the proxy's own (no DXVK in the game)" : ": the render host didn't start (no DXVK in the game)");
        return d3d;
    }
    using Fn = IDirect3D9*(WINAPI*)(UINT);
    auto real = reinterpret_cast<Fn>(g_proxyProcs[kDirect3DCreate9]);
    IDirect3D9* d3d = real ? real(sdkVersion) : nullptr;
    proxy::log("Direct3DCreate9(SDK %u) -> %p%s", sdkVersion, static_cast<void*>(d3d), d3d ? ", wrapped" : "");
    return d3d ? proxy::wrapDirect3D9(d3d) : nullptr;
}

// Not wrapped yet: GTA IV uses Direct3DCreate9. Logged so we know if anything
// takes this path around the proxy.
extern "C" HRESULT WINAPI proxy_Direct3DCreate9Ex(UINT sdkVersion, IDirect3D9Ex** out)
{
    proxyEnsureLoaded();
    if (!proxy::lb::g_gameDxvk) {
        if (out) *out = nullptr;
        proxy::log("Direct3DCreate9Ex(SDK %u) -> D3DERR_NOTAVAILABLE (no DXVK in the game)", sdkVersion);
        return D3DERR_NOTAVAILABLE;
    }
    using Fn = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
    auto real = reinterpret_cast<Fn>(g_proxyProcs[kDirect3DCreate9Ex]);
    const HRESULT hr = real ? real(sdkVersion, out) : E_FAIL;
    proxy::log("Direct3DCreate9Ex(SDK %u) -> 0x%08lX, NOT wrapped (bypasses the proxy)", sdkVersion, hr);
    return hr;
}
