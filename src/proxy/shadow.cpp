// Shadow state (see shadow.h) and the Get* methods it answers.

#include "proxy.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace proxy {

namespace {
// How often the whole shadow is thrown away (Reset, Apply of a block it
// doesn't know), and how often an Apply was followed exactly, for the report.
unsigned long long g_clears, g_reportedClears, g_applies, g_reportedApplies;
}  // namespace

// ---- the slots ------------------------------------------------------------------

int ShadowState::samplerSlot(DWORD s)
{
    if (s < 16) return static_cast<int>(s);
    if (s == D3DDMAPSAMPLER) return 16;
    if (s >= D3DVERTEXTEXTURESAMPLER0 && s <= D3DVERTEXTEXTURESAMPLER3) return 17 + static_cast<int>(s - D3DVERTEXTEXTURESAMPLER0);
    return -1;
}

void ShadowState::put(ObjectSlot& slot, void* object)
{
    if (!object) {
        slot = {nullptr, true};
        return;
    }
    WrapperCore* c = coreOf(object);
    if (c->cookie1 == kCookie1 && c->cookie2 == kCookie2)
        slot = {c, true};
    else
        slot = {nullptr, false};  // foreign object: let the device answer
}

void ShadowState::setRenderState(D3DRENDERSTATETYPE s, DWORD v)
{
    if (static_cast<unsigned>(s) < kRenderStates) renderStates[s] = {v, true};
}

void ShadowState::setSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD v)
{
    const int i = samplerSlot(sampler);
    if (i >= 0 && static_cast<unsigned>(type) < kSamplerTypes) samplerStates[i][type] = {v, true};
}

void ShadowState::setTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v)
{
    if (stage < kStages && static_cast<unsigned>(type) < kStageTypes) stageStates[stage][type] = {v, true};
}

void ShadowState::setTexture(DWORD stage, IDirect3DBaseTexture9* t)
{
    const int i = samplerSlot(stage);
    if (i >= 0) put(textures[i], t);
}

void ShadowState::setViewport(const D3DVIEWPORT9* v)
{
    if (!v) {
        viewportKnown = false;
        return;
    }
    viewport = *v;
    viewportKnown = true;
}

void ShadowState::setScissor(const RECT* r)
{
    if (!r) {
        scissorKnown = false;
        return;
    }
    scissor = *r;
    scissorKnown = true;
}

// SetFVF and SetVertexDeclaration replace each other (an FVF gets an internal declaration).
void ShadowState::setFVF(DWORD v)
{
    fvf = {v, true};
    decl.known = false;
}

void ShadowState::setVertexDeclaration(IDirect3DVertexDeclaration9* d)
{
    put(decl, d);
    fvf.known = false;
    // The FVF the device reports for a declaration is fixed: once learned (GetFVF), known again.
    if (decl.known && decl.core && decl.core->declFvfKnown) fvf = {decl.core->declFvf, true};
}

void ShadowState::setVertexShader(IDirect3DVertexShader9* s) { put(vertexShader, s); }
void ShadowState::setPixelShader(IDirect3DPixelShader9* s) { put(pixelShader, s); }
void ShadowState::setIndices(IDirect3DIndexBuffer9* ib) { put(indices, ib); }

void ShadowState::setStreamSource(UINT stream, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride)
{
    if (stream >= kStreams) return;
    put(streams[stream].vb, vb);
    streams[stream].offset = offset;
    streams[stream].stride = stride;
}

// Calls f on every object slot (render targets and the depth stencil included).
template <class S, class F>
void forEachObjectSlot(S& s, F f)
{
    for (auto& o : s.textures) f(o);
    for (auto& o : s.targets) f(o);
    for (auto& o : s.streams) f(o.vb);
    f(s.depthStencil);
    f(s.decl);
    f(s.vertexShader);
    f(s.pixelShader);
    f(s.indices);
}

bool ShadowState::forget(const WrapperCore* c)
{
    bool held = false;
    forEachObjectSlot(*this, [&](ObjectSlot& s) {
        if (s.known && s.core == c) {
            s = {};
            held = true;
        }
    });
    return held;
}

bool ShadowState::holdsObjects() const
{
    bool any = false;
    forEachObjectSlot(*this, [&](const ObjectSlot& s) { any = any || (s.known && s.core); });
    return any;
}

