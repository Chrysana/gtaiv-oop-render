// Loopback serialization: the command buffer, its decoder and the handle table.
// See loopback.h for the protocol.

#include "proxy.h"

#include <vector>

#include "host.h"

namespace proxy::lb {

bool g_enabled = false;
bool g_verifyShadow = false;
bool g_gameDxvk = true;
bool g_skipDraws = false;
bool g_drawsBack = false;

namespace {

CRITICAL_SECTION g_cs;  // recursive; initialised in init()

// ---- handle table -------------------------------------------------------------
// 256k entries (1 MB) is several times the most live objects seen in the game
// (~57k). If it ever fills up, new objects get kNoHandle and every call that
// involves them takes the sync path, which is slower but still correct.
constexpr uint32_t kMaxHandles = 1u << 18;
void* g_handles[kMaxHandles];
SRWLOCK g_handleLock = SRWLOCK_INIT;  // leaf lock: nothing is acquired while holding it
std::vector<uint32_t> g_freeHandles;
WrapperCore* g_pending[kMaxHandles];  // deferred creates not run yet (under g_handleLock)
uint32_t g_nextHandle = 1;  // 0 is null
bool g_tableFullLogged = false;

// ---- command buffer -----------------------------------------------------------
constexpr size_t kBufferBytes = 1 << 20;  // flushed when full; in loopback it rarely fills
std::vector<uint8_t> g_buf;
size_t g_used = 0;

// ---- statistics (under g_cs) ----------------------------------------------------
struct Counters {
    unsigned long long commands = 0, bytes = 0, flushes = 0, syncs = 0, flushTicks = 0, failures = 0, stale = 0,
                       skipped = 0;
};

// The commands that only draw: skipped while g_skipDraws (step 3b).
bool drawsOnly(Op op)
{
    switch (op) {
    case Op::IDirect3DDevice9_Clear:
    case Op::IDirect3DDevice9_DrawPrimitive:
    case Op::IDirect3DDevice9_DrawIndexedPrimitive:
    case Op::IDirect3DDevice9_DrawPrimitiveUP:
    case Op::IDirect3DDevice9_DrawIndexedPrimitiveUP: return true;
    default: return false;
    }
}
Counters g_total, g_reported;
unsigned g_failuresByOp[static_cast<size_t>(Op::Count) + 1];
unsigned g_failuresLogged = 0;

LONG64 qpc()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Reads one command's arguments (the decode.inc cases use it as `r`).
class Reader {
public:
    Reader(const uint8_t* p, const uint8_t* end) : p_(p), end_(end) {}

