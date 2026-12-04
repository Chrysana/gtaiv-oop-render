// D3D9 pass-through proxy (milestone 1). Installed as vulkan.dll, where
// FusionFix's d3d9.dll switcher loads DXVK from. It loads the real DXVK
// (renamed to dxvk_d3d9.dll), wraps every D3D9 object the game can reach,
// forwards every call unchanged, and logs call statistics.
//
// Wrapping rules (step 1b):
//   - Identity: one wrapper per real object. A map from real object to
//     wrapper makes Get* calls (GetTexture, GetRenderTarget, ...) return the
//     wrapper the game already holds.
//   - Unwrapping: every wrapper has a WrapperCore right after its vtable
//     pointer, starting with two cookies, so unwrap() is a memory read with no
//     lookup.
//   - Lifetime: wrappers keep no reference count of their own; AddRef/Release
//     go to the real object, and the wrapper is freed when the real count
//     reaches zero. Texture surfaces and volumes share their texture's count
//     (D3D9 semantics), so they're linked to the texture's wrapper and freed
//     with it. Implicit objects (swap-chain back buffers, the automatic
//     depth stencil, the implicit swap chain) are owned by the device and
//     outlive a count of zero, so their wrappers are kept until the device
//     recreates them (Reset) or goes away. GTA IV gets and releases its back
//     buffer ~70 times a frame.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <string>
#include <type_traits>
#include <typeinfo>

#include "capture.h"
#include "loopback.h"
#include "shadow.h"
#include "staging.h"

constexpr int kProxyProcCount = 17;
extern "C" FARPROC g_proxyProcs[kProxyProcCount];  // real DLL's exports, by index (exports.cpp)

namespace proxy {

void log(const char* format, ...);
// Logs "first use: <interface>::<method>" (called once per method).
void noteFirstUse(const char* iface, const char* method);
// Logs a QueryInterface that went to the real object (once per interface/IID).
void noteBypass(const char* iface, REFIID riid, HRESULT hr);
std::string narrow(const std::wstring& w);
std::wstring moduleDir();  // folder of this DLL, with a trailing backslash

// Step 4c part 4b (GameDxvk=0, loopback.h): a call that needs a real object
// and has none. Counted per `what` ("IDirect3DTexture9::GetLOD"), the first
// of each logged ("no DXVK: ..."); returns D3DERR_INVALIDCALL, DXVK's answer
// for the calls that get here (a level out of range, a null pointer, an
// index the device doesn't have). An out pointer is cleared first.
HRESULT noReal(const char* what);
template <class T>
HRESULT noReal(const char* what, T** out)
{
    if (out) *out = nullptr;
    return noReal(what);
}
// The same for a method that returns something else: zero of its type.
template <class T>
T noRealValue(const char* what)
{
    if constexpr (std::is_same_v<T, HRESULT>) {
        return noReal(what);
    } else {
        noReal(what);
        if constexpr (!std::is_void_v<T>) return T{};
    }
}
// "calls without a real object (no DXVK): ...", for the end of the session; empty if none.
std::string noRealTotals();
// GameDxvk=0: a Present with no render host to take it (it's gone, or never
// started): D3DERR_DEVICELOST, logged once. The game can't show anything.
HRESULT presentWithoutHost();
HMODULE self();

class Direct3D9Proxy;
class Device9Proxy;
IDirect3D9* wrapDirect3D9(IDirect3D9* real);

// ---- the shared wrapper header ------------------------------------------------

enum class Kind : uint32_t {
#define PROXY_KIND(name) name,
#include "generated/kinds.inc"
#undef PROXY_KIND
};
const char* kindName(Kind k);

constexpr uint32_t kCookie1 = 0x50394433;  // "3D9P"
constexpr uint32_t kCookie2 = 0xC0FFEE42;

struct WrapperCore {
    uint32_t cookie1 = kCookie1;  // must stay first: unwrap() checks these
    uint32_t cookie2 = kCookie2;
    Kind kind{};
    void* real = nullptr;               // the real object (same address for every interface in its chain)
    Device9Proxy* device = nullptr;     // the device wrapper that created it
    void (*destroy)(WrapperCore*) = nullptr;
    void (*setReal)(WrapperCore*, void*) = nullptr;  // a deferred create's real object arrived
    // Texture surfaces/volumes: the texture wrapper whose count they share.
    WrapperCore* parent = nullptr;
    WrapperCore* firstChild = nullptr;
    WrapperCore* nextSibling = nullptr;
    uint32_t handle = lb::kNoHandle;    // loopback mode: the object's handle in the command stream
    uint32_t width = 0, height = 0;     // surfaces: their size (for the shadow's viewport reset)
    bool implicit = false;              // a back buffer, the automatic depth stencil or the implicit
                                        // swap chain: kept at count 0

