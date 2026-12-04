// Creates answered on the game side (ROADMAP step 4c): the game gets a
// wrapper at once, with a handle and a description worked out from the
// arguments, and the create goes into the command stream in the capture's
// record layout (Cap_IDirect3DDevice9_Create*). Whoever runs the stream makes
// the real object: the render host's replayer binds the handle as it always
// did, and the game's own DXVK makes it in the loopback decoder, which then
// binds it to the waiting wrapper (bindDeferred), checking the description the
// game was given against DXVK's. Anything a deferred wrapper needs from a real
// object goes through a sync call, which flushes first, so the object exists
// by then.
//
// The game is told D3D_OK. A create that fails in the decoder is a deferred
// failure (logged, like the other deferred calls). D3D9 creates fail for bad
// arguments, which are checked here (anything unusual takes the sync path),
// or for lack of memory, which the host, with a 64-bit address space,
// shouldn't run out of.
//
//   DeferCreates=0   off: creates are sync calls again
//                    (D3D9Proxy.ini [Proxy]; environment D3D9PROXY_DEFER_CREATES)

#include <algorithm>
#include <cstring>

#include "proxy.h"

namespace proxy::creates {
namespace {

int g_enabled = -1;  // -1: not read yet

bool enabled()
{
    if (g_enabled >= 0) return g_enabled != 0;
    wchar_t v[16] = L"";
    if (!GetEnvironmentVariableW(L"D3D9PROXY_DEFER_CREATES", v, _countof(v)))
        GetPrivateProfileStringW(L"Proxy", L"DeferCreates", L"1", v, _countof(v),
                                 (moduleDir() + L"D3D9Proxy.ini").c_str());
    g_enabled = lb::g_enabled && _wtoi(v) != 0 ? 1 : 0;
    if (lb::g_enabled)
        log("deferred creates: %s",
            g_enabled ? "on: textures, buffers, shaders, vertex declarations, queries, state blocks, texture "
                        "levels and the device's swap chain, back buffers and depth stencil are made on the game "
                        "side (DeferCreates=0 turns it off)"
                      : "off (DeferCreates=0): creates are sync calls");
    return g_enabled != 0;
}

// Under the loopback lock. Surfaces: texture levels and the device's implicit
// objects (part 4a), made on the game side and bound by a getter's record.
enum Group { kTextures, kBuffers, kShaders, kDeclarations, kQueries, kStateBlocks, kSurfaces, kGroups };
struct Counters {
    unsigned long long made[kGroups]{}, bound = 0, early = 0, differ = 0;
    unsigned long long codeBytes = 0;  // shader bytecode copied for GetFunction
};
Counters g_total, g_reported;

uint32_t fullChain(UINT w, UINT h)
{
    uint32_t n = 1;
    while (w > 1 || h > 1) {
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
        ++n;
    }
    return n;
}

// The level count DXVK reports for a texture, or 0 to leave the create to the sync path.
uint32_t levelCount(UINT w, UINT h, UINT levels, DWORD usage)
{
    const uint32_t full = fullChain(w, h);
    if (levels > full) return 0;                                     // fails: let DXVK say so
    if (usage & D3DUSAGE_AUTOGENMIPMAP) return levels <= 1 ? 1 : 0;  // one level, as far as the game sees
    return levels ? levels : full;
}

// The wrapper for a deferred create, waiting for its real object; null to take the sync path.
WrapperCore* start(Device9Proxy& d, Kind kind)
{
    WrapperCore* c = newDeferredWrapper(kind, &d);
    if (c) lb::setPending(c->handle, c);
    return c;
}

// The record's last two words: the result the game was told, and the new object's handle.
void finish(lb::Encoder& e, const WrapperCore* c)
{
    e.put(static_cast<uint32_t>(D3D_OK));
    e.put(c->handle);
}

// Holds the loopback lock: a create's game-side count and the device's
// (wrappers.cpp, deviceFollows) change in the same order as the commands.
struct Locked {
    Locked() { lb::lock(); }
    ~Locked() { lb::unlock(); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};

// Part 4a: after a getter's record binds an object the device already has,
// this gives back the reference that call adds there. The game side counts
// only what the game holds (`told`: the family's count, unchanged).
void giveBack(uint32_t handle, LONG told)
{
    lb::Encoder e(lb::Op::Ref_Release, handle, 4);
    e.put(static_cast<uint32_t>(told));
}

// A surface the device already has (part 4a): a wrapper with a count of 0
// and the description DXVK gives it, waiting for its getter's record.
WrapperCore* surface(Device9Proxy& d, const D3DSURFACE_DESC& desc, bool implicit)
{
    WrapperCore* c = newDeferredWrapper(Kind::Surface, &d, 0);
    if (!c) return nullptr;
    c->implicit = implicit;
    c->desc.surface = desc;
    c->descKnown = true;
    c->width = desc.Width;
    c->height = desc.Height;
    lb::setPending(c->handle, c);
    ++g_total.made[kSurfaces];
    return c;
}

}  // namespace

bool deferring() { return enabled(); }

void readAgain() { g_enabled = -1; }

bool texture(Device9Proxy& d, UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
             IDirect3DTexture9** pp, HANDLE* shared)
{
    if (!pp || shared || !width || !height || !enabled()) return false;
    const uint32_t n = levelCount(width, height, levels, usage);
    if (!n) return false;
    const Locked held;
    WrapperCore* c = start(d,Kind::Texture);
    if (!c) return false;
    c->levelSlots = n;
    c->desc.surface = {format, D3DRTYPE_SURFACE, usage, pool, D3DMULTISAMPLE_NONE, 0, width, height};
    c->descKnown = true;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateTexture, d.handle(), 36);
        e.put(width);
        e.put(height);
        e.put(levels);
        e.put(usage);
        e.put(format);
        e.put(pool);
        e.put(0u);  // no shared handle
        finish(e, c);
        ++g_total.made[kTextures];
    }
    *pp = static_cast<IDirect3DTexture9*>(objectOf(c));
    return true;
}