namespace {

// dst's slots that mask covers (mask's known flags) become src's. Render
// targets and the depth stencil are never covered.
void overlay(ShadowState& dst, const ShadowState& src, const ShadowState& mask)
{
    for (int i = 0; i < ShadowState::kRenderStates; ++i)
        if (mask.renderStates[i].known) dst.renderStates[i] = src.renderStates[i];
    for (int i = 0; i < ShadowState::kSamplers; ++i)
        for (int t = 0; t < ShadowState::kSamplerTypes; ++t)
            if (mask.samplerStates[i][t].known) dst.samplerStates[i][t] = src.samplerStates[i][t];
    for (int i = 0; i < ShadowState::kStages; ++i)
        for (int t = 0; t < ShadowState::kStageTypes; ++t)
            if (mask.stageStates[i][t].known) dst.stageStates[i][t] = src.stageStates[i][t];
    for (int i = 0; i < ShadowState::kSamplers; ++i)
        if (mask.textures[i].known) dst.textures[i] = src.textures[i];
    for (int i = 0; i < ShadowState::kStreams; ++i)
        if (mask.streams[i].vb.known) dst.streams[i] = src.streams[i];
    if (mask.viewportKnown) {
        dst.viewport = src.viewport;
        dst.viewportKnown = src.viewportKnown;
    }
    if (mask.scissorKnown) {
        dst.scissor = src.scissor;
        dst.scissorKnown = src.scissorKnown;
    }
    if (mask.fvf.known) dst.fvf = src.fvf;
    if (mask.decl.known) dst.decl = src.decl;
    if (mask.vertexShader.known) dst.vertexShader = src.vertexShader;
    if (mask.pixelShader.known) dst.pixelShader = src.pixelShader;
    if (mask.indices.known) dst.indices = src.indices;
    // Setting one of FVF and declaration changes the other.
    if (mask.fvf.known && !mask.decl.known) dst.decl.known = false;
    if (mask.decl.known && !mask.fvf.known) dst.fvf.known = false;
}

// A cover with every slot a D3DSBT_ALL block holds: all but the targets.
ShadowState coverAll()
{
    ShadowState all;
    for (auto& s : all.renderStates) s.known = true;
    for (auto& row : all.samplerStates)
        for (auto& s : row) s.known = true;
    for (auto& row : all.stageStates)
        for (auto& s : row) s.known = true;
    forEachObjectSlot(all, [](ShadowState::ObjectSlot& s) { s.known = true; });
    for (auto& s : all.targets) s.known = false;
    all.depthStencil.known = false;
    all.viewportKnown = all.scissorKnown = true;
    all.fvf.known = true;
    return all;
}

WrapperCore* blockCore(IDirect3DStateBlock9* block)
{
    if (!block) return nullptr;
    WrapperCore* c = coreOf(block);
    return c->cookie1 == kCookie1 && c->cookie2 == kCookie2 ? c : nullptr;
}

}  // namespace

// ---- the shadow -----------------------------------------------------------------

void Shadow::setRenderTarget(DWORD index, IDirect3DSurface9* s)
{
    if (index >= kTargets) return;
    put(targets[index], s);
    if (index == 0) {
        // D3D9 resets the viewport and the scissor rect to the new target's size.
        viewportKnown = scissorKnown = false;
        if (s && targets[0].known) {
            const WrapperCore* c = targets[0].core;
            if (c->width && c->height) {
                viewport = {0, 0, c->width, c->height, 0.0f, 1.0f};
                scissor = {0, 0, static_cast<LONG>(c->width), static_cast<LONG>(c->height)};
                viewportKnown = scissorKnown = true;
            }
        }
    }
}

void Shadow::setDepthStencil(IDirect3DSurface9* s) { put(depthStencil, s); }

void Shadow::beginRecording()
{
    // D3D9 fails a second BeginStateBlock with INVALIDCALL and goes on
    // recording into the first block. If this is logged right before a
    // deferred BeginStateBlock failure, the game made the double call
    // (pass-through mode never checks the result).
    static unsigned doubles = 0;
    if (recording_) {
        if (doubles++ < 5)
            log("note: BeginStateBlock called while a state block is already being recorded (%u so far)", doubles);
        return;
    }
    recorded_ = ShadowState{};
    recording_ = true;
}