    // ---- loopback mode only ----
    // The public reference count as the game sees it, counted on the game side
    // (wrappers.cpp). Kept on the root of a shared-count family: a texture
    // surface's AddRef/Release count on its texture.
    LONG refs = 0;
    // Descriptions never change for a given object: filled when the wrapper
    // is created, then GetDesc is answered from here (cache.cpp). Shaders
    // keep their bytecode here instead, for GetFunction (a copy made by a
    // deferred create, freed with the wrapper).
    union {
        D3DSURFACE_DESC surface;
        D3DVOLUME_DESC volume;
        D3DVERTEXBUFFER_DESC vertexBuffer;
        D3DINDEXBUFFER_DESC indexBuffer;
        struct {
            DWORD* code;
            UINT bytes;
        } shader;
    } desc{};
    bool descKnown = false;
    // Vertex declarations: the FVF the device reports while this declaration
    // is set (fixed per declaration): worked out from the elements at a
    // deferred create (deferred_creates.cpp), else learned from the first
    // GetFVF (shadow.cpp).
    bool declFvfKnown = false;
    DWORD declFvf = 0;
    // Textures: the wrapper of each level (cube textures: face * levels +
    // level), filled the first time GetSurfaceLevel & co. return it. The
    // levels are children of this wrapper, so they live exactly as long.
    // Swap chains: their back buffers by index, which are implicit: kept
    // until a Reset, which empties this (dropImplicitWrappers).
    uint32_t levelSlots = 0;
    WrapperCore** levels = nullptr;

    WrapperCore() = default;
    WrapperCore(const WrapperCore&) = delete;
    WrapperCore& operator=(const WrapperCore&) = delete;
    ~WrapperCore()
    {
        delete[] levels;
        if (isShader()) delete[] desc.shader.code;
    }
    bool isShader() const { return kind == Kind::VertexShader || kind == Kind::PixelShader; }
};

// Where the core sits inside every wrapper: right after the vtable pointer.
constexpr size_t kCoreOffset = sizeof(void*);

inline WrapperCore* coreOf(void* object)
{
    return reinterpret_cast<WrapperCore*>(static_cast<char*>(object) + kCoreOffset);
}
inline void* objectOf(WrapperCore* core) { return reinterpret_cast<char*>(core) - kCoreOffset; }

void noteForeign(const char* type);  // an unwrapped object came in (logged once per type)

// Returns the real object behind a wrapper. Anything without the cookies is
// passed through unchanged (and logged once): it came from a path that
// bypasses the proxy.
template <class T>
T* unwrap(T* p)
{
    if (!p) return nullptr;
    WrapperCore* c = coreOf(p);
    if (c->cookie1 == kCookie1 && c->cookie2 == kCookie2) return static_cast<T*>(c->real);
    noteForeign(typeid(T).name());
    return p;
}

// Base for every wrapped object. The core must be the first data member.
template <class Derived, class Iface, Kind K>
class Wrapper : public Iface {
public:
    static constexpr Kind kKind = K;
    using Interface = Iface;