    template <class T>
    T get()
    {
        static_assert(sizeof(T) == 4, "loopback scalars must be 32-bit");
        T v{};
        if (!take(4)) return v;
        std::memcpy(&v, p_ - 4, 4);
        return v;
    }
    template <class T>
    T* object()
    {
        const uint32_t h = get<uint32_t>();
        if (h == 0) return nullptr;
        if (h >= kMaxHandles || !g_handles[h]) {
            bad_ = true;
            return nullptr;
        }
        return static_cast<T*>(g_handles[h]);
    }
    template <class T>
    const T* blob()
    {
        const uint32_t n = get<uint32_t>();
        if (n == kNull) return nullptr;
        const uint8_t* data = p_;
        if (!take((n + 3) & ~3u)) return nullptr;
        return reinterpret_cast<const T*>(data);
    }
    const uint8_t* bytes(uint32_t* n)
    {
        *n = get<uint32_t>();
        if (*n == kNull) return nullptr;
        const uint8_t* data = p_;
        if (!take((*n + 3) & ~3u)) return nullptr;
        return data;
    }
    bool bad() const { return bad_; }

private:
    bool take(size_t n)
    {
        if (static_cast<size_t>(end_ - p_) < n) {
            bad_ = true;
            return false;
        }
        p_ += n;
        return true;
    }
    const uint8_t* p_;
    const uint8_t* end_;
    bool bad_ = false;
};

void staleHandle(Op op)
{
    if (g_total.stale++ < 20)
        log("loopback error: %s refers to an object that no longer exists (or a malformed command); skipped",
            opName(op));
}

void failed(Op op, HRESULT hr)
{
    ++g_total.failures;
    cap::noteDeferredFailure(op, hr);  // so a replayer expects it too
    ++g_failuresByOp[static_cast<size_t>(op)];
    if (g_failuresLogged++ < 20)
        log("loopback: deferred %s failed when executed: 0x%08lX (the game was told D3D_OK)", opName(op),
            static_cast<unsigned long>(hr));
}

// A deferred create ran (step 4c): the handle gets its object, and the
// wrapper waiting for it (if the game hasn't released it already) is bound.
void created(Op op, uint32_t out, HRESULT hr, void* obj)
{
    AcquireSRWLockExclusive(&g_handleLock);
    WrapperCore* c = nullptr;
    if (out && out < kMaxHandles) {
        c = g_pending[out];
        g_pending[out] = nullptr;
        if (SUCCEEDED(hr) && obj) g_handles[out] = obj;
    }
    ReleaseSRWLockExclusive(&g_handleLock);
    if (FAILED(hr) || !obj) {
        failed(op, FAILED(hr) ? hr : E_POINTER);
        return;
    }
    creates::bound(c, obj);
}

void execute(Op op, Reader& r)
{
    HRESULT hr = D3D_OK;
    switch (op) {
#include "generated/decode.inc"
    // Deferred creates (deferred_creates.cpp): the capture's record layout.
    case Op::Cap_IDirect3DDevice9_CreateTexture: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto width = r.get<UINT>(), height = r.get<UINT>(), levels = r.get<UINT>();
        const auto usage = r.get<DWORD>();
        const auto format = r.get<D3DFORMAT>();
        const auto pool = r.get<D3DPOOL>();
        r.get<uint32_t>();  // shared handle: never deferred
        r.get<uint32_t>();  // the result the game was told
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DTexture9* t = nullptr;
        hr = dev->CreateTexture(width, height, levels, usage, format, pool, &t, nullptr);
        return created(op, out, hr, t);
    }
    case Op::Cap_IDirect3DDevice9_CreateCubeTexture: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto edge = r.get<UINT>(), levels = r.get<UINT>();
        const auto usage = r.get<DWORD>();
        const auto format = r.get<D3DFORMAT>();
        const auto pool = r.get<D3DPOOL>();
        r.get<uint32_t>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DCubeTexture9* t = nullptr;
        hr = dev->CreateCubeTexture(edge, levels, usage, format, pool, &t, nullptr);
        return created(op, out, hr, t);
    }
    case Op::Cap_IDirect3DDevice9_CreateVertexBuffer: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto length = r.get<UINT>();
        const auto usage = r.get<DWORD>(), fvf = r.get<DWORD>();
        const auto pool = r.get<D3DPOOL>();
        r.get<uint32_t>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DVertexBuffer9* b = nullptr;
        hr = dev->CreateVertexBuffer(length, usage, fvf, pool, &b, nullptr);
        return created(op, out, hr, b);
    }
    case Op::Cap_IDirect3DDevice9_CreateIndexBuffer: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto length = r.get<UINT>();
        const auto usage = r.get<DWORD>();
        const auto format = r.get<D3DFORMAT>();
        const auto pool = r.get<D3DPOOL>();
        r.get<uint32_t>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DIndexBuffer9* b = nullptr;
        hr = dev->CreateIndexBuffer(length, usage, format, pool, &b, nullptr);
        return created(op, out, hr, b);
    }
    case Op::Cap_IDirect3DDevice9_CreateVertexShader:
    case Op::Cap_IDirect3DDevice9_CreatePixelShader: {
        auto* dev = r.object<IDirect3DDevice9>();
        const DWORD* function = r.blob<DWORD>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || !function || r.bad()) return staleHandle(op);
        void* s = nullptr;
        hr = op == Op::Cap_IDirect3DDevice9_CreateVertexShader
                 ? dev->CreateVertexShader(function, reinterpret_cast<IDirect3DVertexShader9**>(&s))
                 : dev->CreatePixelShader(function, reinterpret_cast<IDirect3DPixelShader9**>(&s));
        return created(op, out, hr, s);
    }
    case Op::Cap_IDirect3DDevice9_CreateVertexDeclaration: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto* elements = r.blob<D3DVERTEXELEMENT9>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || !elements || r.bad()) return staleHandle(op);
        IDirect3DVertexDeclaration9* d = nullptr;
        hr = dev->CreateVertexDeclaration(elements, &d);
        return created(op, out, hr, d);
    }
    // Part 4a (deferred_creates.cpp): queries, state blocks, and the objects the
    // device already has (texture levels, the swap chain, its back buffers, the
    // automatic depth stencil), bound to wrappers the game side made.
    case Op::Cap_IDirect3DDevice9_CreateQuery:
    case Op::Cap_IDirect3DDevice9_CreateStateBlock: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto type = r.get<DWORD>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        void* o = nullptr;
        hr = op == Op::Cap_IDirect3DDevice9_CreateQuery
                 ? dev->CreateQuery(static_cast<D3DQUERYTYPE>(type), reinterpret_cast<IDirect3DQuery9**>(&o))
                 : dev->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(type), reinterpret_cast<IDirect3DStateBlock9**>(&o));
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DDevice9_EndStateBlock: {
        auto* dev = r.object<IDirect3DDevice9>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DStateBlock9* o = nullptr;
        hr = dev->EndStateBlock(&o);
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DDevice9_GetSwapChain: {
        auto* dev = r.object<IDirect3DDevice9>();
        const auto index = r.get<UINT>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DSwapChain9* o = nullptr;
        hr = dev->GetSwapChain(index, &o);
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DDevice9_GetDepthStencilSurface: {
        auto* dev = r.object<IDirect3DDevice9>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!dev || r.bad()) return staleHandle(op);
        IDirect3DSurface9* o = nullptr;
        hr = dev->GetDepthStencilSurface(&o);
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DSwapChain9_GetBackBuffer: {
        auto* chain = r.object<IDirect3DSwapChain9>();
        const auto index = r.get<UINT>();
        const auto type = r.get<D3DBACKBUFFER_TYPE>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!chain || r.bad()) return staleHandle(op);
        IDirect3DSurface9* o = nullptr;
        hr = chain->GetBackBuffer(index, type, &o);
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DTexture9_GetSurfaceLevel: {
        auto* t = r.object<IDirect3DTexture9>();
        const auto level = r.get<UINT>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!t || r.bad()) return staleHandle(op);
        IDirect3DSurface9* o = nullptr;
        hr = t->GetSurfaceLevel(level, &o);
        return created(op, out, hr, o);
    }
    case Op::Cap_IDirect3DCubeTexture9_GetCubeMapSurface: {
        auto* t = r.object<IDirect3DCubeTexture9>();
        const auto face = r.get<D3DCUBEMAP_FACES>();
        const auto level = r.get<UINT>();
        r.get<uint32_t>();
        const auto out = r.get<uint32_t>();
        if (!t || r.bad()) return staleHandle(op);
        IDirect3DSurface9* o = nullptr;
        hr = t->GetCubeMapSurface(face, level, &o);
        return created(op, out, hr, o);
    }
    // Hand-written commands (wrappers.cpp encodes them).
    case Op::Ref_AddRef:
    case Op::Ref_Release: {
        const uint32_t h = r.get<uint32_t>();
        const uint32_t told = r.get<uint32_t>();
        auto* self = h && h < kMaxHandles ? static_cast<IUnknown*>(g_handles[h]) : nullptr;
        if (!self || r.bad()) {
            staleHandle(op);
            return;
        }
        const bool add = op == Op::Ref_AddRef;
        checkDeferredRef(add ? "AddRef" : "Release", h, told, add ? self->AddRef() : self->Release());
        return;
    }
    case Op::FreeHandle: {
        const uint32_t h = r.get<uint32_t>();
        if (!h || h >= kMaxHandles || !g_handles[h] || r.bad()) {
            staleHandle(op);
            return;
        }
        freeHandle(h);
        return;
    }
    case Op::UploadBuffer: {  // a staged buffer lock (staging.cpp): lock the real buffer and copy the bytes in
        const uint32_t h = r.get<uint32_t>();
        const auto target = r.get<UploadTarget>();
        const auto offset = r.get<UINT>();
        const auto flags = r.get<DWORD>();
        uint32_t n = 0;
        const uint8_t* data = r.bytes(&n);
        void* self = h && h < kMaxHandles ? g_handles[h] : nullptr;
        if (!self || !data || r.bad()) {
            staleHandle(op);
            return;
        }
        void* p = nullptr;
        if (target == UploadTarget::VertexBuffer) {
            auto* vb = static_cast<IDirect3DVertexBuffer9*>(self);
            hr = vb->Lock(offset, n, &p, flags);
            if (SUCCEEDED(hr)) {
                std::memcpy(p, data, n);
                vb->Unlock();
            }
        } else {
            auto* ib = static_cast<IDirect3DIndexBuffer9*>(self);
            hr = ib->Lock(offset, n, &p, flags);
            if (SUCCEEDED(hr)) {
                std::memcpy(p, data, n);
                ib->Unlock();
            }
        }
        break;
    }
    case Op::UploadRect: {  // a staged texture or surface lock (transient_staging.cpp): the same, row by row
        const uint32_t h = r.get<uint32_t>();
        const auto target = r.get<UploadTarget>();
        const auto face = r.get<UINT>();
        const auto level = r.get<UINT>();
        const auto hasRect = r.get<uint32_t>();
        RECT rect{};
        rect.left = r.get<LONG>();
        rect.top = r.get<LONG>();
        rect.right = r.get<LONG>();
        rect.bottom = r.get<LONG>();
        const auto flags = r.get<DWORD>();
        const auto rows = r.get<uint32_t>();
        const auto rowBytes = r.get<uint32_t>();
        uint32_t n = 0;
        const uint8_t* data = r.bytes(&n);
        void* self = h && h < kMaxHandles ? g_handles[h] : nullptr;
        if (!self || !data || r.bad() || n < rows * rowBytes) {
            staleHandle(op);
            return;
        }
        const RECT* area = hasRect ? &rect : nullptr;
        D3DLOCKED_RECT lr{};
        const auto copy = [&] {
            for (uint32_t y = 0; y < rows; ++y)
                std::memcpy(static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch,
                            data + static_cast<size_t>(y) * rowBytes, rowBytes);
        };
        if (target == UploadTarget::Texture) {
            auto* t = static_cast<IDirect3DTexture9*>(self);
            hr = t->LockRect(level, &lr, area, flags);
            if (SUCCEEDED(hr)) {
                copy();
                t->UnlockRect(level);
            }
        } else if (target == UploadTarget::CubeTexture) {
            auto* t = static_cast<IDirect3DCubeTexture9*>(self);
            hr = t->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level, &lr, area, flags);
            if (SUCCEEDED(hr)) {
                copy();
                t->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level);
            }
        } else {
            auto* s = static_cast<IDirect3DSurface9*>(self);
            hr = s->LockRect(&lr, area, flags);
            if (SUCCEEDED(hr)) {
                copy();
                s->UnlockRect();
            }
        }
        break;
    }
    default:
        staleHandle(op);
        return;
    }
    if (FAILED(hr)) failed(op, hr);
}

