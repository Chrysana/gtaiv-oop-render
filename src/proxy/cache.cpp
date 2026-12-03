// Per-object caches (loopback mode): answers that never change for a given
// object, so the game side can give them without a round trip.
//
//   GetDesc            surfaces, volumes, vertex and index buffers: the
//                      description is read when the wrapper is created
//                      (wrappers.cpp, fillCaches).
//   GetLevelDesc       textures, cube textures and volume textures: level 0's
//                      description is read when the wrapper is created; the
//                      others are computed from it (sizes halved per level).
//   GetSurfaceLevel    textures, cube textures and volume textures: the level
//   GetCubeMapSurface  wrapper is remembered the first time the device returns
//   GetVolumeLevel     it. Levels share their texture's lifetime, so the
//                      pointer stays valid as long as the texture's wrapper.
//
// And the getters that hand out the device's own objects (ROADMAP step 4c,
// part 2), which only change at a Reset:
//
//   GetSwapChain       the device: the implicit swap chain's wrapper, kept on
//                      the device (Device9Proxy::cachedSwapChain).
//   GetBackBuffer      swap chains (and the device, through its swap chain):
//                      the back buffers' wrappers, kept on the swap chain's.
//                      Both are implicit wrappers (kept at count 0), so they
//                      stay valid until dropImplicitWrappers empties the
//                      caches before a Reset.
//   GetFunction        shaders: from the copy of the bytecode a deferred
//                      create keeps (deferred_creates.cpp).
//
// The first call for each object goes to the device: in a capture or with
// the render host, its record binds the object's handle there, and the
// cached answers that follow need nothing more than the AddRef they make
// (a Ref_AddRef command, which both sides apply).
//
// With ShadowVerify=1 every answer the cache could give is also asked of the
// device and compared ("cache mismatch:" in the log); the device's answer is
// the one returned. In pass-through mode every method forwards unchanged.

#include "proxy.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace proxy {
namespace {

struct Counters {
    std::atomic<unsigned long long> hits{0}, learned{0}, verified{0}, mismatches{0};
};
Counters g_total;
unsigned long long g_reportedHits, g_reportedLearned, g_reportedVerified, g_reportedMismatches;
std::atomic<unsigned> g_mismatchesLogged{0};

template <class W>
void mismatch(int idx, const char* detail)
{
    ++g_total.mismatches;
    if (g_mismatchesLogged++ < 40) log("cache mismatch: %s::%s %s", W::kInterfaceName, W::kMethodNames[idx], detail);
}

// GetDesc: from the wrapper's description, filled when it was created.
template <class W, class Desc, class Real>
HRESULT answerDesc(int idx, const WrapperCore& c, const Desc& cached, Desc* out, Real real)
{
    if (!lb::g_enabled) return real();
    if (out && c.descKnown && !lb::g_verifyShadow) {
        *out = cached;
        ++g_total.hits;
        return D3D_OK;
    }
    HRESULT hr;
    {
        lb::SyncScope sync;
        W::countSync(idx);
        hr = real();
    }
    if (out && c.descKnown && SUCCEEDED(hr)) {
        ++g_total.verified;
        if (std::memcmp(out, &cached, sizeof cached) != 0) {
            char d[160];
            snprintf(d, sizeof d, "on %s: the cached description differs from the device's", kindName(c.kind));
            mismatch<W>(idx, d);
        }
    }
    return hr;
}

// Getters that hand out an object which stays the same until something
// replaces it (a texture's levels, a swap chain's back buffers, the device's
// swap chain). slot(create) gives where the wrapper is kept, or null for no
// cache (create: make the room if there is none yet); keep(got) says whether
// the device's answer may be kept. Both run under the loopback lock. real()
// makes the device call and wraps the result.
template <class W, class I, class Slot, class Keep, class Real>
HRESULT answerObject(int idx, I** out, Slot slot, Keep keep, Real real)
{
    if (!lb::g_enabled) return real();
    lb::lock();
    WrapperCore** where = out ? slot(false) : nullptr;
    WrapperCore* cached = where ? *where : nullptr;
    HRESULT hr = D3D_OK;
    if (cached && !lb::g_verifyShadow) {
        I* object = static_cast<I*>(objectOf(cached));
        object->AddRef();  // counts on the game side, like the real call's reference
        *out = object;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            W::countSync(idx);
            hr = real();
        }
        if (out && SUCCEEDED(hr) && *out) {
            WrapperCore* got = coreOf(*out);
            const bool ours = got->cookie1 == kCookie1 && got->cookie2 == kCookie2;
            if (cached) {
                ++g_total.verified;
                if (!ours || got != cached) {
                    char d[160];
                    snprintf(d, sizeof d, "cached %p, device %p", objectOf(cached), static_cast<void*>(*out));
                    mismatch<W>(idx, d);
                }
            } else if (ours && keep(*got) && (where = slot(true)) != nullptr) {
                *where = got;
                ++g_total.learned;
            }
        }
    }
    lb::unlock();
    return hr;
}