    Wrapper(Iface* real, Device9Proxy* device) : real_(real)
    {
        core_.kind = K;
        core_.real = real;
        core_.device = device;
        core_.destroy = [](WrapperCore* c) { delete static_cast<Derived*>(static_cast<Wrapper*>(objectOf(c))); };
        core_.setReal = [](WrapperCore* c, void* r) {
            static_cast<Wrapper*>(objectOf(c))->real_ = static_cast<Iface*>(r);
            c->real = r;
        };
    }
    WrapperCore core_;
    Iface* realObject() const { return real_; }

protected:
    Device9Proxy* proxyDevice() const { return core_.device; }
    uint32_t proxyHandle() const { return core_.handle; }
    Iface* real_;
};

// Release through a wrapper: if the count reaches zero, frees the wrapper
// (and, for shared-count children, the whole texture's wrappers). In loopback
// mode the count is the game-side one and the real Release is deferred.
ULONG releaseWrapper(WrapperCore* core, IUnknown* real);
// AddRef through a wrapper; in loopback mode, like Release.
ULONG addRefWrapper(WrapperCore* core, IUnknown* real);
// The decoder ran a deferred AddRef/Release: compares the real count with the
// one the game was told. Caller holds the loopback lock.
void checkDeferredRef(const char* op, uint32_t handle, ULONG told, ULONG real);
// One line for the periodic report: game-side reference counts against the real ones.
std::string refcountStats();
std::string refcountTotals();
std::string cacheStats(double frames);  // cache.cpp
std::string cacheTotals();

// Replace a real object returned by a D3D9 call with its wrapper (existing or new).
void wrapOut(IDirect3DSwapChain9** pp, Device9Proxy* device);
void wrapOut(IDirect3DBaseTexture9** pp, Device9Proxy* device);
void wrapOut(IDirect3DTexture9** pp, Device9Proxy* device);
void wrapOut(IDirect3DCubeTexture9** pp, Device9Proxy* device);
void wrapOut(IDirect3DVolumeTexture9** pp, Device9Proxy* device);
void wrapOut(IDirect3DVertexBuffer9** pp, Device9Proxy* device);
void wrapOut(IDirect3DIndexBuffer9** pp, Device9Proxy* device);
void wrapOut(IDirect3DSurface9** pp, Device9Proxy* device);
void wrapOut(IDirect3DVolume9** pp, Device9Proxy* device);
void wrapOut(IDirect3DVertexShader9** pp, Device9Proxy* device);
void wrapOut(IDirect3DPixelShader9** pp, Device9Proxy* device);
void wrapOut(IDirect3DVertexDeclaration9** pp, Device9Proxy* device);
void wrapOut(IDirect3DQuery9** pp, Device9Proxy* device);
void wrapOut(IDirect3DStateBlock9** pp, Device9Proxy* device);
// GetDevice: hand back the device wrapper instead of the real device.
void outDevice(IDirect3DDevice9** pp, Device9Proxy* device);
// GetDevice answered on the game side (loopback mode, step 4c): the device
// wrapper, with a reference added, as DXVK would.
HRESULT gameSideDevice(IDirect3DDevice9** pp, Device9Proxy* device);
// GetContainer: the container's wrapper, for whichever interface was asked for.
void* wrapContainer(void* real, REFIID riid, Device9Proxy* device);

// Deferred creates (deferred_creates.cpp, step 4c): a wrapper with no real
// object yet, a handle and a count of `refs` (null if the handle table is
// full). It's in the identity map under its own address until bindDeferred.
WrapperCore* newDeferredWrapper(Kind k, Device9Proxy* device, LONG refs = 1);
// Part 4a: a texture level made on the game side joins its texture's family
// (it shares the texture's count and goes with it).
void linkChild(WrapperCore* parent, WrapperCore* child);
// Step 4c part 4a: the device's implicit swap chain that the game still holds
// across a Reset (its wrapper wasn't dropped), or null.
WrapperCore* liveImplicitSwapChain(Device9Proxy* device);
// The decoder made a deferred create's real object: binds it to the wrapper.
// Returns false (and logs) if the description predicted from the create's
// arguments differs from the real one, which then replaces it. Caller holds
// the loopback lock.
bool bindDeferred(WrapperCore* c, void* real);

namespace creates {
// DeferCreates is on (read once; logged the first time).
bool deferring();
void readAgain();  // lb::init() fell back to pass-through (5a): deferring() is read again (off)
// Each true if answered on the game side (*pp is the new wrapper; the create
// is queued for whoever runs the stream), false to take the sync path.
bool texture(Device9Proxy& d, UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
             IDirect3DTexture9** pp, HANDLE* shared);
bool cubeTexture(Device9Proxy& d, UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                 IDirect3DCubeTexture9** pp, HANDLE* shared);
bool vertexBuffer(Device9Proxy& d, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** pp,
                  HANDLE* shared);
bool indexBuffer(Device9Proxy& d, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                 IDirect3DIndexBuffer9** pp, HANDLE* shared);
bool vertexShader(Device9Proxy& d, const DWORD* function, IDirect3DVertexShader9** pp);
bool pixelShader(Device9Proxy& d, const DWORD* function, IDirect3DPixelShader9** pp);
bool vertexDeclaration(Device9Proxy& d, const D3DVERTEXELEMENT9* elements, IDirect3DVertexDeclaration9** pp);
// Step 4c part 4a. Each true with the game's result in *hr, false to take the
// sync path. A query (or, with a null pp, the support check), a state block
// (D3DSBT_*), and the state block recorded since BeginStateBlock.
bool query(Device9Proxy& d, D3DQUERYTYPE type, IDirect3DQuery9** pp, HRESULT* hr);
bool stateBlock(Device9Proxy& d, D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** pp, HRESULT* hr);
bool endStateBlock(Device9Proxy& d, IDirect3DStateBlock9** pp, HRESULT* hr);
// A texture level's surface (cube textures: `face`), made on the game side the
// first time the game asks for it and kept in the texture's levels at `slot`
// (cache.cpp). False if it can't be (the texture has no handle or no description).
bool level(Device9Proxy& d, WrapperCore& texture, UINT face, UINT level, UINT slot);
// After CreateDevice and every successful Reset: the device's implicit
// objects get their wrappers on the game side, with the records that bind
// them for whoever runs the stream: the swap chain (or the one the game still
// holds), its back buffers, and the automatic depth stencil. Then the shadow
// state starts from the device's defaults. `pp` is filled in (sizes, format,
// back buffer count). False if deferred creates are off.
bool implicitObjects(Device9Proxy& d, const D3DPRESENT_PARAMETERS& pp, bool atCreate);
// The decoder ran one (loopback lock held): binds the wrapper, or (null) the
// game released it before the create ran.
void bound(WrapperCore* c, void* real);
std::string stats(double frames);
}  // namespace creates

// Called when a device wrapper goes away: frees every wrapper it created.
void purgeDevice(Device9Proxy* device);

// No-draw mode (loopback.h): a surface is being locked (wrappers.cpp). Turns drawing
// back on if the lock may read what the GPU drew; caller holds the loopback lock.
void noDrawSurfaceLock(const WrapperCore& c, DWORD flags);
// Before a Reset: frees the device's implicit wrappers that nothing holds
// (count 0), since Reset replaces those objects, and forgets the cached
// swap chain and back buffers (cache.cpp). Caller holds the loopback lock in
// loopback mode.
void dropImplicitWrappers(Device9Proxy* device);
size_t liveWrappers();
// "Texture 1234 (+56 -12), ...": live wrappers per kind, created/destroyed since the last call.
std::string wrapperStats();

// ---- the hand-written top-level wrappers ---------------------------------------

class Direct3D9Proxy final : public IDirect3D9 {
public:
    // real is null with GameDxvk=0: every answer is the render host's.
    explicit Direct3D9Proxy(IDirect3D9* real) : real_(real) {}

#include "generated/IDirect3D9.inc"

private:
    // GameDxvk=0: the render host makes the device (proxy.cpp).
    HRESULT createWithoutDxvk(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp,
                              IDirect3DDevice9** out);