void Shadow::recordedStateBlock(IDirect3DStateBlock9* block)
{
    WrapperCore* c = blockCore(block);
    if (!c) return;
    auto b = std::make_unique<Block>();
    b->values = recorded_;
    b->cover = recorded_;
    b->holdsObjects = b->values.holdsObjects();
    blocks_[c] = std::move(b);
}

void Shadow::createdStateBlock(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9* block)
{
    WrapperCore* c = blockCore(block);
    if (!c) return;
    if (type != D3DSBT_ALL) {
        blocks_.erase(c);  // not followed: Apply clears
        return;
    }
    static const ShadowState all = coverAll();
    auto b = std::make_unique<Block>();
    b->cover = all;
    overlay(b->values, *this, all);  // it holds the device's state right now
    b->holdsObjects = b->values.holdsObjects();
    blocks_[c] = std::move(b);
}

void Shadow::applyStateBlock(const WrapperCore* block)
{
    auto it = blocks_.find(block);
    if (it == blocks_.end()) {
        clearExceptTargets();
        return;
    }
    ++g_applies;
    overlay(*this, it->second->values, it->second->cover);
}

void Shadow::captureStateBlock(const WrapperCore* block)
{
    auto it = blocks_.find(block);
    if (it == blocks_.end()) return;
    Block& b = *it->second;
    overlay(b.values, *this, b.cover);
    b.holdsObjects = b.values.holdsObjects();
}

void Shadow::invalidate()
{
    ++g_clears;
    static_cast<ShadowState&>(*this) = ShadowState{};
}

void Shadow::clearExceptTargets()
{
    // State blocks don't hold render targets or the depth stencil.
    ObjectSlot keptTargets[kTargets];
    std::copy(std::begin(targets), std::end(targets), keptTargets);
    const ObjectSlot keptDepth = depthStencil;
    invalidate();
    std::copy(std::begin(keptTargets), std::end(keptTargets), targets);
    depthStencil = keptDepth;
}

void Shadow::forget(const WrapperCore* c)
{
    ShadowState::forget(c);
    recorded_.forget(c);
    blocks_.erase(c);  // c may be a state block
    for (auto& [core, b] : blocks_)
        if (b->holdsObjects && b->values.forget(c)) b->holdsObjects = b->values.holdsObjects();
}

// ---- statistics (under the loopback lock) ------------------------------------------

namespace {

struct Counters {
    unsigned long long hits = 0, learned = 0, verified = 0, mismatches = 0;
};
Counters g_total, g_reported;
unsigned g_mismatchesLogged = 0;
// Which Get* had to ask the device because the state was unknown.
unsigned long long g_learnedBy[Device9Proxy::kMethodCount], g_reportedLearnedBy[Device9Proxy::kMethodCount];

void learned(int idx)
{
    ++g_total.learned;
    ++g_learnedBy[idx];
}

void mismatch(int idx, const char* detail)
{
    ++g_total.mismatches;
    if (g_mismatchesLogged++ < 40)
        log("shadow mismatch: IDirect3DDevice9::%s %s", Device9Proxy::kMethodNames[idx], detail);
}

// A DWORD-valued Get*. slot is null when the arguments are out of the shadow's range.
template <class Real>
HRESULT answerDword(int idx, Shadow::DwordSlot* slot, DWORD* out, const char* what, Real real)
{
    lb::lock();
    HRESULT hr = D3D_OK;
    if (slot && out && slot->known && !lb::g_verifyShadow) {
        *out = slot->value;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            Device9Proxy::countSync(idx);
            hr = real();
        }
        if (slot && out && SUCCEEDED(hr)) {
            if (slot->known) {
                ++g_total.verified;
                if (slot->value != *out) {
                    char d[160];
                    snprintf(d, sizeof d, "%s: shadow 0x%lX, device 0x%lX", what, slot->value, *out);
                    mismatch(idx, d);
                }
            } else {
                *slot = {*out, true};
                learned(idx);
            }
        }
    }
    lb::unlock();
    return hr;
}

