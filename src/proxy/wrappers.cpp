// The object-identity map and the lifetime rules for wrapped D3D9 objects.

#include <cstring>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "host.h"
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

// The device's count follows its objects' (DXVK's D3D9DeviceChild, step 4c
// part 4a): an object whose count leaves 0 adds a reference to its device,
// and one whose count reaches 0 releases it. `after` is the family's new
// count, `delta` how much it changed by.
void deviceFollows(WrapperCore* root, LONG after, LONG delta)
{
    if (!lb::g_enabled || !root->device || delta == 0) return;
    const LONG before = after - delta;
    if (before <= 0 && after > 0)
        root->device->childRefs(1);
    else if (before > 0 && after <= 0)
        root->device->childRefs(-1);
}

// Adds one to a family's count (the game got another reference).
void addFamilyRef(WrapperCore* root) { deviceFollows(root, InterlockedIncrement(&root->refs), 1); }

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
// Textures: the level count, and level 0's description (the other levels'
// are computed from it, cache.cpp).
void fillCaches(WrapperCore& c, IDirect3DTexture9* r)
{
    c.levelSlots = r->GetLevelCount();
    c.descKnown = SUCCEEDED(r->GetLevelDesc(0, &c.desc.surface));
}
void fillCaches(WrapperCore& c, IDirect3DVolumeTexture9* r)
{
    c.levelSlots = r->GetLevelCount();
    c.descKnown = SUCCEEDED(r->GetLevelDesc(0, &c.desc.volume));
}
void fillCaches(WrapperCore& c, IDirect3DCubeTexture9* r)
{
    c.levelSlots = 6 * r->GetLevelCount();
    c.descKnown = SUCCEEDED(r->GetLevelDesc(0, &c.desc.surface));
}
template <class I>
void fillCaches(WrapperCore&, I*)
{
}

// A wrapper's key in g_map: its real object, or (a deferred create not run
// yet) its own core.
void* mapKey(WrapperCore* c) { return c->real ? c->real : c; }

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

// Handles of destroyed wrappers, to be freed in the command stream (loopback mode).
using Freed = std::vector<uint32_t>;

// Frees a wrapper and its children. Caller holds g_lock exclusively (and the
// loopback lock in loopback mode). In loopback mode the handles aren't freed
// here: they go into `freed`, and the caller passes them to freeInStream once
// it has let go of g_lock, so the queued commands that still use them (and the
// deferred Release itself) run first.
void destroyTreeLocked(WrapperCore* c, Freed& freed)
{
    while (WrapperCore* child = c->firstChild) {
        unlinkFromParent(child);
        destroyTreeLocked(child, freed);
    }
    unlinkFromParent(c);
    auto it = g_map.find(mapKey(c));
    if (it != g_map.end() && it->second == c) g_map.erase(it);
    if (lb::g_enabled && !c->real && c->handle != lb::kNoHandle) lb::forgetPending(c->handle);
    if (lb::g_enabled && c->device) c->device->shadow().forget(c);
    cap::onDestroy(c);
    staging::onDestroy(c);
    if (lb::g_enabled && c->handle != lb::kNoHandle) freed.push_back(c->handle);
    countDestroyed(c->kind);
    c->destroy(c);
}

