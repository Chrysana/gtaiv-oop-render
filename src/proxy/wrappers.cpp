// The object-identity map and the lifetime rules for wrapped D3D9 objects.

#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "proxy.h"

namespace proxy {
namespace {

// real object -> its wrapper's core. Guarded by g_lock: shared for lookups,
// exclusive for inserts and for Release (so a real count reaching zero and
// the wrapper's removal happen together).
SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<void*, WrapperCore*> g_map;

// Per-kind bookkeeping (under g_lock) for the stats report.
constexpr int kKinds = 0
#define PROXY_KIND(name) +1
#include "generated/kinds.inc"
#undef PROXY_KIND
    ;
unsigned g_live[kKinds], g_created[kKinds], g_destroyed[kKinds];
unsigned g_reportedCreated[kKinds], g_reportedDestroyed[kKinds];

void countCreated(Kind k)
{
    ++g_live[static_cast<int>(k)];
    ++g_created[static_cast<int>(k)];
}
void countDestroyed(Kind k)
{
    --g_live[static_cast<int>(k)];
    ++g_destroyed[static_cast<int>(k)];
}

// The wrapper that holds a shared-count family's reference count.
WrapperCore* rootOf(WrapperCore* c)
{
    while (c->parent) c = c->parent;
    return c;
}

// ---- game-side reference counts (loopback mode) -----------------------------------
// Every real AddRef/Release in loopback mode happens under the loopback lock
// (sync calls hold it, and addRefWrapper/releaseWrapper take it), so the
// game-side count and the real one change in the same order.
unsigned long long g_refOps, g_refMismatches, g_refReportedOps, g_refReportedMismatches;

// Compares the game-side count with the count the real object returned. A
// mismatch is logged and the game-side count follows the real one, so one
// mistake isn't reported over and over.
void checkRefs(WrapperCore* root, const char* op, LONG mine, ULONG real)
{
    ++g_refOps;
    if (mine == static_cast<LONG>(real)) return;
    if (g_refMismatches++ < 40)
        log("refcount mismatch: %s %s: game side %ld, real %lu", kindName(root->kind), op, mine, real);
    root->refs = static_cast<LONG>(real);
}

// The current public count of a real object (it holds at least one reference).
ULONG probeRefs(IUnknown* real)
{
    real->AddRef();
    return real->Release();
}

// What a new wrapper can learn once and keep: descriptions and level counts.
void fillCaches(WrapperCore& c, IDirect3DSurface9* r) { c.descKnown = SUCCEEDED(r->GetDesc(&c.desc.surface)); }
void fillCaches(WrapperCore& c, IDirect3DVolume9* r) { c.descKnown = SUCCEEDED(r->GetDesc(&c.desc.volume)); }
void fillCaches(WrapperCore& c, IDirect3DVertexBuffer9* r) { c.descKnown = SUCCEEDED(r->GetDesc(&c.desc.vertexBuffer)); }
void fillCaches(WrapperCore& c, IDirect3DIndexBuffer9* r) { c.descKnown = SUCCEEDED(r->GetDesc(&c.desc.indexBuffer)); }
void fillCaches(WrapperCore& c, IDirect3DTexture9* r) { c.levelSlots = r->GetLevelCount(); }
void fillCaches(WrapperCore& c, IDirect3DVolumeTexture9* r) { c.levelSlots = r->GetLevelCount(); }
void fillCaches(WrapperCore& c, IDirect3DCubeTexture9* r) { c.levelSlots = 6 * r->GetLevelCount(); }
template <class I>
void fillCaches(WrapperCore&, I*)
{
}

WrapperCore* findLocked(void* real)
{
    auto it = g_map.find(real);
    return it == g_map.end() ? nullptr : it->second;
}

void unlinkFromParent(WrapperCore* c)
{
    if (!c->parent) return;
    for (WrapperCore** p = &c->parent->firstChild; *p; p = &(*p)->nextSibling)
        if (*p == c) {
            *p = c->nextSibling;
            break;
        }
    c->parent = nullptr;
    c->nextSibling = nullptr;
}

// Frees a wrapper and its children. Caller holds g_lock exclusively.
void destroyTreeLocked(WrapperCore* c)
{
    while (WrapperCore* child = c->firstChild) {
        unlinkFromParent(child);
        destroyTreeLocked(child);
    }
    unlinkFromParent(c);
    auto it = g_map.find(c->real);
    if (it != g_map.end() && it->second == c) g_map.erase(it);
    if (lb::g_enabled && c->device) c->device->shadow().forget(c);  // caller holds the loopback lock
    cap::onDestroy(c);
    lb::freeHandle(c->handle);
    countDestroyed(c->kind);
    c->destroy(c);
}

// Texture surfaces and volumes: the real container texture, or null.
IUnknown* textureContainerOf(IDirect3DSurface9* s)
{
    IDirect3DBaseTexture9* t = nullptr;
    if (FAILED(s->GetContainer(IID_IDirect3DBaseTexture9, reinterpret_cast<void**>(&t))) || !t) return nullptr;
    t->Release();  // the surface keeps it alive (shared count), so this never frees it
    return t;
}
IUnknown* textureContainerOf(IDirect3DVolume9* v)
{
    IDirect3DVolumeTexture9* t = nullptr;
    if (FAILED(v->GetContainer(IID_IDirect3DVolumeTexture9, reinterpret_cast<void**>(&t))) || !t) return nullptr;
    t->Release();
    return t;
}
template <class I>
IUnknown* textureContainerOf(I*)
{
    return nullptr;  // only surfaces and volumes belong to textures
}

// Returns the wrapper for a real object, creating it if needed.
template <class W, class I>
I* getOrWrap(I* real, Device9Proxy* device)
{
    if (!real) return nullptr;
    // Every caller got this object from a D3D9 call that added a reference:
    // in loopback mode that reference is counted on the game side here.
    AcquireSRWLockShared(&g_lock);
    WrapperCore* found = findLocked(real);
    if (found && found->kind == W::kKind && lb::g_enabled) InterlockedIncrement(&rootOf(found)->refs);
    ReleaseSRWLockShared(&g_lock);
    if (found && found->kind == W::kKind) return static_cast<I*>(static_cast<W*>(objectOf(found)));

    IUnknown* container = textureContainerOf(real);  // outside the lock: calls into DXVK
    auto* w = new W(static_cast<typename W::Interface*>(real), device);
    if constexpr (std::is_same_v<W, SurfaceProxy>) {
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(real->GetDesc(&desc))) {
            w->core_.width = desc.Width;
            w->core_.height = desc.Height;
        }
    }
    if constexpr (std::is_same_v<W, SurfaceProxy>) {
        // Back buffers (their container is a swap chain) and the automatic
        // depth stencil belong to the device: their wrappers survive a count of 0.
        IDirect3DSwapChain9* chain = nullptr;
        if (SUCCEEDED(real->GetContainer(IID_IDirect3DSwapChain9, reinterpret_cast<void**>(&chain))) && chain) {
            chain->Release();
            w->core_.implicit = true;
        } else if (device && real == device->autoDepthStencil()) {
            w->core_.implicit = true;
        }
    }
    if (lb::g_enabled) {
        fillCaches(w->core_, real);
        w->core_.refs = static_cast<LONG>(probeRefs(real));  // a texture level uses its texture's count instead
    }