bool cubeTexture(Device9Proxy& d, UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                 IDirect3DCubeTexture9** pp, HANDLE* shared)
{
    if (!pp || shared || !edge || !enabled()) return false;
    const uint32_t n = levelCount(edge, edge, levels, usage);
    if (!n) return false;
    const Locked held;
    WrapperCore* c = start(d,Kind::CubeTexture);
    if (!c) return false;
    c->levelSlots = 6 * n;
    c->desc.surface = {format, D3DRTYPE_SURFACE, usage, pool, D3DMULTISAMPLE_NONE, 0, edge, edge};
    c->descKnown = true;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateCubeTexture, d.handle(), 32);
        e.put(edge);
        e.put(levels);
        e.put(usage);
        e.put(format);
        e.put(pool);
        e.put(0u);
        finish(e, c);
        ++g_total.made[kTextures];
    }
    *pp = static_cast<IDirect3DCubeTexture9*>(objectOf(c));
    return true;
}

bool vertexBuffer(Device9Proxy& d, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** pp,
                  HANDLE* shared)
{
    if (!pp || shared || !length || !enabled()) return false;
    const Locked held;
    WrapperCore* c = start(d,Kind::VertexBuffer);
    if (!c) return false;
    c->desc.vertexBuffer = {D3DFMT_VERTEXDATA, D3DRTYPE_VERTEXBUFFER, usage, pool, length, fvf};
    c->descKnown = true;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateVertexBuffer, d.handle(), 28);
        e.put(length);
        e.put(usage);
        e.put(fvf);
        e.put(pool);
        e.put(0u);
        finish(e, c);
        ++g_total.made[kBuffers];
    }
    *pp = static_cast<IDirect3DVertexBuffer9*>(objectOf(c));
    return true;
}