// GetSurfaceLevel & co.: slot is the level's index in the texture's levels
// array. Only a level that lives as long as the texture is kept.
template <class W, class I, class Real>
HRESULT answerLevel(int idx, WrapperCore& c, UINT face, UINT level, UINT slot, I** out, Real real)
{
    // Part 4a: a texture's level surface is made on the game side the first
    // time (creates::level), so this is a cache hit (in verify mode the device
    // is asked too, and must return the same wrapper). Volumes aren't.
    if (lb::g_enabled && out && slot < c.levelSlots && c.device &&
        (W::kKind == Kind::Texture || W::kKind == Kind::CubeTexture)) {
        lb::lock();
        if (!c.levels || !c.levels[slot]) creates::level(*c.device, c, face, level, slot);
        lb::unlock();
    }
    return answerObject<W>(
        idx, out,
        [&](bool create) -> WrapperCore** {
            if (slot >= c.levelSlots) return nullptr;
            if (!c.levels) {
                if (!create) return nullptr;
                c.levels = new WrapperCore*[c.levelSlots]();
            }
            return &c.levels[slot];
        },
        [&](const WrapperCore& got) { return got.parent == &c; }, real);
}

// A swap chain's back buffers, by index (D3D9 allows up to
// D3DPRESENT_BACK_BUFFERS_MAX). Only implicit wrappers are kept: they live
// until a Reset, which empties the cache.
template <class W, class Real>
HRESULT answerBackBuffer(int idx, WrapperCore& chain, UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out,
                         Real real)
{
    return answerObject<W>(
        idx, out,
        [&](bool create) -> WrapperCore** {
            if (type != D3DBACKBUFFER_TYPE_MONO || index >= D3DPRESENT_BACK_BUFFERS_MAX) return nullptr;
            if (!chain.levels) {
                if (!create) return nullptr;
                chain.levelSlots = D3DPRESENT_BACK_BUFFERS_MAX;
                chain.levels = new WrapperCore*[chain.levelSlots]();
            }
            return &chain.levels[index];
        },
        [](const WrapperCore& got) { return got.implicit; }, real);
}

// GetFunction: from the bytecode kept on the wrapper, as DXVK answers it (a
// null size fails; a null buffer asks for the size; otherwise as much as fits
// is copied). Without a copy (a shader made by a sync create) it's a sync call.
template <class W, class Real>
HRESULT answerFunction(int idx, const WrapperCore& c, void* data, UINT* size, Real real)
{
    if (!lb::g_enabled) return real();
    const auto& code = c.desc.shader;
    if (!code.code || !size || lb::g_verifyShadow) {
        UINT asked = size ? *size : 0;
        HRESULT hr;
        {
            lb::SyncScope sync;
            W::countSync(idx);
            hr = real();
        }
        if (code.code && size) {
            ++g_total.verified;
            const UINT n = data ? std::min(asked, code.bytes) : 0;
            if (FAILED(hr) || (!data && *size != code.bytes) ||
                (data && std::memcmp(data, code.code, n) != 0)) {
                char d[160];
                snprintf(d, sizeof d, "kept %u bytes; the device: 0x%08lX, size %u%s", code.bytes,
                         static_cast<unsigned long>(hr), *size, data ? ", bytes differ" : "");
                mismatch<W>(idx, d);
            }
        }
        return hr;
    }
    ++g_total.hits;
    if (!data) {
        *size = code.bytes;
        return D3D_OK;
    }
    std::memcpy(data, code.code, std::min(*size, code.bytes));
    return D3D_OK;
}

}  // namespace

std::string cacheStats(double frames)
{
    if (!lb::g_enabled) return {};
    const unsigned long long hits = g_total.hits, learned = g_total.learned, verified = g_total.verified,
                             bad = g_total.mismatches;
    if (frames <= 0) frames = 1;
    char line[320];
    snprintf(line, sizeof line,
             "cache%s: %.1f calls per frame answered from the cache (descriptions, levels, back buffers, bytecode), %.1f "
             "learned; verified %.1f/frame, "
             "mismatches %llu this interval, %llu in total",
             lb::g_verifyShadow ? " (verify mode)" : "", (hits - g_reportedHits) / frames,
             (learned - g_reportedLearned) / frames, (verified - g_reportedVerified) / frames,
             bad - g_reportedMismatches, bad);
    g_reportedHits = hits;
    g_reportedLearned = learned;
    g_reportedVerified = verified;
    g_reportedMismatches = bad;
    return line;
}