    AcquireSRWLockExclusive(&g_lock);
    found = findLocked(real);
    if (found && found->kind == W::kKind) {  // another thread won the race
        if (lb::g_enabled) InterlockedIncrement(&rootOf(found)->refs);
        ReleaseSRWLockExclusive(&g_lock);
        delete w;
        return static_cast<I*>(static_cast<W*>(objectOf(found)));
    }
    if (found)  // a stale entry for a destroyed object whose address was reused
        log("warning: replacing a stale %s wrapper for %p with a %s wrapper", kindName(found->kind), real,
            kindName(W::kKind));
    g_map[real] = &w->core_;
    if (lb::g_enabled) w->core_.handle = lb::allocHandle(real);
    countCreated(W::kKind);
    if (container) {
        if (WrapperCore* parent = findLocked(container)) {
            w->core_.parent = parent;
            w->core_.nextSibling = parent->firstChild;
            parent->firstChild = &w->core_;
            if (lb::g_enabled) InterlockedIncrement(&rootOf(parent)->refs);  // the shared count went up
        } else {
            log("warning: %s %p belongs to texture %p, which has no wrapper", kindName(W::kKind), real, container);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return static_cast<I*>(w);
}

template <class W, class I>
void wrapOutAs(I** pp, Device9Proxy* device)
{
    if (pp && *pp) *pp = getOrWrap<W>(*pp, device);
}

// A base texture of unknown concrete type: ask it.
IDirect3DBaseTexture9* wrapBaseTexture(IDirect3DBaseTexture9* real, Device9Proxy* device)
{
    if (!real) return nullptr;
    switch (real->GetType()) {
    case D3DRTYPE_TEXTURE:
        return getOrWrap<TextureProxy>(static_cast<IDirect3DTexture9*>(real), device);
    case D3DRTYPE_CUBETEXTURE:
        return getOrWrap<CubeTextureProxy>(static_cast<IDirect3DCubeTexture9*>(real), device);
    case D3DRTYPE_VOLUMETEXTURE:
        return getOrWrap<VolumeTextureProxy>(static_cast<IDirect3DVolumeTexture9*>(real), device);
    default:
        log("warning: base texture %p of unknown type %d left unwrapped", static_cast<void*>(real), real->GetType());
        return real;
    }
}

}  // namespace

const char* kindName(Kind k)
{
    static const char* const kNames[] = {
#define PROXY_KIND(name) #name,
#include "generated/kinds.inc"
#undef PROXY_KIND
    };
    const auto i = static_cast<size_t>(k);
    return i < _countof(kNames) ? kNames[i] : "?";
}

void noteForeign(const char* type)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::set<std::string> seen;
    AcquireSRWLockExclusive(&lock);
    const bool first = seen.insert(type).second;
    ReleaseSRWLockExclusive(&lock);
    if (first) log("warning: an unwrapped %s was passed in and forwarded as is (it bypassed the proxy)", type);
}

ULONG releaseWrapper(WrapperCore* core, IUnknown* real)
{
    // Loopback: queued commands may still use this object, so run them before
    // the real count can reach zero. (The lock order is loopback, then the map.)
    lb::SyncScope sync;
    AcquireSRWLockExclusive(&g_lock);
    const ULONG n = real->Release();
    if (lb::g_enabled) {
        WrapperCore* root = rootOf(core);
        checkRefs(root, "Release", InterlockedDecrement(&root->refs), n);
    }
    if (n == 0) {
        // A texture surface's count is its texture's: zero means the texture
        // is gone too, so free from the top. An implicit surface stays alive
        // in the device, and so does its wrapper.
        WrapperCore* victim = core;
        while (victim->parent) victim = victim->parent;
        if (!victim->implicit) destroyTreeLocked(victim);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return n;
}

ULONG addRefWrapper(WrapperCore* core, IUnknown* real)
{
    if (!lb::g_enabled) return real->AddRef();
    lb::lock();  // no flush: AddRef can't free anything
    const ULONG n = real->AddRef();
    AcquireSRWLockShared(&g_lock);
    WrapperCore* root = rootOf(core);
    checkRefs(root, "AddRef", InterlockedIncrement(&root->refs), n);
    ReleaseSRWLockShared(&g_lock);
    lb::unlock();
    return n;
}

std::string refcountTotals()
{
    lb::lock();
    char line[160];
    snprintf(line, sizeof line, "refcount totals: %llu AddRef/Release checked, %llu mismatches", g_refOps,
             g_refMismatches);
    lb::unlock();
    return line;
}

std::string refcountStats()
{
    if (!lb::g_enabled) return {};
    lb::lock();
    const unsigned long long ops = g_refOps - g_refReportedOps, bad = g_refMismatches - g_refReportedMismatches;
    g_refReportedOps = g_refOps;
    g_refReportedMismatches = g_refMismatches;
    const unsigned long long total = g_refMismatches;
    lb::unlock();
    char line[200];
    snprintf(line, sizeof line,
             "refcounts: %llu AddRef/Release checked against DXVK this interval, mismatches %llu this interval, %llu "
             "in total",
             ops, bad, total);
    return line;
}

void wrapOut(IDirect3DSwapChain9** pp, Device9Proxy* d) { wrapOutAs<SwapChainProxy>(pp, d); }
void wrapOut(IDirect3DTexture9** pp, Device9Proxy* d) { wrapOutAs<TextureProxy>(pp, d); }
void wrapOut(IDirect3DCubeTexture9** pp, Device9Proxy* d) { wrapOutAs<CubeTextureProxy>(pp, d); }
void wrapOut(IDirect3DVolumeTexture9** pp, Device9Proxy* d) { wrapOutAs<VolumeTextureProxy>(pp, d); }
void wrapOut(IDirect3DVertexBuffer9** pp, Device9Proxy* d) { wrapOutAs<VertexBufferProxy>(pp, d); }
void wrapOut(IDirect3DIndexBuffer9** pp, Device9Proxy* d) { wrapOutAs<IndexBufferProxy>(pp, d); }
void wrapOut(IDirect3DSurface9** pp, Device9Proxy* d) { wrapOutAs<SurfaceProxy>(pp, d); }
void wrapOut(IDirect3DVolume9** pp, Device9Proxy* d) { wrapOutAs<VolumeProxy>(pp, d); }
void wrapOut(IDirect3DVertexShader9** pp, Device9Proxy* d) { wrapOutAs<VertexShaderProxy>(pp, d); }
void wrapOut(IDirect3DPixelShader9** pp, Device9Proxy* d) { wrapOutAs<PixelShaderProxy>(pp, d); }
void wrapOut(IDirect3DVertexDeclaration9** pp, Device9Proxy* d) { wrapOutAs<VertexDeclarationProxy>(pp, d); }
void wrapOut(IDirect3DQuery9** pp, Device9Proxy* d) { wrapOutAs<QueryProxy>(pp, d); }
void wrapOut(IDirect3DStateBlock9** pp, Device9Proxy* d) { wrapOutAs<StateBlockProxy>(pp, d); }

void wrapOut(IDirect3DBaseTexture9** pp, Device9Proxy* d)
{
    if (pp && *pp) *pp = wrapBaseTexture(*pp, d);
}

void outDevice(IDirect3DDevice9** pp, Device9Proxy* device)
{
    if (!pp || !*pp) return;
    if (*pp == device->realDevice()) {
        *pp = device;  // the real call's AddRef already counts for the wrapper
        return;
    }
    log("warning: GetDevice returned device %p, not the wrapped device's %p; left unwrapped", static_cast<void*>(*pp),
        static_cast<void*>(device->realDevice()));
}

void* wrapContainer(void* real, REFIID riid, Device9Proxy* device)
{
    if (!real) return nullptr;
    if (real == device->realDevice()) return static_cast<IDirect3DDevice9*>(device);
    if (riid == IID_IDirect3DSwapChain9) return getOrWrap<SwapChainProxy>(static_cast<IDirect3DSwapChain9*>(real), device);
    if (riid == IID_IDirect3DBaseTexture9 || riid == IID_IDirect3DTexture9 || riid == IID_IDirect3DCubeTexture9 ||
        riid == IID_IDirect3DVolumeTexture9)
        return wrapBaseTexture(static_cast<IDirect3DBaseTexture9*>(real), device);
    // Any other interface (e.g. IUnknown): use the existing wrapper if there is one.
    AcquireSRWLockShared(&g_lock);
    WrapperCore* found = findLocked(real);
    if (found && lb::g_enabled) InterlockedIncrement(&rootOf(found)->refs);  // GetContainer added a reference
    ReleaseSRWLockShared(&g_lock);
    if (found) return objectOf(found);
    noteBypass("GetContainer", riid, S_OK);
    return real;
}

void purgeDevice(Device9Proxy* device)
{
    AcquireSRWLockExclusive(&g_lock);
    std::vector<WrapperCore*> mine;
    for (const auto& [real, core] : g_map)
        if (core->device == device) mine.push_back(core);
    for (WrapperCore* c : mine) {
        g_map.erase(c->real);
        if (lb::g_enabled) device->shadow().forget(c);
        cap::onDestroy(c);
        lb::freeHandle(c->handle);
        c->parent = c->firstChild = c->nextSibling = nullptr;
        countDestroyed(c->kind);
        c->destroy(c);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!mine.empty()) log("device released with %zu wrappers still alive; freed them", mine.size());
}

void dropImplicitWrappers(Device9Proxy* device)
{
    AcquireSRWLockExclusive(&g_lock);
    std::vector<WrapperCore*> idle;
    for (const auto& [real, core] : g_map) {
        if (core->device != device || !core->implicit) continue;
        auto* unknown = static_cast<IUnknown*>(core->real);
        unknown->AddRef();
        if (unknown->Release() == 0) idle.push_back(core);  // nothing holds it: Reset replaces it
    }
    for (WrapperCore* c : idle) destroyTreeLocked(c);
    ReleaseSRWLockExclusive(&g_lock);
}

size_t liveWrappers()
{
    AcquireSRWLockShared(&g_lock);
    const size_t n = g_map.size();
    ReleaseSRWLockShared(&g_lock);
    return n;
}

std::string wrapperStats()
{
    std::string out;
    AcquireSRWLockExclusive(&g_lock);
    for (int k = 0; k < kKinds; ++k) {
        const unsigned created = g_created[k] - g_reportedCreated[k];
        const unsigned destroyed = g_destroyed[k] - g_reportedDestroyed[k];
        g_reportedCreated[k] = g_created[k];
        g_reportedDestroyed[k] = g_destroyed[k];
        if (!g_live[k] && !created && !destroyed) continue;
        char buf[96];
        snprintf(buf, sizeof buf, "%s%s %u (+%u -%u)", out.empty() ? "" : ", ", kindName(static_cast<Kind>(k)),
                 g_live[k], created, destroyed);
        out += buf;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return out;
}

// ---- hand-written methods of generated wrappers ----------------------------------

HRESULT STDMETHODCALLTYPE SwapChainProxy::Present(CONST RECT* src, CONST RECT* dst, HWND window, CONST RGNDATA* dirty,
                                                  DWORD flags)
{
    countCall(kIdx_Present);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_Present);
    proxyDevice()->onFrame();
    const HRESULT hr = real_->Present(src, dst, window, dirty, flags);
    if (cap::g_on && sync.active()) {
        capture_Present(proxyHandle(), src, dst, window, dirty, flags, static_cast<uint32_t>(hr));
        cap::onPresent();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SurfaceProxy::GetContainer(REFIID riid, void** out)
{
    countCall(kIdx_GetContainer);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetContainer);
    const HRESULT hr = real_->GetContainer(riid, out);
    if (SUCCEEDED(hr) && out) *out = wrapContainer(*out, riid, proxyDevice());
    if (cap::g_on && sync.active()) capture_GetContainer(proxyHandle(), riid, out, static_cast<uint32_t>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE VolumeProxy::GetContainer(REFIID riid, void** out)
{
    countCall(kIdx_GetContainer);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetContainer);
    const HRESULT hr = real_->GetContainer(riid, out);
    if (SUCCEEDED(hr) && out) *out = wrapContainer(*out, riid, proxyDevice());
    if (cap::g_on && sync.active()) capture_GetContainer(proxyHandle(), riid, out, static_cast<uint32_t>(hr));
    return hr;
}

}  // namespace proxy