// GameDxvk=0 (part 4b): only when everything the game needs is answered
// without its DXVK, and (milestone 5a) only once the render host is running.
// The host starts here, at the first export call, rather than at the first
// Direct3DCreate9: if it can't start (missing, refused, the wrong build, too
// slow), the game loads its own D3D9 and runs as it would without the proxy.
void decideGameDxvk(const std::wstring& ini)
{
    wchar_t v[8] = L"";
    if (!GetEnvironmentVariableW(L"D3D9PROXY_GAME_DXVK", v, _countof(v)))
        GetPrivateProfileStringW(L"Proxy", L"GameDxvk", L"1", v, _countof(v), ini.c_str());
    if (_wtoi(v) != 0) return;
    const char* needs = !g_enabled                     ? "Mode=loopback"
                        : !host::presenting()          ? "Host=present (the host shows the frames)"
                        : host::gameDraws()            ? "GameDraws=0 (the host draws)"
                        : !host::answersConfigured()   ? "HostAnswers=1 (the game takes the host's answers)"
                        : g_verifyShadow               ? "ShadowVerify=0 (verify mode checks against the game's DXVK)"
                        : !creates::deferring()        ? "DeferCreates=1 (creates on the game side)"
                        : !staging::locksStaged()      ? "StageLocks=1 (locks on the game side)"
                                                       : nullptr;
    if (needs) {
        log("GameDxvk=0 needs %s: the game's DXVK is loaded", needs);
        return;
    }
    if (!host::start()) {
        // The normal game: pass-through to its own D3D9, nothing recorded or sent.
        g_enabled = false;
        std::vector<uint8_t>().swap(g_buf);
        creates::readAgain();  // both were read above, with loopback on
        staging::readAgain();
        log("GameDxvk=0: the render host didn't start (see above): the game loads its own D3D9 and runs without "
            "the render host (pass-through: no loopback, deferred creates or lock staging)");
        return;
    }
    g_gameDxvk = false;
    log("GameDxvk=0: the game's DXVK isn't loaded; the render host answers and draws everything, and the command "
        "buffer is only sent to it");
}

}  // namespace