// An object-valued Get*: the shadow hands out the wrapper with a reference.
// emptyResult is what the device returns when nothing is bound.
template <class I, class Real>
HRESULT answerObject(int idx, Shadow::ObjectSlot* slot, I** out, HRESULT emptyResult, const char* what, Real real)
{
    lb::lock();
    HRESULT hr;
    if (slot && out && slot->known && !lb::g_verifyShadow) {
        I* obj = slot->core ? static_cast<I*>(objectOf(slot->core)) : nullptr;
        if (obj) obj->AddRef();
        *out = obj;
        hr = obj ? D3D_OK : emptyResult;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            Device9Proxy::countSync(idx);
            hr = real();  // the real call plus wrapOut: *out is a wrapper (or null)
        }
        if (slot && out && (hr == D3D_OK || hr == emptyResult)) {
            void* got = hr == D3D_OK ? *out : nullptr;
            if (slot->known) {
                ++g_total.verified;
                void* mine = slot->core ? objectOf(slot->core) : nullptr;
                if (mine != got) {
                    char d[160];
                    snprintf(d, sizeof d, "%s: shadow %p, device %p", what, mine, got);
                    mismatch(idx, d);
                }
            } else {
                Shadow::put(*slot, got);
                learned(idx);
            }
        }
    }
    lb::unlock();
    return hr;
}

}  // namespace

std::string lb::shadowStats(double frames)
{
    if (!g_enabled) return {};
    lock();
    const Counters now = g_total;
    const Counters d{now.hits - g_reported.hits, now.learned - g_reported.learned,
                     now.verified - g_reported.verified, now.mismatches - g_reported.mismatches};
    g_reported = now;
    std::vector<std::pair<unsigned long long, int>> unknown;  // (count, method) for this interval
    for (int i = 0; i < Device9Proxy::kMethodCount; ++i) {
        if (const unsigned long long n = g_learnedBy[i] - g_reportedLearnedBy[i]) unknown.push_back({n, i});
        g_reportedLearnedBy[i] = g_learnedBy[i];
    }
    const unsigned long long clears = g_clears - g_reportedClears, applies = g_applies - g_reportedApplies;
    g_reportedClears = g_clears;
    g_reportedApplies = g_applies;
    unlock();
    if (frames <= 0) frames = 1;
    std::sort(unknown.rbegin(), unknown.rend());
    std::string most;
    for (size_t i = 0; i < unknown.size() && i < 6; ++i) {
        char item[80];
        snprintf(item, sizeof item, "%s%s %.1f", most.empty() ? "" : ", ", Device9Proxy::kMethodNames[unknown[i].second],
                 unknown[i].first / frames);
        most += item;
    }
    char line[768];
    snprintf(line, sizeof line,
             "shadow%s: %.1f Get calls/frame answered from the shadow, %.1f asked the device (state unknown%s%s); "
             "%.1f state-block Applies/frame followed, cleared %.1f times/frame (Reset, Apply of an untracked block); "
             "verified %.1f/frame, mismatches %llu this interval, %llu in total",
             g_verifyShadow ? " (verify mode: every known answer is checked against the device)" : "",
             d.hits / frames, d.learned / frames, most.empty() ? "" : ": ", most.c_str(), applies / frames, clears / frames,
             d.verified / frames, d.mismatches, now.mismatches);
    return line;
}

// ---- the Get* methods (manual in the generator) ----------------------------------------
// In pass-through mode they forward exactly as the generated code would.