bool indexBuffer(Device9Proxy& d, UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                 IDirect3DIndexBuffer9** pp, HANDLE* shared)
{
    if (!pp || shared || !length || (format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32) || !enabled())
        return false;
    const Locked held;
    WrapperCore* c = start(d,Kind::IndexBuffer);
    if (!c) return false;
    c->desc.indexBuffer = {format, D3DRTYPE_INDEXBUFFER, usage, pool, length};
    c->descKnown = true;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateIndexBuffer, d.handle(), 28);
        e.put(length);
        e.put(usage);
        e.put(format);
        e.put(pool);
        e.put(0u);
        finish(e, c);
        ++g_total.made[kBuffers];
    }
    *pp = static_cast<IDirect3DIndexBuffer9*>(objectOf(c));
    return true;
}

namespace {
template <class I>
bool shader(Device9Proxy& d, Kind kind, lb::Op op, const DWORD* function, I** pp)
{
    if (!pp || !function || !enabled()) return false;
    const auto n = static_cast<uint32_t>(cap::shaderBytes(function));
    const Locked held;
    WrapperCore* c = start(d,kind);
    if (!c) return false;
    // A copy for GetFunction (cache.cpp): the game's DXVK keeps one too, and
    // won't be there in the end.
    c->desc.shader.code = new DWORD[n / sizeof(DWORD)];
    c->desc.shader.bytes = n;
    std::memcpy(c->desc.shader.code, function, n);
    {
        lb::Encoder e(op, d.handle(), 8 + lb::blobBytes(n));
        e.blob(function, n);
        finish(e, c);
        ++g_total.made[kShaders];
        g_total.codeBytes += n;
    }
    *pp = static_cast<I*>(objectOf(c));
    return true;
}
}  // namespace

bool vertexShader(Device9Proxy& d, const DWORD* function, IDirect3DVertexShader9** pp)
{
    return shader(d, Kind::VertexShader, lb::Op::Cap_IDirect3DDevice9_CreateVertexShader, function, pp);
}

bool pixelShader(Device9Proxy& d, const DWORD* function, IDirect3DPixelShader9** pp)
{
    return shader(d, Kind::PixelShader, lb::Op::Cap_IDirect3DDevice9_CreatePixelShader, function, pp);
}