void init()
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(
        &once,
        [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
            InitializeCriticalSectionAndSpinCount(&g_cs, 4000);
            const std::wstring ini = moduleDir() + L"D3D9Proxy.ini";
            wchar_t mode[32] = L"";
            if (!GetEnvironmentVariableW(L"D3D9PROXY_MODE", mode, _countof(mode)))
                GetPrivateProfileStringW(L"Proxy", L"Mode", L"passthrough", mode, _countof(mode), ini.c_str());
            g_enabled = _wcsicmp(mode, L"loopback") == 0;
            wchar_t verify[8] = L"";
            if (!GetEnvironmentVariableW(L"D3D9PROXY_VERIFY", verify, _countof(verify)))
                GetPrivateProfileStringW(L"Proxy", L"ShadowVerify", L"0", verify, _countof(verify), ini.c_str());
            g_verifyShadow = g_enabled && _wtoi(verify) != 0;
            if (g_enabled) g_buf.resize(kBufferBytes);
            if (g_enabled) cap::configure();
            decideGameDxvk(ini);  // may start the render host, or fall back to pass-through
            log("mode: %s%s", g_enabled ? "loopback (calls go through the command buffer)" : "pass-through",
                g_verifyShadow ? ", shadow state in verify mode" : "");
            return TRUE;
        },
        nullptr, nullptr);
}