// A FreeHandle command per handle. Caller holds the loopback lock, not g_lock
// (an Encoder may flush).
void freeInStream(const Freed& freed)
{
    for (uint32_t h : freed) lb::Encoder e(lb::Op::FreeHandle, h, 0);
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
    if (found && found->kind == W::kKind && lb::g_enabled) addFamilyRef(rootOf(found));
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
    if constexpr (std::is_same_v<W, SwapChainProxy>) {
        // The device's implicit swap chain is the device's too (an additional
        // swap chain isn't): its wrapper survives a count of 0.
        IDirect3DSwapChain9* first = nullptr;
        if (device && SUCCEEDED(device->realDevice()->GetSwapChain(0, &first)) && first) {
            w->core_.implicit = first == real;
            first->Release();
        }
    }
    if (lb::g_enabled) {
        fillCaches(w->core_, real);
        w->core_.refs = static_cast<LONG>(probeRefs(real));  // a texture level uses its texture's count instead
    }

    AcquireSRWLockExclusive(&g_lock);
    found = findLocked(real);
    if (found && found->kind == W::kKind) {  // another thread won the race
        if (lb::g_enabled) addFamilyRef(rootOf(found));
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
    bool linked = false;
    if (container) {
        if (WrapperCore* parent = findLocked(container)) {
            w->core_.parent = parent;
            w->core_.nextSibling = parent->firstChild;
            parent->firstChild = &w->core_;
            if (lb::g_enabled) addFamilyRef(rootOf(parent));  // the shared count went up
            linked = true;
        } else {
            log("warning: %s %p belongs to texture %p, which has no wrapper", kindName(W::kKind), real, container);
        }
    }
    if (!linked) deviceFollows(&w->core_, w->core_.refs, w->core_.refs);  // its count left 0 with the call
    ReleaseSRWLockExclusive(&g_lock);
    return static_cast<I*>(w);
}

// A deferred create's wrapper: no real object yet (see proxy.h).
template <class W>
WrapperCore* newDeferred(Device9Proxy* device, LONG refs)
{
    auto* w = new W(nullptr, device);
    const uint32_t h = lb::allocHandle(nullptr);
    if (h == lb::kNoHandle) {
        delete w;
        return nullptr;
    }
    w->core_.handle = h;
    w->core_.refs = refs;
    AcquireSRWLockExclusive(&g_lock);
    g_map[&w->core_] = &w->core_;
    countCreated(W::kKind);
    deviceFollows(&w->core_, refs, refs);
    ReleaseSRWLockExclusive(&g_lock);
    return &w->core_;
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

// Release and AddRef. In loopback mode the game is answered from the
// game-side count and the real call becomes a command (Ref_Release /
// Ref_AddRef) carrying that answer, which the decoder checks against the real
// count (checkDeferredRef). When the game-side count reaches zero the wrapper
// is destroyed right away and its handles are freed by FreeHandle commands
// after the Release, so commands queued before it still find the object.
//
// An object without a handle (the handle table filled up) can't be named in a
// command: it takes the direct path below, as pass-through mode does.
//
// A texture surface's count is its texture's: zero means the texture is gone
// too, so the wrappers are freed from the top. An implicit surface stays alive
// in the device, and so does its wrapper.
ULONG releaseWrapper(WrapperCore* core, IUnknown* real)
{
    Freed freed;
    if (!lb::g_enabled || core->handle == lb::kNoHandle) {
        lb::SyncScope sync;  // loopback: queued commands may still use the object
        AcquireSRWLockExclusive(&g_lock);
        const ULONG n = real->Release();
        WrapperCore* root = rootOf(core);
        if (lb::g_enabled) {
            const LONG mine = InterlockedDecrement(&root->refs);
            deviceFollows(root, mine, -1);
            checkRefs(root, "Release", mine, n);
        }
        if (n == 0 && !root->implicit) destroyTreeLocked(root, freed);
        ReleaseSRWLockExclusive(&g_lock);
        for (uint32_t h : freed) lb::freeHandle(h);  // everything queued has run
        return n;
    }
    lb::lock();  // the lock order is loopback, then the map
    AcquireSRWLockExclusive(&g_lock);
    WrapperCore* root = rootOf(core);
    const LONG n = InterlockedDecrement(&root->refs);
    deviceFollows(root, n, -1);
    const uint32_t h = core->handle;
    if (n == 0 && !root->implicit) destroyTreeLocked(root, freed);  // core may be gone now
    ReleaseSRWLockExclusive(&g_lock);
    {
        lb::Encoder e(lb::Op::Ref_Release, h, 4);
        e.put(static_cast<uint32_t>(n));
    }
    freeInStream(freed);
    lb::unlock();
    return n > 0 ? static_cast<ULONG>(n) : 0;
}

ULONG addRefWrapper(WrapperCore* core, IUnknown* real)
{
    if (!lb::g_enabled) return real->AddRef();
    lb::lock();
    if (core->handle == lb::kNoHandle) {  // no flush: AddRef can't free anything
        const ULONG n = real->AddRef();
        AcquireSRWLockShared(&g_lock);
        WrapperCore* root = rootOf(core);
        const LONG mine = InterlockedIncrement(&root->refs);
        deviceFollows(root, mine, 1);
        checkRefs(root, "AddRef", mine, n);
        ReleaseSRWLockShared(&g_lock);
        lb::unlock();
        return n;
    }
    AcquireSRWLockShared(&g_lock);
    WrapperCore* root = rootOf(core);
    const LONG n = InterlockedIncrement(&root->refs);
    deviceFollows(root, n, 1);
    ReleaseSRWLockShared(&g_lock);
    {
        lb::Encoder e(lb::Op::Ref_AddRef, core->handle, 4);
        e.put(static_cast<uint32_t>(n));
    }
    lb::unlock();
    return static_cast<ULONG>(n);
}

void checkDeferredRef(const char* op, uint32_t handle, ULONG told, ULONG real)
{
    ++g_refOps;
    if (told == real) return;
    if (g_refMismatches++ < 40)
        log("refcount mismatch: deferred %s of handle %u: the game was told %lu, real %lu", op, handle, told, real);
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

WrapperCore* newDeferredWrapper(Kind k, Device9Proxy* device, LONG refs)
{
    switch (k) {
    case Kind::Texture: return newDeferred<TextureProxy>(device, refs);
    case Kind::CubeTexture: return newDeferred<CubeTextureProxy>(device, refs);
    case Kind::VertexBuffer: return newDeferred<VertexBufferProxy>(device, refs);
    case Kind::IndexBuffer: return newDeferred<IndexBufferProxy>(device, refs);
    case Kind::VertexShader: return newDeferred<VertexShaderProxy>(device, refs);
    case Kind::PixelShader: return newDeferred<PixelShaderProxy>(device, refs);
    case Kind::VertexDeclaration: return newDeferred<VertexDeclarationProxy>(device, refs);
    case Kind::SwapChain: return newDeferred<SwapChainProxy>(device, refs);
    case Kind::Surface: return newDeferred<SurfaceProxy>(device, refs);
    case Kind::Query: return newDeferred<QueryProxy>(device, refs);
    case Kind::StateBlock: return newDeferred<StateBlockProxy>(device, refs);
    default: return nullptr;
    }
}

void linkChild(WrapperCore* parent, WrapperCore* child)
{
    AcquireSRWLockExclusive(&g_lock);
    child->parent = parent;
    child->nextSibling = parent->firstChild;
    parent->firstChild = child;
    ReleaseSRWLockExclusive(&g_lock);
}

WrapperCore* liveImplicitSwapChain(Device9Proxy* device)
{
    AcquireSRWLockShared(&g_lock);
    WrapperCore* found = nullptr;
    for (const auto& [key, core] : g_map)
        if (core->device == device && core->kind == Kind::SwapChain && core->implicit) found = core;
    ReleaseSRWLockShared(&g_lock);
    return found;
}

bool bindDeferred(WrapperCore* c, void* real)
{
    // What DXVK says, against what the game was told from the arguments.
    WrapperCore probe;
    switch (c->kind) {
    case Kind::Texture: fillCaches(probe, static_cast<IDirect3DTexture9*>(real)); break;
    case Kind::CubeTexture: fillCaches(probe, static_cast<IDirect3DCubeTexture9*>(real)); break;
    case Kind::VertexBuffer: fillCaches(probe, static_cast<IDirect3DVertexBuffer9*>(real)); break;
    case Kind::IndexBuffer: fillCaches(probe, static_cast<IDirect3DIndexBuffer9*>(real)); break;
    case Kind::Surface:  // a back buffer, the automatic depth stencil or a texture level (part 4a)
        if (c->descKnown) fillCaches(probe, static_cast<IDirect3DSurface9*>(real));
        break;
    default: break;
    }
    const bool same = !probe.descKnown || (probe.levelSlots == c->levelSlots &&
                                           std::memcmp(&probe.desc, &c->desc, sizeof c->desc) == 0);
    AcquireSRWLockExclusive(&g_lock);
    auto it = g_map.find(c);
    if (it != g_map.end() && it->second == c) g_map.erase(it);
    g_map[real] = c;
    c->setReal(c, real);
    if (!same) {
        c->desc = probe.desc;
        if (!c->levels) c->levelSlots = probe.levelSlots;  // (no level wrapper can exist before the bind)
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!same) {
        static unsigned logged = 0;
        if (logged++ < 20) {
            const D3DSURFACE_DESC& p = c->desc.surface;  // now DXVK's
            log("deferred create: the description the game was given differs from DXVK's (%s; DXVK: format %d, "
                "usage 0x%lX, pool %d, %ux%u, %u level slots); DXVK's is used from here",
                kindName(c->kind), p.Format, p.Usage, p.Pool, p.Width, p.Height, probe.levelSlots);
        }
    }
    return same;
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
        if (lb::g_enabled) device->childRefs(1);  // and on the game side (part 4a)
        return;
    }
    log("warning: GetDevice returned device %p, not the wrapped device's %p; left unwrapped", static_cast<void*>(*pp),
        static_cast<void*>(device->realDevice()));
}

HRESULT gameSideDevice(IDirect3DDevice9** pp, Device9Proxy* device)
{
    if (!pp) return D3DERR_INVALIDCALL;
    device->AddRef();
    *pp = device;
    return D3D_OK;
}

void* wrapContainer(void* real, REFIID riid, Device9Proxy* device)
{
    if (!real) return nullptr;
    if (real == device->realDevice()) {
        if (lb::g_enabled) device->childRefs(1);  // GetContainer added a reference (part 4a)
        return static_cast<IDirect3DDevice9*>(device);
    }
    if (riid == IID_IDirect3DSwapChain9) return getOrWrap<SwapChainProxy>(static_cast<IDirect3DSwapChain9*>(real), device);
    if (riid == IID_IDirect3DBaseTexture9 || riid == IID_IDirect3DTexture9 || riid == IID_IDirect3DCubeTexture9 ||
        riid == IID_IDirect3DVolumeTexture9)
        return wrapBaseTexture(static_cast<IDirect3DBaseTexture9*>(real), device);
    // Any other interface (e.g. IUnknown): use the existing wrapper if there is one.
    AcquireSRWLockShared(&g_lock);
    WrapperCore* found = findLocked(real);
    if (found && lb::g_enabled) addFamilyRef(rootOf(found));  // GetContainer added a reference
    ReleaseSRWLockShared(&g_lock);
    if (found) return objectOf(found);
    noteBypass("GetContainer", riid, S_OK);
    return real;
}

void purgeDevice(Device9Proxy* device)
{
    if (lb::g_enabled) lb::lock();
    AcquireSRWLockExclusive(&g_lock);
    std::vector<WrapperCore*> mine;
    Freed freed;
    for (const auto& [real, core] : g_map)
        if (core->device == device) mine.push_back(core);
    for (WrapperCore* c : mine) {
        g_map.erase(mapKey(c));
        if (lb::g_enabled && !c->real && c->handle != lb::kNoHandle) lb::forgetPending(c->handle);
        if (lb::g_enabled) device->shadow().forget(c);
        cap::onDestroy(c);
        staging::onDestroy(c);
        if (lb::g_enabled && c->handle != lb::kNoHandle) freed.push_back(c->handle);
        c->parent = c->firstChild = c->nextSibling = nullptr;
        countDestroyed(c->kind);
        c->destroy(c);
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (lb::g_enabled) {
        freeInStream(freed);  // in a capture: before the device's own Destroy record
        lb::flushLocked();
        lb::unlock();
    }
    if (!mine.empty()) log("device released with %zu wrappers still alive; freed them", mine.size());
}

void dropImplicitWrappers(Device9Proxy* device)
{
    AcquireSRWLockExclusive(&g_lock);
    std::vector<WrapperCore*> idle;
    for (const auto& [real, core] : g_map) {
        if (core->device != device || !core->implicit) continue;
        bool unused;  // nothing holds it: Reset replaces it
        if (lb::g_enabled) {
            unused = rootOf(core)->refs == 0;
        } else {
            auto* unknown = static_cast<IUnknown*>(core->real);
            unknown->AddRef();
            unused = unknown->Release() == 0;
        }
        if (unused) idle.push_back(core);
    }
    Freed freed;
    for (WrapperCore* c : idle) destroyTreeLocked(c, freed);
    // The cached swap chain and back buffers (cache.cpp): Reset makes new back
    // buffers, and the swap chain may have just been freed.
    device->cachedSwapChain() = nullptr;
    for (const auto& [real, core] : g_map) {
        if (core->device != device || core->kind != Kind::SwapChain || !core->levels) continue;
        delete[] core->levels;
        core->levels = nullptr;
        core->levelSlots = 0;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (lb::g_enabled) {
        freeInStream(freed);
        lb::flushLocked();  // the handles are gone before the Reset (a replayer must drop its references)
    }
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
    if (sync.active() && !host::answers()) countSync(kIdx_Present);  // as Device9Proxy::Present
    proxyDevice()->onFrame();
    if (!real_) {  // GameDxvk=0: as Device9Proxy::Present
        if (!cap::g_on || !sync.active()) return presentWithoutHost();
        capture_Present(proxyHandle(), src, dst, window, dirty, flags, D3D_OK);
        cap::onPresent();
        return D3D_OK;
    }
    const HRESULT hr = real_->Present(src, dst, proxyDevice()->presentWindow(window), dirty, flags);
    if (cap::g_on && sync.active()) {
        capture_Present(proxyHandle(), src, dst, window, dirty, flags, static_cast<uint32_t>(hr));
        cap::onPresent();
    }
    return sync.active() && host::answers() ? D3D_OK : hr;
}

// Host=present: the real swap chain is on a hidden window, windowed; the game
// gets back what it asked for.
HRESULT STDMETHODCALLTYPE SwapChainProxy::GetPresentParameters(D3DPRESENT_PARAMETERS* out)
{
    countCall(kIdx_GetPresentParameters);
    // Part 4a: the implicit swap chain's, on the game side (as the game sees them).
    if (lb::g_enabled && !lb::g_verifyShadow && core_.implicit && proxyDevice()->presentParams().BackBufferWidth) {
        if (!out) return D3DERR_INVALIDCALL;
        *out = proxyDevice()->presentParams();
        return D3D_OK;
    }
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetPresentParameters);
    if (!real_) return noReal("IDirect3DSwapChain9::GetPresentParameters");
    const HRESULT hr = real_->GetPresentParameters(out);
    if (SUCCEEDED(hr) && out && proxyDevice()->offscreen()) *out = proxyDevice()->gamePresentParams();
    return hr;
}

// Recorded for the render host's reply. In no-draw mode (3b) the game's own
// DXVK hasn't drawn, so the game gets the host's answer. With the host's
// answers (4c part 3) the game's DXVK isn't asked at all.
HRESULT STDMETHODCALLTYPE QueryProxy::GetData(void* data, DWORD size, DWORD flags)
{
    countCall(kIdx_GetData);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetData);
    HRESULT hr;
    if (cap::g_hooks && sync.active() && cap::hostGetData(core_, data, size, flags, &hr)) return hr;
    // GameDxvk=0 and the host has no answer (it's gone): the device is lost,
    // as far as the game can tell (a loop waiting for S_OK ends).
    if (!real_) return D3DERR_DEVICELOST;
    hr = real_->GetData(data, size, flags);
    if (cap::g_hooks && sync.active()) hr = cap::onGetData(core_, data, size, flags, hr);
    return hr;
}

// No-draw (3b): a lock that may read what the GPU drew. Lockable render
// targets and depth buffers, and read-only locks of default-pool surfaces
// (which StretchRect & co. can fill), turn drawing back on. Other kinds are
// logged once each, to see what the game locks.
void noDrawSurfaceLock(const WrapperCore& c, DWORD flags)
{
    static std::set<std::tuple<int, DWORD, bool>> seen;
    const D3DSURFACE_DESC& d = c.desc.surface;
    const bool readOnly = (flags & D3DLOCK_READONLY) != 0;
    if (!c.descKnown) {
        if (seen.insert({-1, 0, readOnly}).second)
            log("no-draw: Surface::LockRect on a surface of unknown kind%s (logged once)", readOnly ? ", read-only" : "");
        return;
    }
    const bool drawn = (d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) != 0;
    if (drawn || (readOnly && d.Pool == D3DPOOL_DEFAULT)) {
        char why[192];
        snprintf(why, sizeof why,
                 "the game locks a surface the GPU may have drawn (pool %d, usage 0x%lX, flags 0x%lX); this read "
                 "gets an undrawn picture",
                 d.Pool, d.Usage, flags);
        lb::stopSkippingDraws(why);
        return;
    }
    if (seen.insert({static_cast<int>(d.Pool), d.Usage, readOnly}).second)
        log("no-draw: Surface::LockRect on pool %d, usage 0x%lX%s: fine, the GPU doesn't draw these (logged once per "
            "kind)",
            d.Pool, d.Usage, readOnly ? ", read-only" : "");
}

// GameDxvk=0: the container DXVK would give, from the wrappers: a level's
// texture, a back buffer's swap chain, otherwise the device (as DXVK answers
// for a surface of its own), asked for `riid` with a reference added.
namespace {
HRESULT gameSideContainer(const WrapperCore& c, REFIID riid, void** out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = nullptr;
    IUnknown* container = nullptr;
    lb::lock();
    if (c.parent) {
        container = static_cast<IUnknown*>(objectOf(c.parent));
    } else if (c.implicit && c.kind == Kind::Surface && !(c.desc.surface.Usage & D3DUSAGE_DEPTHSTENCIL)) {
        if (WrapperCore* chain = c.device ? c.device->cachedSwapChain() : nullptr)
            container = static_cast<IUnknown*>(objectOf(chain));
    } else if (c.device) {
        container = c.device;
    }
    lb::unlock();
    if (!container) return noReal("GetContainer (a back buffer with no swap chain)");
    return container->QueryInterface(riid, out) == S_OK ? D3D_OK : E_NOINTERFACE;
}
}  // namespace

HRESULT STDMETHODCALLTYPE SurfaceProxy::GetContainer(REFIID riid, void** out)
{
    countCall(kIdx_GetContainer);
    if (!real_) return gameSideContainer(core_, riid, out);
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
    if (!real_) return gameSideContainer(core_, riid, out);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetContainer);
    const HRESULT hr = real_->GetContainer(riid, out);
    if (SUCCEEDED(hr) && out) *out = wrapContainer(*out, riid, proxyDevice());
    if (cap::g_on && sync.active()) capture_GetContainer(proxyHandle(), riid, out, static_cast<uint32_t>(hr));
    return hr;
}

}  // namespace proxy