// The FVF the device reports (GetFVF) while this declaration is set, as DXVK
// works it out when the declaration is made (D3D9VertexDecl::
// MapD3D9VertexElementsToFvf): each element maps to FVF bits, any element
// without an FVF equivalent makes it 0, and the texture coordinate count is the
// highest texcoord index + 1. Verify mode checks it against DXVK (shadow.cpp).
static DWORD declarationFvf(const D3DVERTEXELEMENT9* elements)
{
    DWORD fvf = 0, texCount = 0;
    for (const D3DVERTEXELEMENT9* e = elements; e->Stream != 0xFF; ++e) {
        DWORD bits = 0;
        const BYTE usage = e->Usage, type = e->Type, index = e->UsageIndex;
        if (usage == D3DDECLUSAGE_POSITION && type == D3DDECLTYPE_FLOAT3 && index == 0) {
            bits = D3DFVF_XYZ;
        } else if (usage == D3DDECLUSAGE_POSITIONT && type == D3DDECLTYPE_FLOAT4 && index == 0) {
            bits = D3DFVF_XYZRHW;
        } else if (usage == D3DDECLUSAGE_BLENDWEIGHT && index == 0) {
            switch (type) {
            case D3DDECLTYPE_FLOAT1: bits = D3DFVF_XYZB1; break;
            case D3DDECLTYPE_FLOAT2: bits = D3DFVF_XYZB2; break;
            case D3DDECLTYPE_FLOAT3: bits = D3DFVF_XYZB3; break;
            case D3DDECLTYPE_FLOAT4: bits = D3DFVF_XYZB4; break;
            default: return 0;
            }
        } else if (usage == D3DDECLUSAGE_BLENDINDICES && type == D3DDECLTYPE_UBYTE4 && index == 0) {
            bits = D3DFVF_XYZB1;
        } else if (usage == D3DDECLUSAGE_NORMAL && type == D3DDECLTYPE_FLOAT3 && index == 0) {
            bits = D3DFVF_NORMAL;
        } else if (usage == D3DDECLUSAGE_PSIZE && type == D3DDECLTYPE_FLOAT1 && index == 0) {
            bits = D3DFVF_PSIZE;
        } else if (usage == D3DDECLUSAGE_COLOR && type == D3DDECLTYPE_D3DCOLOR) {
            if (index > 1) return 0;
            bits = index == 0 ? D3DFVF_DIFFUSE : D3DFVF_SPECULAR;
        } else if (usage == D3DDECLUSAGE_TEXCOORD && index < 8) {
            // The size bits of this index already set by an earlier element: no FVF.
            // (FLOAT2's size bits are 0, so a repeated FLOAT2 isn't caught: as DXVK.)
            if (D3DFVF_TEXCOORDSIZE1(index) & fvf) return 0;
            texCount = std::max<DWORD>(texCount, index + 1u);
            switch (type) {
            case D3DDECLTYPE_FLOAT1: bits = D3DFVF_TEXCOORDSIZE1(index); break;
            case D3DDECLTYPE_FLOAT2: bits = D3DFVF_TEXCOORDSIZE2(index); break;
            case D3DDECLTYPE_FLOAT3: bits = D3DFVF_TEXCOORDSIZE3(index); break;
            case D3DDECLTYPE_FLOAT4: bits = D3DFVF_TEXCOORDSIZE4(index); break;
            default: return 0;
            }
        } else {
            return 0;
        }
        fvf |= bits;
    }
    return fvf | (texCount << 8);
}

bool vertexDeclaration(Device9Proxy& d, const D3DVERTEXELEMENT9* elements, IDirect3DVertexDeclaration9** pp)
{
    if (!pp || !elements || !enabled()) return false;
    const auto n = static_cast<uint32_t>(cap::declBytes(elements));
    const Locked held;
    WrapperCore* c = start(d,Kind::VertexDeclaration);
    if (!c) return false;
    // 4c part 3: GetFVF is answered from this, not learned from DXVK.
    c->declFvf = declarationFvf(elements);
    c->declFvfKnown = true;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateVertexDeclaration, d.handle(), 8 + lb::blobBytes(n));
        e.blob(elements, n);
        finish(e, c);
        ++g_total.made[kDeclarations];
    }
    *pp = static_cast<IDirect3DVertexDeclaration9*>(objectOf(c));
    return true;
}

// ---- part 4a: the rest of what GTA IV makes or gets ------------------------------------

bool query(Device9Proxy& d, D3DQUERYTYPE type, IDirect3DQuery9** pp, HRESULT* hr)
{
    if (!enabled()) return false;
    // DXVK's D3D9Query::QuerySupported (VCACHE depends on the GPU: sync path).
    const bool supported = type == D3DQUERYTYPE_EVENT || type == D3DQUERYTYPE_OCCLUSION ||
                           type == D3DQUERYTYPE_TIMESTAMP || type == D3DQUERYTYPE_TIMESTAMPDISJOINT ||
                           type == D3DQUERYTYPE_TIMESTAMPFREQ;
    if (!supported || !pp) {
        if (lb::g_verifyShadow || type == D3DQUERYTYPE_VCACHE) return false;  // DXVK answers (and checks it)
        *hr = supported ? D3D_OK : D3DERR_NOTAVAILABLE;  // the support check, or a type DXVK doesn't have
        return true;
    }
    const Locked held;
    WrapperCore* c = start(d, Kind::Query);
    if (!c) return false;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateQuery, d.handle(), 12);
        e.put(type);
        finish(e, c);
        ++g_total.made[kQueries];
    }
    *pp = static_cast<IDirect3DQuery9*>(objectOf(c));
    *hr = D3D_OK;
    return true;
}