uint32_t allocHandle(void* real)
{
    AcquireSRWLockExclusive(&g_handleLock);
    uint32_t h = kNoHandle;
    if (!g_freeHandles.empty()) {
        h = g_freeHandles.back();
        g_freeHandles.pop_back();
    } else if (g_nextHandle < kMaxHandles) {
        h = g_nextHandle++;
    }
    if (h != kNoHandle) g_handles[h] = real;
    const bool full = h == kNoHandle && !g_tableFullLogged;
    if (full) g_tableFullLogged = true;
    ReleaseSRWLockExclusive(&g_handleLock);
    if (full) log("loopback warning: handle table full (%u); new objects take the sync path", kMaxHandles);
    return h;
}

void setPending(uint32_t h, WrapperCore* c)
{
    if (h == 0 || h >= kMaxHandles) return;
    AcquireSRWLockExclusive(&g_handleLock);
    g_pending[h] = c;
    ReleaseSRWLockExclusive(&g_handleLock);
}

void forgetPending(uint32_t h)
{
    setPending(h, nullptr);
}

void freeHandle(uint32_t h)
{
    if (h == 0 || h >= kMaxHandles) return;
    AcquireSRWLockExclusive(&g_handleLock);
    g_handles[h] = nullptr;
    g_freeHandles.push_back(h);
    ReleaseSRWLockExclusive(&g_handleLock);
}

uint32_t handleOfCore(const void* object)
{
    const WrapperCore* c = coreOf(const_cast<void*>(object));
    if (c->cookie1 == kCookie1 && c->cookie2 == kCookie2) return c->handle;
    noteForeign("object passed to a deferred call");
    return kNoHandle;
}

UINT vertexCount(D3DPRIMITIVETYPE type, UINT n)
{
    switch (type) {
    case D3DPT_POINTLIST: return n;
    case D3DPT_LINELIST: return n * 2;
    case D3DPT_LINESTRIP: return n + 1;
    case D3DPT_TRIANGLELIST: return n * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN: return n + 2;
    default: return 0;
    }
}

void lock() { EnterCriticalSection(&g_cs); }
void unlock() { LeaveCriticalSection(&g_cs); }