    IDirect3D9* real_;
    LONG refs_ = 1;  // with no real object: the count, on the game side
};

class Device9Proxy final : public IDirect3DDevice9 {
public:
    Device9Proxy(IDirect3DDevice9* real, Direct3D9Proxy* parent);
    ~Device9Proxy();

    IDirect3DDevice9* realDevice() const { return real_; }
    void onFrame();  // from device or swap-chain Present
    Shadow& shadow() { return shadow_; }  // loopback mode only, under the loopback lock
    uint32_t handle() const { return handle_; }
    // The automatic depth stencil (a real pointer, for telling it apart): set at
    // creation and after every Reset.
    const void* autoDepthStencil() const { return autoDepth_; }

    // Host=present (host.h): the game's own DXVK presents to a hidden window,
    // and the render host into the game's window. These give the game back
    // what it asked for.
    bool offscreen() const { return hidden_ != nullptr; }
    const D3DPRESENT_PARAMETERS& gamePresentParams() const { return gamePP_; }
    // The window the real Present should go to: the caller's override, or the
    // game's window once the host is gone (so the game shows its frames again).
    HWND presentWindow(HWND override);
    // From CreateDevice: the real device is on `hidden`; `game` is what the game asked for.
    void setOffscreen(HWND hidden, HWND gameWindow, const D3DPRESENT_PARAMETERS& game);
    // Present borderless, whatever the game asks for (ROADMAP, step 3): when
    // the game asks for fullscreen, its window becomes a borderless popup
    // covering its monitor, as D3D9 would make it for exclusive fullscreen
    // (but with no mode change; the host's DXVK scales the frame to the
    // window). Back to windowed, or the device going, puts the window's style
    // and place back.
    void showBorderless(bool fullscreen);
    // What the game passed to CreateDevice, for GetCreationParameters
    // (device_queries.cpp): the real device may be on our hidden window.
    void setCreationParameters(const D3DDEVICE_CREATION_PARAMETERS& p) { created_ = p; }
    // Loopback mode, under the loopback lock: the implicit swap chain's
    // wrapper, learned from the first GetSwapChain(0) (cache.cpp); cleared
    // by dropImplicitWrappers before a Reset.
    WrapperCore*& cachedSwapChain() { return swapChain_; }
    // Loopback mode: the device's public reference count, counted on the game
    // side (step 4c part 4a) by DXVK's rule (D3D9DeviceChild): the game's own
    // AddRef/Release, plus one for every object of the device whose count is
    // above 0. wrappers.cpp calls this when a count leaves or reaches 0.
    void childRefs(LONG delta) { InterlockedAdd(&refs_, delta); }
    // The present parameters as the game sees them, filled in (sizes, format,
    // back buffer count): from CreateDevice and every successful Reset. For
    // the implicit swap chain's GetPresentParameters.
    const D3DPRESENT_PARAMETERS& presentParams() const { return filledPP_; }
    void setPresentParams(const D3DPRESENT_PARAMETERS& p) { filledPP_ = p; }

#include "generated/IDirect3DDevice9.inc"

private:
    Device9Proxy* proxyDevice() { return this; }
    uint32_t proxyHandle() const { return handle_; }
    void report(double seconds);