bool stateBlock(Device9Proxy& d, D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** pp, HRESULT* hr)
{
    if (!enabled()) return false;
    const Locked held;
    // DXVK: none while a block is being recorded, and only the three types.
    const bool valid = type == D3DSBT_ALL || type == D3DSBT_PIXELSTATE || type == D3DSBT_VERTEXSTATE;
    if (d.shadow().recording() || !pp || !valid) {
        if (lb::g_verifyShadow) return false;
        if (pp && !d.shadow().recording()) *pp = nullptr;
        *hr = D3DERR_INVALIDCALL;
        return true;
    }
    WrapperCore* c = start(d, Kind::StateBlock);
    if (!c) return false;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_CreateStateBlock, d.handle(), 12);
        e.put(type);
        finish(e, c);
        ++g_total.made[kStateBlocks];
    }
    *pp = static_cast<IDirect3DStateBlock9*>(objectOf(c));
    d.shadow().createdStateBlock(type, *pp);
    *hr = D3D_OK;
    return true;
}

bool endStateBlock(Device9Proxy& d, IDirect3DStateBlock9** pp, HRESULT* hr)
{
    if (!enabled()) return false;
    const Locked held;
    if (!pp || !d.shadow().recording()) {  // DXVK: nothing is being recorded
        if (lb::g_verifyShadow) return false;
        *hr = D3DERR_INVALIDCALL;
        return true;
    }
    WrapperCore* c = start(d, Kind::StateBlock);
    if (!c) return false;
    {
        lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_EndStateBlock, d.handle(), 8);
        finish(e, c);
        ++g_total.made[kStateBlocks];
    }
    *pp = static_cast<IDirect3DStateBlock9*>(objectOf(c));
    d.shadow().endRecording();
    d.shadow().recordedStateBlock(*pp);
    *hr = D3D_OK;
    return true;
}

bool level(Device9Proxy& d, WrapperCore& texture, UINT face, UINT level, UINT slot)
{
    if (!enabled() || texture.handle == lb::kNoHandle || !texture.descKnown || slot >= texture.levelSlots) return false;
    const Locked held;
    const D3DSURFACE_DESC& top = texture.desc.surface;
    D3DSURFACE_DESC desc = top;
    desc.Width = std::max(1u, top.Width >> level);
    desc.Height = std::max(1u, top.Height >> level);
    WrapperCore* c = surface(d, desc, false);
    if (!c) return false;
    linkChild(&texture, c);  // the level shares the texture's count
    if (texture.kind == Kind::CubeTexture) {
        lb::Encoder e(lb::Op::Cap_IDirect3DCubeTexture9_GetCubeMapSurface, texture.handle, 16);
        e.put(face);
        e.put(level);
        finish(e, c);
    } else {
        lb::Encoder e(lb::Op::Cap_IDirect3DTexture9_GetSurfaceLevel, texture.handle, 12);
        e.put(level);
        finish(e, c);
    }
    giveBack(c->handle, texture.refs);
    if (!texture.levels) texture.levels = new WrapperCore*[texture.levelSlots]();
    texture.levels[slot] = c;
    return true;
}