HRESULT STDMETHODCALLTYPE Device9Proxy::GetRenderState(D3DRENDERSTATETYPE s, DWORD* out)
{
    countCall(kIdx_GetRenderState);
    if (!lb::g_enabled) return real_->GetRenderState(s, out);
    char what[48];
    snprintf(what, sizeof what, "state %d", s);
    return answerDword(kIdx_GetRenderState,
                       static_cast<unsigned>(s) < Shadow::kRenderStates ? &shadow_.renderStates[s] : nullptr, out,
                       what, [&] { return real_->GetRenderState(s, out); });
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD* out)
{
    countCall(kIdx_GetSamplerState);
    if (!lb::g_enabled) return real_->GetSamplerState(sampler, type, out);
    const int i = Shadow::samplerSlot(sampler);
    char what[48];
    snprintf(what, sizeof what, "sampler %lu type %d", sampler, type);
    return answerDword(kIdx_GetSamplerState,
                       i >= 0 && static_cast<unsigned>(type) < Shadow::kSamplerTypes ? &shadow_.samplerStates[i][type]
                                                                                    : nullptr,
                       out, what, [&] { return real_->GetSamplerState(sampler, type, out); });
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* out)
{
    countCall(kIdx_GetTextureStageState);
    if (!lb::g_enabled) return real_->GetTextureStageState(stage, type, out);
    char what[48];
    snprintf(what, sizeof what, "stage %lu type %d", stage, type);
    return answerDword(kIdx_GetTextureStageState,
                       stage < Shadow::kStages && static_cast<unsigned>(type) < Shadow::kStageTypes
                           ? &shadow_.stageStates[stage][type]
                           : nullptr,
                       out, what, [&] { return real_->GetTextureStageState(stage, type, out); });
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetFVF(DWORD* out)
{
    countCall(kIdx_GetFVF);
    if (!lb::g_enabled) return real_->GetFVF(out);
    const HRESULT hr = answerDword(kIdx_GetFVF, &shadow_.fvf, out, "FVF", [&] { return real_->GetFVF(out); });
    // Learned while a declaration is set: remember it on the declaration, so
    // setting it again makes the FVF known (setVertexDeclaration).
    lb::lock();
    if (SUCCEEDED(hr) && out && shadow_.fvf.known && shadow_.decl.known && shadow_.decl.core &&
        shadow_.decl.core->kind == Kind::VertexDeclaration) {
        shadow_.decl.core->declFvf = shadow_.fvf.value;
        shadow_.decl.core->declFvfKnown = true;
    }
    lb::unlock();
    return hr;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetTexture(DWORD stage, IDirect3DBaseTexture9** out)
{
    countCall(kIdx_GetTexture);
    auto real = [&] {
        const HRESULT hr = real_->GetTexture(stage, out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetTexture(handle_, stage, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    const int i = Shadow::samplerSlot(stage);
    char what[32];
    snprintf(what, sizeof what, "stage %lu", stage);
    return answerObject(kIdx_GetTexture, i >= 0 ? &shadow_.textures[i] : nullptr, out, D3D_OK, what, real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetRenderTarget(DWORD index, IDirect3DSurface9** out)
{
    countCall(kIdx_GetRenderTarget);
    auto real = [&] {
        const HRESULT hr = real_->GetRenderTarget(index, out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetRenderTarget(handle_, index, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    char what[32];
    snprintf(what, sizeof what, "target %lu", index);
    return answerObject(kIdx_GetRenderTarget, index < Shadow::kTargets ? &shadow_.targets[index] : nullptr, out,
                        D3DERR_NOTFOUND, what, real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetDepthStencilSurface(IDirect3DSurface9** out)
{
    countCall(kIdx_GetDepthStencilSurface);
    auto real = [&] {
        const HRESULT hr = real_->GetDepthStencilSurface(out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetDepthStencilSurface(handle_, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    return answerObject(kIdx_GetDepthStencilSurface, &shadow_.depthStencil, out, D3DERR_NOTFOUND, "depth stencil",
                        real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetVertexDeclaration(IDirect3DVertexDeclaration9** out)
{
    countCall(kIdx_GetVertexDeclaration);
    auto real = [&] {
        const HRESULT hr = real_->GetVertexDeclaration(out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetVertexDeclaration(handle_, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    return answerObject(kIdx_GetVertexDeclaration, &shadow_.decl, out, D3D_OK, "declaration", real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetVertexShader(IDirect3DVertexShader9** out)
{
    countCall(kIdx_GetVertexShader);
    auto real = [&] {
        const HRESULT hr = real_->GetVertexShader(out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetVertexShader(handle_, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    return answerObject(kIdx_GetVertexShader, &shadow_.vertexShader, out, D3D_OK, "vertex shader", real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetPixelShader(IDirect3DPixelShader9** out)
{
    countCall(kIdx_GetPixelShader);
    auto real = [&] {
        const HRESULT hr = real_->GetPixelShader(out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetPixelShader(handle_, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    return answerObject(kIdx_GetPixelShader, &shadow_.pixelShader, out, D3D_OK, "pixel shader", real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetIndices(IDirect3DIndexBuffer9** out)
{
    countCall(kIdx_GetIndices);
    auto real = [&] {
        const HRESULT hr = real_->GetIndices(out);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetIndices(handle_, out, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    return answerObject(kIdx_GetIndices, &shadow_.indices, out, D3D_OK, "indices", real);
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetStreamSource(UINT stream, IDirect3DVertexBuffer9** out, UINT* offset,
                                                        UINT* stride)
{
    countCall(kIdx_GetStreamSource);
    auto real = [&] {
        const HRESULT hr = real_->GetStreamSource(stream, out, offset, stride);
        if (SUCCEEDED(hr)) wrapOut(out, this);
        if (cap::g_on) capture_GetStreamSource(handle_, stream, out, offset, stride, static_cast<uint32_t>(hr));
        return hr;
    };
    if (!lb::g_enabled) return real();
    if (stream >= Shadow::kStreams || !out || !offset || !stride) {
        lb::SyncScope sync;
        countSync(kIdx_GetStreamSource);
        return real();
    }
    Shadow::StreamSlot& s = shadow_.streams[stream];
    lb::lock();
    HRESULT hr = D3D_OK;
    if (s.vb.known && !lb::g_verifyShadow) {
        IDirect3DVertexBuffer9* vb = s.vb.core ? static_cast<IDirect3DVertexBuffer9*>(objectOf(s.vb.core)) : nullptr;
        if (vb) vb->AddRef();
        *out = vb;
        *offset = s.offset;
        *stride = s.stride;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            countSync(kIdx_GetStreamSource);
            hr = real();
        }
        if (SUCCEEDED(hr)) {
            if (s.vb.known) {
                ++g_total.verified;
                void* mine = s.vb.core ? objectOf(s.vb.core) : nullptr;
                if (mine != *out || s.offset != *offset || s.stride != *stride) {
                    char d[200];
                    snprintf(d, sizeof d, "stream %u: shadow %p +%u stride %u, device %p +%u stride %u", stream, mine,
                             s.offset, s.stride, static_cast<void*>(*out), *offset, *stride);
                    mismatch(kIdx_GetStreamSource, d);
                }
            } else {
                Shadow::put(s.vb, *out);
                s.offset = *offset;
                s.stride = *stride;
                learned(kIdx_GetStreamSource);
            }
        }
    }
    lb::unlock();
    return hr;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetViewport(D3DVIEWPORT9* out)
{
    countCall(kIdx_GetViewport);
    if (!lb::g_enabled) return real_->GetViewport(out);
    lb::lock();
    HRESULT hr = D3D_OK;
    if (out && shadow_.viewportKnown && !lb::g_verifyShadow) {
        *out = shadow_.viewport;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            countSync(kIdx_GetViewport);
            hr = real_->GetViewport(out);
        }
        if (out && SUCCEEDED(hr)) {
            if (shadow_.viewportKnown) {
                ++g_total.verified;
                const D3DVIEWPORT9& v = shadow_.viewport;
                if (std::memcmp(&v, out, sizeof v) != 0) {
                    char d[200];
                    snprintf(d, sizeof d, "shadow %lu,%lu %lux%lu z %.2f-%.2f, device %lu,%lu %lux%lu z %.2f-%.2f", v.X,
                             v.Y, v.Width, v.Height, v.MinZ, v.MaxZ, out->X, out->Y, out->Width, out->Height, out->MinZ,
                             out->MaxZ);
                    mismatch(kIdx_GetViewport, d);
                }
            } else {
                shadow_.viewport = *out;
                shadow_.viewportKnown = true;
                learned(kIdx_GetViewport);
            }
        }
    }
    lb::unlock();
    return hr;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetScissorRect(RECT* out)
{
    countCall(kIdx_GetScissorRect);
    if (!lb::g_enabled) return real_->GetScissorRect(out);
    lb::lock();
    HRESULT hr = D3D_OK;
    if (out && shadow_.scissorKnown && !lb::g_verifyShadow) {
        *out = shadow_.scissor;
        ++g_total.hits;
    } else {
        {
            lb::SyncScope sync;
            countSync(kIdx_GetScissorRect);
            hr = real_->GetScissorRect(out);
        }
        if (out && SUCCEEDED(hr)) {
            if (shadow_.scissorKnown) {
                ++g_total.verified;
                const RECT& r = shadow_.scissor;
                if (std::memcmp(&r, out, sizeof r) != 0) {
                    char d[160];
                    snprintf(d, sizeof d, "shadow %ld,%ld-%ld,%ld, device %ld,%ld-%ld,%ld", r.left, r.top, r.right,
                             r.bottom, out->left, out->top, out->right, out->bottom);
                    mismatch(kIdx_GetScissorRect, d);
                }
            } else {
                shadow_.scissor = *out;
                shadow_.scissorKnown = true;
                learned(kIdx_GetScissorRect);
            }
        }
    }
    lb::unlock();
    return hr;
}

}  // namespace proxy