std::string cacheTotals()
{
    char line[200];
    snprintf(line, sizeof line, "cache totals: %llu answered, %llu learned, %llu verified, %llu mismatches",
             g_total.hits.load(), g_total.learned.load(), g_total.verified.load(), g_total.mismatches.load());
    return line;
}

// ---- GetDesc ------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE SurfaceProxy::GetDesc(D3DSURFACE_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<SurfaceProxy>(kIdx_GetDesc, core_, core_.desc.surface, out, [&] { return real_ ? real_->GetDesc(out) : noReal("IDirect3DSurface9::GetDesc"); });
}

HRESULT STDMETHODCALLTYPE VolumeProxy::GetDesc(D3DVOLUME_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<VolumeProxy>(kIdx_GetDesc, core_, core_.desc.volume, out, [&] { return real_ ? real_->GetDesc(out) : noReal("IDirect3DVolume9::GetDesc"); });
}

HRESULT STDMETHODCALLTYPE VertexBufferProxy::GetDesc(D3DVERTEXBUFFER_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<VertexBufferProxy>(kIdx_GetDesc, core_, core_.desc.vertexBuffer, out,
                                         [&] { return real_ ? real_->GetDesc(out) : noReal("IDirect3DVertexBuffer9::GetDesc"); });
}

HRESULT STDMETHODCALLTYPE IndexBufferProxy::GetDesc(D3DINDEXBUFFER_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<IndexBufferProxy>(kIdx_GetDesc, core_, core_.desc.indexBuffer, out,
                                        [&] { return real_ ? real_->GetDesc(out) : noReal("IDirect3DIndexBuffer9::GetDesc"); });
}

// ---- GetLevelDesc ----------------------------------------------------------------------
// Level 0's description is read when the texture's wrapper is created; a
// level's is the same with each size halved per level, down to 1.

namespace {

D3DSURFACE_DESC levelDesc(const D3DSURFACE_DESC& top, UINT level)
{
    D3DSURFACE_DESC d = top;
    d.Width = std::max(1u, top.Width >> level);
    d.Height = std::max(1u, top.Height >> level);
    return d;
}

D3DVOLUME_DESC levelDesc(const D3DVOLUME_DESC& top, UINT level)
{
    D3DVOLUME_DESC d = top;
    d.Width = std::max(1u, top.Width >> level);
    d.Height = std::max(1u, top.Height >> level);
    d.Depth = std::max(1u, top.Depth >> level);
    return d;
}

// levels: the texture's level count. An out-of-range level goes to the device (it fails there).
template <class W, class Desc, class Real>
HRESULT answerLevelDesc(int idx, const WrapperCore& c, const Desc& top, UINT levels, UINT level, Desc* out, Real real)
{
    if (!lb::g_enabled) return real();
    if (level < levels) return answerDesc<W>(idx, c, levelDesc(top, level), out, real);
    lb::SyncScope sync;
    W::countSync(idx);
    return real();
}

}  // namespace

HRESULT STDMETHODCALLTYPE TextureProxy::GetLevelDesc(UINT level, D3DSURFACE_DESC* out)
{
    countCall(kIdx_GetLevelDesc);
    return answerLevelDesc<TextureProxy>(kIdx_GetLevelDesc, core_, core_.desc.surface, core_.levelSlots, level, out,
                                         [&] { return real_ ? real_->GetLevelDesc(level, out) : noReal("IDirect3DTexture9::GetLevelDesc"); });
}

HRESULT STDMETHODCALLTYPE CubeTextureProxy::GetLevelDesc(UINT level, D3DSURFACE_DESC* out)
{
    countCall(kIdx_GetLevelDesc);
    return answerLevelDesc<CubeTextureProxy>(kIdx_GetLevelDesc, core_, core_.desc.surface, core_.levelSlots / 6, level,
                                             out, [&] { return real_ ? real_->GetLevelDesc(level, out) : noReal("IDirect3DCubeTexture9::GetLevelDesc"); });
}

HRESULT STDMETHODCALLTYPE VolumeTextureProxy::GetLevelDesc(UINT level, D3DVOLUME_DESC* out)
{
    countCall(kIdx_GetLevelDesc);
    return answerLevelDesc<VolumeTextureProxy>(kIdx_GetLevelDesc, core_, core_.desc.volume, core_.levelSlots, level,
                                               out, [&] { return real_ ? real_->GetLevelDesc(level, out) : noReal("IDirect3DVolumeTexture9::GetLevelDesc"); });
}