bool implicitObjects(Device9Proxy& d, const D3DPRESENT_PARAMETERS& pp, bool atCreate)
{
    if (!enabled() || d.handle() == lb::kNoHandle) return false;
    const Locked held;
    // The swap chain outlives a Reset (DXVK resets it in place): a wrapper the
    // game still holds is kept, with its handle.
    WrapperCore* chain = atCreate ? nullptr : liveImplicitSwapChain(&d);
    if (!chain) {
        chain = newDeferredWrapper(Kind::SwapChain, &d, 0);
        if (!chain) return false;
        chain->implicit = true;
        lb::setPending(chain->handle, chain);
        {
            lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_GetSwapChain, d.handle(), 12);
            e.put(0u);
            finish(e, chain);
        }
        giveBack(chain->handle, 0);
    }
    d.cachedSwapChain() = chain;
    delete[] chain->levels;  // its back buffers, by index (cache.cpp)
    chain->levelSlots = D3DPRESENT_BACK_BUFFERS_MAX;
    chain->levels = new WrapperCore*[chain->levelSlots]();

    // DXVK's back buffers and automatic depth stencil (D3D9SwapChainEx::
    // CreateBackBuffers, D3D9DeviceEx::ResetSwapChain).
    const UINT width = std::max(pp.BackBufferWidth, 1u), height = std::max(pp.BackBufferHeight, 1u);
    const UINT count = std::min<UINT>(std::max(pp.BackBufferCount, 1u), D3DPRESENT_BACK_BUFFERS_MAX);
    WrapperCore* first = nullptr;
    for (UINT i = 0; i < count; ++i) {
        WrapperCore* b = surface(d,
                                 {pp.BackBufferFormat, D3DRTYPE_SURFACE, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT,
                                  pp.MultiSampleType, pp.MultiSampleQuality, width, height},
                                 true);
        if (!b) return false;
        {
            lb::Encoder e(lb::Op::Cap_IDirect3DSwapChain9_GetBackBuffer, chain->handle, 16);
            e.put(i);
            e.put(D3DBACKBUFFER_TYPE_MONO);
            finish(e, b);
        }
        giveBack(b->handle, 0);
        chain->levels[i] = b;
        if (!first) first = b;
    }
    WrapperCore* depth = nullptr;
    if (pp.EnableAutoDepthStencil) {
        depth = surface(d,
                        {pp.AutoDepthStencilFormat, D3DRTYPE_SURFACE, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT,
                         pp.MultiSampleType, pp.MultiSampleQuality, width, height},
                        true);
        if (!depth) return false;
        {
            lb::Encoder e(lb::Op::Cap_IDirect3DDevice9_GetDepthStencilSurface, d.handle(), 8);
            finish(e, depth);
        }
        giveBack(depth->handle, 0);
    }
    d.shadow().resetToDefaults(atCreate, first, depth);
    return true;
}

void bound(WrapperCore* c, void* real)
{
    if (!c) {
        ++g_total.early;
        return;
    }
    ++g_total.bound;
    if (!bindDeferred(c, real)) ++g_total.differ;
}

std::string stats(double frames)
{
    if (!lb::g_enabled || g_enabled <= 0) return {};
    lb::lock();
    const Counters t = g_total, r = g_reported;
    g_reported = g_total;
    lb::unlock();
    unsigned long long made = 0, all = 0;
    for (int i = 0; i < kGroups; ++i) {
        made += t.made[i] - r.made[i];
        all += t.made[i];
    }
    if (frames <= 0) frames = 1;
    char line[640];
    snprintf(line, sizeof line,
             "deferred creates: %.1f/frame (textures %llu, buffers %llu, shaders %llu, declarations %llu, queries "
             "%llu, state blocks %llu, surfaces %llu this interval), %llu in all; %llu bound to the game's DXVK (%llu "
             "released before that), %llu descriptions differed; %.1f KB of shader bytecode copied for GetFunction",
             made / frames, t.made[kTextures] - r.made[kTextures], t.made[kBuffers] - r.made[kBuffers],
             t.made[kShaders] - r.made[kShaders], t.made[kDeclarations] - r.made[kDeclarations],
             t.made[kQueries] - r.made[kQueries], t.made[kStateBlocks] - r.made[kStateBlocks],
             t.made[kSurfaces] - r.made[kSurfaces], all, t.bound, t.early, t.differ, t.codeBytes / 1024.0);
    return line;
}

}  // namespace proxy::creates
