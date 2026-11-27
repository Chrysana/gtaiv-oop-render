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

// GetSurfaceLevel & co.: slot is the level's index in the texture's levels
// array. real() makes the device call and wraps the result.
template <class W, class I, class Real>
HRESULT answerLevel(int idx, WrapperCore& c, UINT slot, I** out, Real real)
{
    if (!lb::g_enabled) return real();
    if (!out || slot >= c.levelSlots) {
        lb::SyncScope sync;
        W::countSync(idx);
        return real();
    }
    lb::lock();
    WrapperCore* cached = c.levels ? c.levels[slot] : nullptr;
    HRESULT hr = D3D_OK;
    if (cached && !lb::g_verifyShadow) {
        I* level = static_cast<I*>(objectOf(cached));
        level->AddRef();  // counts on the game side, like the real call's reference
        *out = level;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            W::countSync(idx);
            hr = real();
        }
        if (SUCCEEDED(hr) && *out) {
            WrapperCore* got = coreOf(*out);
            const bool ours = got->cookie1 == kCookie1 && got->cookie2 == kCookie2;
            if (cached) {
                ++g_total.verified;
                if (!ours || got != cached) {
                    char d[160];
                    snprintf(d, sizeof d, "level slot %u: cached %p, device %p", slot, objectOf(cached),
                             static_cast<void*>(*out));
                    mismatch<W>(idx, d);
                }
            } else if (ours && got->parent == &c) {  // only a level that lives as long as this texture
                if (!c.levels) c.levels = new WrapperCore*[c.levelSlots]();
                c.levels[slot] = got;
                ++g_total.learned;
            }
        }
    }
    lb::unlock();
    return hr;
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
             "cache%s: %.1f GetDesc/level calls per frame answered from the cache, %.1f learned; verified %.1f/frame, "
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
    return answerDesc<SurfaceProxy>(kIdx_GetDesc, core_, core_.desc.surface, out, [&] { return real_->GetDesc(out); });
}

HRESULT STDMETHODCALLTYPE VolumeProxy::GetDesc(D3DVOLUME_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<VolumeProxy>(kIdx_GetDesc, core_, core_.desc.volume, out, [&] { return real_->GetDesc(out); });
}

HRESULT STDMETHODCALLTYPE VertexBufferProxy::GetDesc(D3DVERTEXBUFFER_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<VertexBufferProxy>(kIdx_GetDesc, core_, core_.desc.vertexBuffer, out,
                                         [&] { return real_->GetDesc(out); });
}

HRESULT STDMETHODCALLTYPE IndexBufferProxy::GetDesc(D3DINDEXBUFFER_DESC* out)
{
    countCall(kIdx_GetDesc);
    return answerDesc<IndexBufferProxy>(kIdx_GetDesc, core_, core_.desc.indexBuffer, out,
                                        [&] { return real_->GetDesc(out); });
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
                                         [&] { return real_->GetLevelDesc(level, out); });
}

HRESULT STDMETHODCALLTYPE CubeTextureProxy::GetLevelDesc(UINT level, D3DSURFACE_DESC* out)
{
    countCall(kIdx_GetLevelDesc);
    return answerLevelDesc<CubeTextureProxy>(kIdx_GetLevelDesc, core_, core_.desc.surface, core_.levelSlots / 6, level,
                                             out, [&] { return real_->GetLevelDesc(level, out); });
}

HRESULT STDMETHODCALLTYPE VolumeTextureProxy::GetLevelDesc(UINT level, D3DVOLUME_DESC* out)
{
    countCall(kIdx_GetLevelDesc);
    return answerLevelDesc<VolumeTextureProxy>(kIdx_GetLevelDesc, core_, core_.desc.volume, core_.levelSlots, level,
                                               out, [&] { return real_->GetLevelDesc(level, out); });
}

// ---- levels ---------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE TextureProxy::GetSurfaceLevel(UINT level, IDirect3DSurface9** out)
{
    countCall(kIdx_GetSurfaceLevel);
    return answerLevel<TextureProxy>(kIdx_GetSurfaceLevel, core_, level, out, [&] {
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
    return answerLevel<CubeTextureProxy>(kIdx_GetCubeMapSurface, core_, slot, out, [&] {
        const HRESULT hr = real_->GetCubeMapSurface(face, level, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetCubeMapSurface(proxyHandle(), face, level, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

HRESULT STDMETHODCALLTYPE VolumeTextureProxy::GetVolumeLevel(UINT level, IDirect3DVolume9** out)
{
    countCall(kIdx_GetVolumeLevel);
    return answerLevel<VolumeTextureProxy>(kIdx_GetVolumeLevel, core_, level, out, [&] {
        const HRESULT hr = real_->GetVolumeLevel(level, out);
        if (SUCCEEDED(hr)) wrapOut(out, proxyDevice());
        if (cap::g_on) capture_GetVolumeLevel(proxyHandle(), level, out, static_cast<uint32_t>(hr));
        return hr;
    });
}

}  // namespace proxy