// ---- levels ---------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE TextureProxy::GetSurfaceLevel(UINT level, IDirect3DSurface9** out)
{
    countCall(kIdx_GetSurfaceLevel);
    return answerLevel<TextureProxy>(kIdx_GetSurfaceLevel, core_, 0, level, level, out, [&] {
        if (!real_) return noReal("IDirect3DTexture9::GetSurfaceLevel", out);
        const HRESULT hr = real_->GetSurfaceLevel(level, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetSurfaceLevel(proxyHandle(), level, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

HRESULT STDMETHODCALLTYPE CubeTextureProxy::GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level,
                                                             IDirect3DSurface9** out)
{
    countCall(kIdx_GetCubeMapSurface);
    const UINT levels = core_.levelSlots / 6;
    const UINT slot = static_cast<UINT>(face) < 6 && level < levels ? face * levels + level : ~0u;
    return answerLevel<CubeTextureProxy>(kIdx_GetCubeMapSurface, core_, face, level, slot, out, [&] {
        if (!real_) return noReal("IDirect3DCubeTexture9::GetCubeMapSurface", out);
        const HRESULT hr = real_->GetCubeMapSurface(face, level, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetCubeMapSurface(proxyHandle(), face, level, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

HRESULT STDMETHODCALLTYPE VolumeTextureProxy::GetVolumeLevel(UINT level, IDirect3DVolume9** out)
{
    countCall(kIdx_GetVolumeLevel);
    return answerLevel<VolumeTextureProxy>(kIdx_GetVolumeLevel, core_, 0, level, level, out, [&] {
        if (!real_) return noReal("IDirect3DVolumeTexture9::GetVolumeLevel", out);
        const HRESULT hr = real_->GetVolumeLevel(level, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetVolumeLevel(proxyHandle(), level, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

// ---- the device's own objects (step 4c, part 2) ----------------------------------------

HRESULT STDMETHODCALLTYPE Device9Proxy::GetSwapChain(UINT index, IDirect3DSwapChain9** out)
{
    countCall(kIdx_GetSwapChain);
    // Only the first implicit swap chain is kept (DXVK has no other).
    return answerObject<Device9Proxy>(
        kIdx_GetSwapChain, out,
        [&](bool) { return index == 0 ? &cachedSwapChain() : nullptr; },
        [](const WrapperCore& got) { return got.implicit; },
        [&] {
            if (!real_) return noReal("IDirect3DDevice9::GetSwapChain", out);
            const HRESULT hr = real_->GetSwapChain(index, out);
            if (SUCCEEDED(hr)) wrapOut(out, this);
            if (cap::g_on) capture_GetSwapChain(handle(), index, out, static_cast<uint32_t>(hr));
            return hr;
        });
}

// Through the implicit swap chain's wrapper once it's known, as DXVK does.
HRESULT STDMETHODCALLTYPE Device9Proxy::GetBackBuffer(UINT chain, UINT index, D3DBACKBUFFER_TYPE type,
                                                      IDirect3DSurface9** out)
{
    countCall(kIdx_GetBackBuffer);
    if (lb::g_enabled && chain == 0 && !lb::g_verifyShadow) {
        lb::lock();
        if (WrapperCore* sc = cachedSwapChain()) {
            const HRESULT hr = static_cast<SwapChainProxy*>(objectOf(sc))->GetBackBuffer(index, type, out);
            lb::unlock();
            return hr;
        }
        lb::unlock();
    }
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_GetBackBuffer);
    if (!real_) return noReal("IDirect3DDevice9::GetBackBuffer", out);
    const HRESULT hr = real_->GetBackBuffer(chain, index, type, out);
    if (SUCCEEDED(hr)) wrapOut(out, this);
    if (cap::g_on && sync.active())
        capture_GetBackBuffer(handle(), chain, index, type, out, static_cast<uint32_t>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE SwapChainProxy::GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** out)
{
    countCall(kIdx_GetBackBuffer);
    return answerBackBuffer<SwapChainProxy>(kIdx_GetBackBuffer, core_, index, type, out, [&] {
        if (!real_) return noReal("IDirect3DSwapChain9::GetBackBuffer", out);
        const HRESULT hr = real_->GetBackBuffer(index, type, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetBackBuffer(proxyHandle(), index, type, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

HRESULT STDMETHODCALLTYPE VertexShaderProxy::GetFunction(void* data, UINT* size)
{
    countCall(kIdx_GetFunction);
    return answerFunction<VertexShaderProxy>(kIdx_GetFunction, core_, data, size,
                                             [&] { return real_ ? real_->GetFunction(data, size) : noReal("IDirect3DVertexShader9::GetFunction"); });
}

HRESULT STDMETHODCALLTYPE PixelShaderProxy::GetFunction(void* data, UINT* size)
{
    countCall(kIdx_GetFunction);
    return answerFunction<PixelShaderProxy>(kIdx_GetFunction, core_, data, size,
                                            [&] { return real_ ? real_->GetFunction(data, size) : noReal("IDirect3DPixelShader9::GetFunction"); });
}

}  // namespace proxy