    void findAutoDepthStencil();
    // GameDxvk=0: Reset and Present without a real device (proxy.cpp).
    HRESULT resetWithoutDxvk(D3DPRESENT_PARAMETERS* pp);

    IDirect3DDevice9* real_;  // null with GameDxvk=0
    D3DDEVICE_CREATION_PARAMETERS created_{};
    const void* autoDepth_ = nullptr;
    WrapperCore* swapChain_ = nullptr;
    uint32_t handle_ = lb::kNoHandle;  // loopback mode
    LONG refs_ = 0;                    // loopback mode: see childRefs
    D3DPRESENT_PARAMETERS filledPP_{};
    Shadow shadow_;
    Direct3D9Proxy* parent_;  // holds a reference for the device's lifetime

    // Host=present
    HWND hidden_ = nullptr;      // the real device's window (ours)
    HWND gameWindow_ = nullptr;  // the game's device window
    D3DPRESENT_PARAMETERS gamePP_{};
    bool fellBack_ = false;      // the host went away: presenting to the game's window
    bool borderless_ = false;    // the game's window is ours to put back:
    LONG_PTR savedStyle_ = 0, savedExStyle_ = 0;
    RECT savedRect_{};

    // Per-frame statistics, touched only from Present (the render thread).
    double reportSeconds_ = 10;  // D3D9Proxy.ini [Proxy] ReportSeconds
    LONG64 lastReport_ = 0;
    unsigned frames_ = 0;
    unsigned reports_ = 0;
};

// ---- the generated object wrappers --------------------------------------------

#include "generated/wrapper_classes.inc"

}  // namespace proxy