void flushLocked()
{
    if (!g_used) return;
    const LONG64 t0 = qpc();
    ++g_total.flushes;
    cap::appendCommands(g_buf.data(), g_used);  // in stream order: sync records come after a flush
    if (!g_gameDxvk) {  // nothing here to run it (part 4b)
        g_used = 0;
        g_total.flushTicks += static_cast<unsigned long long>(qpc() - t0);
        return;
    }
    const uint8_t* p = g_buf.data();
    const uint8_t* end = p + g_used;
    while (end - p >= 12) {
        uint16_t op16;
        uint32_t total;
        std::memcpy(&op16, p, 2);
        std::memcpy(&total, p + 4, 4);
        if (total < 12 || total > static_cast<size_t>(end - p)) {
            log("loopback error: malformed command (op %u, %u bytes) at offset %zu; dropped the rest of the buffer",
                op16, total, static_cast<size_t>(p - g_buf.data()));
            break;
        }
        if (g_skipDraws && drawsOnly(static_cast<Op>(op16))) {
            ++g_total.skipped;
            p += total;
            continue;
        }
        Reader r(p + 8, p + total);
        execute(static_cast<Op>(op16), r);
        p += total;
    }
    g_used = 0;
    g_total.flushTicks += static_cast<unsigned long long>(qpc() - t0);
}

Encoder::Encoder(Op op, uint32_t handle, uint32_t argBytes)
{
    lock();
    const uint32_t total = 12 + argBytes;
    if (g_used + total > g_buf.size()) {
        flushLocked();
        if (total > g_buf.size()) g_buf.resize(total);  // one huge command (e.g. a big DrawPrimitiveUP)
    }
    uint8_t* p = g_buf.data() + g_used;
    const uint16_t op16 = static_cast<uint16_t>(op), reserved = 0;
    std::memcpy(p, &op16, 2);
    std::memcpy(p + 2, &reserved, 2);
    std::memcpy(p + 4, &total, 4);
    std::memcpy(p + 8, &handle, 4);
    p_ = p + 12;
    end_ = p + total;
    g_used += total;
    ++g_total.commands;
    g_total.bytes += total;
}

Encoder::~Encoder()
{
    if (p_ != end_) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            log("loopback error: an encoder wrote %d bytes more than it reserved", static_cast<int>(p_ - end_));
        }
    }
    unlock();
}

void stopSkippingDraws(const char* why)
{
    lock();
    const bool was = g_skipDraws;
    g_skipDraws = false;
    g_drawsBack = true;
    unlock();
    if (was) log("no-draw: the game's DXVK draws again from here: %s", why);
}

SyncScope::SyncScope() : active_(g_enabled)
{
    if (!active_) return;
    lock();
    ++g_total.syncs;
    flushLocked();
}

SyncScope::~SyncScope()
{
    if (active_) unlock();
}

std::string stats(double frames)
{
    if (!g_enabled) return {};
    lock();
    const Counters now = g_total;
    const Counters d{now.commands - g_reported.commands, now.bytes - g_reported.bytes,
                     now.flushes - g_reported.flushes,   now.syncs - g_reported.syncs,
                     now.flushTicks - g_reported.flushTicks, now.failures - g_reported.failures,
                     now.stale - g_reported.stale,       now.skipped - g_reported.skipped};
    g_reported = now;
    std::string worst;
    unsigned worstCount = 0;
    for (size_t i = 0; i < static_cast<size_t>(Op::Count); ++i)
        if (g_failuresByOp[i] > worstCount) {
            worstCount = g_failuresByOp[i];
            worst = kOpNames[i];
        }
    unlock();

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    if (frames <= 0) frames = 1;
    char line[640];
    const int n = snprintf(
        line, sizeof line,
        "loopback: %.0f commands/frame (%.0f KB/frame), %.0f flushes/frame (%.0f commands per flush), "
        "%.0f sync calls/frame, executing %.2f ms/frame; deferred failures %llu this interval, %llu in total%s%s%s, "
        "stale handles %llu",
        d.commands / frames, d.bytes / frames / 1024.0, d.flushes / frames,
        d.flushes ? static_cast<double>(d.commands) / d.flushes : 0.0, d.syncs / frames,
        1000.0 * d.flushTicks / f.QuadPart / frames, d.failures, now.failures, worst.empty() ? "" : " (most: ",
        worst.c_str(), worst.empty() ? "" : ")", now.stale);
    if (now.skipped && n > 0 && n < static_cast<int>(sizeof line))
        snprintf(line + n, sizeof line - n, "; draws and clears skipped (no-draw): %.0f/frame%s", d.skipped / frames,
                 g_skipDraws ? "" : " (drawing again)");
    return line;
}

}  // namespace proxy::lb
