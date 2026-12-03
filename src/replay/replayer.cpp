// The replayer's core: see replayer.h.

#include "replayer.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace replay {

Errors g_err;

namespace {

using proxy::lb::kNull;
using proxy::lb::Op;
using proxy::lb::opName;

Op g_op{};  // the record being executed (for the messages)

// ---- state ------------------------------------------------------------------------------

HWND g_window;
bool g_hidden = false;
bool g_gameWindow = false;  // present into the window the stream records
HWND g_presentWindow;       // the window the last present parameters went on (g_window, or the game's)
IDirect3D9* g_d3d;
std::vector<IDirect3DDevice9*> g_devices;  // live devices, oldest first (no extra references)
std::vector<IUnknown*> g_objects;          // handle -> object; one reference held per handle

Outcome g_last;  // the last record's

// The refresh rate a device asked for in fullscreen (0: windowed, or no
// rate), per device. The replay is always windowed, so with limitRate() on
// (the render host) presents keep to that rate, as exclusive fullscreen would.
bool g_limitRate = false;
UINT g_lastRequestedHz = 0;  // the present parameters read last
std::map<IUnknown*, UINT> g_requestedHz;
UINT g_limitingHz = 0;       // the rate the last present kept to (for logging changes)
LONG64 g_nextPresent = 0;    // QueryPerformanceCounter time the next present may go at
double g_rateWaitSeconds = 0;  // spent waiting for present slots

std::map<std::string, unsigned> g_failedByOp;
std::map<std::string, unsigned> g_deferredExpected, g_deferredActual;  // per op name
std::map<std::string, unsigned long long> g_opCounts;
unsigned g_printed = 0;
size_t g_firstCaptureOp = static_cast<size_t>(Op::Count);

void report(const char* format, ...)
{
    if (g_printed++ >= 30) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(stdout, format, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

IUnknown* lookup(uint32_t h) { return h < g_objects.size() ? g_objects[h] : nullptr; }

void setObject(uint32_t h, IUnknown* o)
{
    if (h >= g_objects.size()) g_objects.resize(static_cast<size_t>(h) + 1024, nullptr);
    g_objects[h] = o;
}

// ---- reading records ------------------------------------------------------------------

class Reader {
public:
    Reader(const uint8_t* p, const uint8_t* end) : p_(p), end_(end) {}

    template <class T>
    T get()
    {
        static_assert(sizeof(T) == 4, "protocol scalars are 32-bit");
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
        IUnknown* o = lookup(h);
        if (!o) {
            bad_ = true;
            return nullptr;
        }
        return reinterpret_cast<T*>(o);  // single inheritance: every D3D9 interface starts at the object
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
    GUID guid()
    {
        GUID g{};
        if (const auto* p = blob<GUID>()) g = *p;
        return g;
    }
    // Present parameters with this process's window (or the game's), always windowed.
    D3DPRESENT_PARAMETERS* presentParams(D3DPRESENT_PARAMETERS* out)
    {
        const auto* words = blob<uint32_t>();
        if (!words) return nullptr;
        HWND window = g_window;
        if (g_gameWindow) {
            const HWND game = proxy::lb::windowFromWord(words[proxy::lb::kPresentParamsWindowWord]);
            if (game && IsWindow(game)) window = game;
        }
        g_presentWindow = window;
        g_lastRequestedHz = words[8] ? 0 : words[12];  // Windowed, FullScreen_RefreshRateInHz
        proxy::lb::unpackPresentParams(words, window, out);
        out->Windowed = TRUE;
        out->FullScreen_RefreshRateInHz = 0;
        return out;
    }
    // A captured call's result against the replayed one.
    void result(Op op, uint32_t want, HRESULT got)
    {
        if (SUCCEEDED(static_cast<HRESULT>(want)) == SUCCEEDED(got)) return;
        // The game lost its fullscreen device (a mode change, alt-tab); the
        // replay is windowed and doesn't. Counted, but not an error.
        if (SUCCEEDED(got) && (static_cast<HRESULT>(want) == D3DERR_DEVICELOST ||
                               static_cast<HRESULT>(want) == D3DERR_DEVICENOTRESET)) {
            ++g_err.deviceLost;
            return;
        }
        ++g_err.resultMismatch;
        ++g_failedByOp[opName(op)];
        report("result mismatch: %s: captured 0x%08X, replay 0x%08lX", opName(op), want,
               static_cast<unsigned long>(got));
    }
    // A returned object: the handle it had in the game.
    void bind(uint32_t h, IUnknown* o, HRESULT hr)
    {
        if (h == 0 || h == kNull) {  // nothing recorded (failed, null out pointer, or no handle)
            if (o) o->Release();
            return;
        }
        if (!o) {
            if (SUCCEEDED(hr)) {
                ++g_err.bindMismatch;
                report("binding: handle %u was returned in the capture but not on replay (%s)", h, opName(g_op));
            }
            return;
        }
        IUnknown* had = lookup(h);
        if (!had) {
            setObject(h, o);  // keep this reference
        } else if (had == o) {
            o->Release();  // already bound: drop the extra reference
        } else {
            ++g_err.bindMismatch;
            report("binding: handle %u is %p, but the call returned %p; rebinding", h, static_cast<void*>(had),
                   static_cast<void*>(o));
            had->Release();
            setObject(h, o);
        }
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
    ++g_err.stale;
    report("stale: %s refers to a handle that doesn't exist (or the record is malformed)", opName(op));
}

// ---- hand-written records ------------------------------------------------------------------

void createDevice(uint32_t handle, Reader& r)
{
    const auto adapter = r.get<UINT>();
    const auto type = r.get<D3DDEVTYPE>();
    const auto flags = r.get<DWORD>();
    D3DPRESENT_PARAMETERS pp{};
    if (!r.presentParams(&pp) || r.bad()) {
        ++g_err.malformed;
        report("malformed CreateDevice record");
        return;
    }
    const UINT w = pp.BackBufferWidth ? pp.BackBufferWidth : 640, h = pp.BackBufferHeight ? pp.BackBufferHeight : 480;
    const bool onGame = g_presentWindow && g_presentWindow != g_window;
    DWORD use = flags;
    if (onGame) {
        use |= D3DCREATE_NOWINDOWCHANGES;  // the game's window is the game's: never moved or resized from here
    } else {
        RECT rc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(g_window, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (!g_hidden) ShowWindow(g_window, SW_SHOWNOACTIVATE);
    }
    // The focus window is always this process's own: DXVK watches it for
    // focus changes, and the game's belongs to the game. An out-of-range
    // adapter only falls back to the default for a device the game got: a
    // failed one is tried as it was.
    const bool failedInGame = handle == 0;
    IDirect3DDevice9* dev = nullptr;
    const UINT useAdapter = failedInGame || adapter < g_d3d->GetAdapterCount() ? adapter : D3DADAPTER_DEFAULT;
    const HRESULT hr = g_d3d->CreateDevice(useAdapter, type, g_window, use, &pp, &dev);
    std::printf("CreateDevice: %ux%u format %d, flags 0x%lX%s -> 0x%08lX%s\n", w, h, pp.BackBufferFormat, flags,
                onGame ? ", on the game's window" : "", static_cast<unsigned long>(hr),
                failedInGame ? " (it failed in the game)" : "");
    if (g_gameWindow && !onGame && !failedInGame)
        std::printf("note: the stream names no game window: presenting into our own\n");
    std::fflush(stdout);
    g_last.hr = hr;
    if (failedInGame) {  // only its result counts (the game compares it)
        if (dev) dev->Release();
        return;
    }
    if (FAILED(hr)) {
        ++g_err.resultMismatch;
        return;
    }
    if (IUnknown* old = lookup(handle)) old->Release();
    setObject(handle, dev);
    g_devices.push_back(dev);
}

void destroy(uint32_t handle)
{
    IUnknown* o = lookup(handle);
    if (!o) {
        ++g_err.stale;
        report("stale: Destroy of handle %u, which isn't bound", handle);
        return;
    }
    g_devices.erase(std::remove(g_devices.begin(), g_devices.end(), reinterpret_cast<IDirect3DDevice9*>(o)),
                    g_devices.end());
    g_requestedHz.erase(o);
    o->Release();
    setObject(handle, nullptr);
}

// ---- IDirect3D9's queries (protocol.h) ---------------------------------------------------------

void output(const void* p, uint32_t n)
{
    g_last.dataBytes = std::min<uint32_t>(n, proxy::lb::kMaxReplyData);
    std::memcpy(g_last.data, p, g_last.dataBytes);
}

// The stream comes from a 32-bit game. DXVK names the driver's user-mode DLL
// for its own bitness (aticfx64.dll and igdumd64.dll in x64, ...32.dll in
// x86; nvd3dum.dll in both), so the name the game would see ends in 32.dll.
void driverAs32Bit(D3DADAPTER_IDENTIFIER9& id)
{
    const size_t n = strnlen(id.Driver, sizeof id.Driver);
    if (n >= 6 && _stricmp(id.Driver + n - 6, "64.dll") == 0) {
        id.Driver[n - 6] = '3';
        id.Driver[n - 5] = '2';
    }
}

void malformed(Op op)
{
    ++g_err.malformed;
    report("malformed %s record", opName(op));
}

// Runs one on this process's IDirect3D9. The record's handle field has been read.
void direct3DQuery(Op op, Reader& r)
{
    HRESULT hr = D3D_OK;
    switch (op) {
    case Op::Cap_IDirect3D9_GetAdapterCount: {
        r.get<UINT>();
        if (r.bad()) return malformed(op);
        const UINT n = g_d3d->GetAdapterCount();
        output(&n, sizeof n);
        break;
    }
    case Op::Cap_IDirect3D9_GetAdapterIdentifier: {
        const auto adapter = r.get<UINT>();
        const auto flags = r.get<DWORD>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        D3DADAPTER_IDENTIFIER9 id{};
        hr = g_d3d->GetAdapterIdentifier(adapter, flags, hasOut ? &id : nullptr);
        if (hr == S_OK && hasOut) {
            driverAs32Bit(id);
            output(&id, proxy::lb::kAdapterIdentifierBytes);
        }
        break;
    }
    case Op::Cap_IDirect3D9_GetAdapterModeCount: {
        const auto adapter = r.get<UINT>();
        const auto format = r.get<D3DFORMAT>();
        r.get<UINT>();
        if (r.bad()) return malformed(op);
        const UINT n = g_d3d->GetAdapterModeCount(adapter, format);
        output(&n, sizeof n);
        break;
    }
    case Op::Cap_IDirect3D9_EnumAdapterModes: {
        const auto adapter = r.get<UINT>();
        const auto format = r.get<D3DFORMAT>();
        const auto mode = r.get<UINT>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        D3DDISPLAYMODE m{};
        hr = g_d3d->EnumAdapterModes(adapter, format, mode, hasOut ? &m : nullptr);
        if (hr == S_OK && hasOut) output(&m, sizeof m);
        break;
    }
    case Op::Cap_IDirect3D9_GetAdapterDisplayMode: {
        const auto adapter = r.get<UINT>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        D3DDISPLAYMODE m{};
        hr = g_d3d->GetAdapterDisplayMode(adapter, hasOut ? &m : nullptr);
        if (hr == S_OK && hasOut) output(&m, sizeof m);
        break;
    }
    case Op::Cap_IDirect3D9_CheckDeviceType: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto adapterFormat = r.get<D3DFORMAT>();
        const auto backBufferFormat = r.get<D3DFORMAT>();
        const auto windowed = r.get<BOOL>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        hr = g_d3d->CheckDeviceType(adapter, type, adapterFormat, backBufferFormat, windowed);
        break;
    }
    case Op::Cap_IDirect3D9_CheckDeviceFormat: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto adapterFormat = r.get<D3DFORMAT>();
        const auto usage = r.get<DWORD>();
        const auto resource = r.get<D3DRESOURCETYPE>();
        const auto format = r.get<D3DFORMAT>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        hr = g_d3d->CheckDeviceFormat(adapter, type, adapterFormat, usage, resource, format);
        break;
    }
    case Op::Cap_IDirect3D9_CheckDeviceMultiSampleType: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto format = r.get<D3DFORMAT>();
        const auto windowed = r.get<BOOL>();
        const auto samples = r.get<D3DMULTISAMPLE_TYPE>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        DWORD q = 0;
        hr = g_d3d->CheckDeviceMultiSampleType(adapter, type, format, windowed, samples, hasOut ? &q : nullptr);
        if (hr == S_OK && hasOut) output(&q, sizeof q);
        break;
    }
    case Op::Cap_IDirect3D9_CheckDepthStencilMatch: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto adapterFormat = r.get<D3DFORMAT>();
        const auto rtFormat = r.get<D3DFORMAT>();
        const auto dsFormat = r.get<D3DFORMAT>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        hr = g_d3d->CheckDepthStencilMatch(adapter, type, adapterFormat, rtFormat, dsFormat);
        break;
    }
    case Op::Cap_IDirect3D9_CheckDeviceFormatConversion: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto source = r.get<D3DFORMAT>();
        const auto target = r.get<D3DFORMAT>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        hr = g_d3d->CheckDeviceFormatConversion(adapter, type, source, target);
        break;
    }
    case Op::Cap_IDirect3D9_GetDeviceCaps: {
        const auto adapter = r.get<UINT>();
        const auto type = r.get<D3DDEVTYPE>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        D3DCAPS9 caps{};
        hr = g_d3d->GetDeviceCaps(adapter, type, hasOut ? &caps : nullptr);
        if (hr == S_OK && hasOut) output(&caps, sizeof caps);
        break;
    }
    case Op::Cap_IDirect3D9_GetAdapterMonitor: {
        const auto adapter = r.get<UINT>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        const auto v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_d3d->GetAdapterMonitor(adapter)));
        output(&v, sizeof v);
        break;
    }
    default: return malformed(op);
    }
    g_last.hr = hr;
}

// The device's own queries (step 4b): run on the device the record's handle names.
void deviceQuery(Op op, uint32_t handle, Reader& r)
{
    auto* dev = reinterpret_cast<IDirect3DDevice9*>(lookup(handle));
    HRESULT hr = D3D_OK;
    switch (op) {
    case Op::Cap_IDirect3DDevice9_TestCooperativeLevel: {
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        if (!dev) return staleHandle(op);
        hr = dev->TestCooperativeLevel();
        break;
    }
    case Op::Cap_IDirect3DDevice9_GetAvailableTextureMem: {
        r.get<UINT>();
        if (r.bad()) return malformed(op);
        if (!dev) return staleHandle(op);
        const UINT n = dev->GetAvailableTextureMem();
        output(&n, sizeof n);
        break;
    }
    case Op::Cap_IDirect3DDevice9_GetDeviceCaps: {
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        if (!dev) return staleHandle(op);
        D3DCAPS9 caps{};
        hr = dev->GetDeviceCaps(hasOut ? &caps : nullptr);
        if (hr == S_OK && hasOut) output(&caps, sizeof caps);
        break;
    }
    case Op::Cap_IDirect3DDevice9_GetDisplayMode: {
        const auto swapChain = r.get<UINT>();
        const auto hasOut = r.get<uint32_t>();
        r.get<uint32_t>();
        if (r.bad()) return malformed(op);
        if (!dev) return staleHandle(op);
        D3DDISPLAYMODE m{};
        hr = dev->GetDisplayMode(swapChain, hasOut ? &m : nullptr);
        if (hr == S_OK && hasOut) output(&m, sizeof m);
        break;
    }
    case Op::Cap_IDirect3DDevice9_GetNumberOfSwapChains: {
        r.get<UINT>();
        if (r.bad()) return malformed(op);
        if (!dev) return staleHandle(op);
        const UINT n = dev->GetNumberOfSwapChains();
        output(&n, sizeof n);
        break;
    }
    default: return malformed(op);
    }
    g_last.hr = hr;
}

void uploadFailed(const char* what, HRESULT hr)
{
    ++g_err.uploadFailed;
    report("upload: %s failed: 0x%08lX", what, static_cast<unsigned long>(hr));
}

void copyRows(uint8_t* dst, uint32_t dstPitch, const uint8_t* src, uint32_t rows, uint32_t rowBytes)
{
    for (uint32_t y = 0; y < rows; ++y)
        std::memcpy(dst + static_cast<size_t>(y) * dstPitch, src + static_cast<size_t>(y) * rowBytes, rowBytes);
}

void uploadBuffer(uint32_t handle, Reader& r)
{
    const auto target = r.get<proxy::lb::UploadTarget>();
    const auto offset = r.get<UINT>();
    const auto flags = r.get<DWORD>();
    uint32_t n = 0;
    const uint8_t* data = r.bytes(&n);
    IUnknown* o = lookup(handle);
    if (r.bad() || !o || !data) return staleHandle(Op::Cap_UploadBuffer);
    void* p = nullptr;
    HRESULT hr;
    if (target == proxy::lb::UploadTarget::VertexBuffer) {
        auto* vb = reinterpret_cast<IDirect3DVertexBuffer9*>(o);
        hr = vb->Lock(offset, n, &p, flags);
        if (SUCCEEDED(hr)) {
            std::memcpy(p, data, n);
            vb->Unlock();
        }
    } else {
        auto* ib = reinterpret_cast<IDirect3DIndexBuffer9*>(o);
        hr = ib->Lock(offset, n, &p, flags);
        if (SUCCEEDED(hr)) {
            std::memcpy(p, data, n);
            ib->Unlock();
        }
    }
    if (FAILED(hr)) uploadFailed("buffer Lock", hr);
}

void uploadRect(uint32_t handle, Reader& r)
{
    using proxy::lb::UploadTarget;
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
    IUnknown* o = lookup(handle);
    if (r.bad() || !o || !data || n < rows * rowBytes) return staleHandle(Op::Cap_UploadRect);
    const RECT* area = hasRect ? &rect : nullptr;
    D3DLOCKED_RECT lr{};
    HRESULT hr;
    switch (target) {
    case UploadTarget::Texture: {
        auto* t = reinterpret_cast<IDirect3DTexture9*>(o);
        hr = t->LockRect(level, &lr, area, flags);
        if (SUCCEEDED(hr)) {
            copyRows(static_cast<uint8_t*>(lr.pBits), lr.Pitch, data, rows, rowBytes);
            t->UnlockRect(level);
        }
        break;
    }
    case UploadTarget::CubeTexture: {
        auto* t = reinterpret_cast<IDirect3DCubeTexture9*>(o);
        hr = t->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level, &lr, area, flags);
        if (SUCCEEDED(hr)) {
            copyRows(static_cast<uint8_t*>(lr.pBits), lr.Pitch, data, rows, rowBytes);
            t->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level);
        }
        break;
    }
    default: {
        auto* s = reinterpret_cast<IDirect3DSurface9*>(o);
        hr = s->LockRect(&lr, area, flags);
        if (SUCCEEDED(hr)) {
            copyRows(static_cast<uint8_t*>(lr.pBits), lr.Pitch, data, rows, rowBytes);
            s->UnlockRect();
        }
        break;
    }
    }
    if (FAILED(hr)) uploadFailed("LockRect", hr);
}

void uploadBox(uint32_t handle, Reader& r)
{
    using proxy::lb::UploadTarget;
    const auto target = r.get<UploadTarget>();
    const auto level = r.get<UINT>();
    const auto hasBox = r.get<uint32_t>();
    D3DBOX box{};
    box.Left = r.get<UINT>();
    box.Top = r.get<UINT>();
    box.Right = r.get<UINT>();
    box.Bottom = r.get<UINT>();
    box.Front = r.get<UINT>();
    box.Back = r.get<UINT>();
    const auto flags = r.get<DWORD>();
    const auto rows = r.get<uint32_t>();
    const auto rowBytes = r.get<uint32_t>();
    const auto slices = r.get<uint32_t>();
    uint32_t n = 0;
    const uint8_t* data = r.bytes(&n);
    IUnknown* o = lookup(handle);
    if (r.bad() || !o || !data || n < rows * rowBytes * slices) return staleHandle(Op::Cap_UploadBox);
    D3DLOCKED_BOX lbx{};
    auto copy = [&] {
        for (uint32_t s = 0; s < slices; ++s)
            copyRows(static_cast<uint8_t*>(lbx.pBits) + static_cast<size_t>(s) * lbx.SlicePitch, lbx.RowPitch,
                     data + static_cast<size_t>(s) * rows * rowBytes, rows, rowBytes);
    };
    HRESULT hr;
    if (target == UploadTarget::VolumeTexture) {
        auto* t = reinterpret_cast<IDirect3DVolumeTexture9*>(o);
        hr = t->LockBox(level, &lbx, hasBox ? &box : nullptr, flags);
        if (SUCCEEDED(hr)) {
            copy();
            t->UnlockBox(level);
        }
    } else {
        auto* v = reinterpret_cast<IDirect3DVolume9*>(o);
        hr = v->LockBox(&lbx, hasBox ? &box : nullptr, flags);
        if (SUCCEEDED(hr)) {
            copy();
            v->UnlockBox();
        }
    }
    if (FAILED(hr)) uploadFailed("LockBox", hr);
}

// ---- the frame rate a fullscreen device asked for --------------------------------------------------

// The device a present record presents for, if it's bound.
IUnknown* presentingDevice(Op op, uint32_t handle)
{
    IUnknown* o = lookup(handle);
    if (!o || op == Op::Cap_IDirect3DDevice9_Present) return o;
    IDirect3DDevice9* dev = nullptr;
    reinterpret_cast<IDirect3DSwapChain9*>(o)->GetDevice(&dev);
    if (dev) dev->Release();  // the handle table holds it
    return dev;
}

// Waits until the next present slot at `hz` (a high-resolution timer, then a short spin).
void waitForSlot(UINT hz)
{
    static const LONG64 perSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                 TIMER_ALL_ACCESS);
    const LONG64 period = perSecond / hz;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const LONG64 start = t.QuadPart;
    if (!g_nextPresent || t.QuadPart - g_nextPresent > period) g_nextPresent = t.QuadPart;  // first, or a frame late
    for (;;) {
        QueryPerformanceCounter(&t);
        const LONG64 left = g_nextPresent - t.QuadPart;
        if (left <= 0) break;
        const double ms = static_cast<double>(left) * 1000.0 / static_cast<double>(perSecond);
        if (ms > 1.0) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>((ms - 0.5) * 10000.0);  // 100 ns units, relative
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
            else Sleep(1);
        } else {
            YieldProcessor();
        }
    }
    g_nextPresent += period;
    g_rateWaitSeconds += static_cast<double>(t.QuadPart - start) / static_cast<double>(perSecond);
}

void beforePresent(Op op, uint32_t handle)
{
    if (!g_limitRate) return;
    IUnknown* dev = presentingDevice(op, handle);
    const auto it = dev ? g_requestedHz.find(dev) : g_requestedHz.end();
    const UINT hz = it != g_requestedHz.end() ? it->second : 0;
    if (hz != g_limitingHz) {
        g_limitingHz = hz;
        if (hz)
            std::printf("frame rate: kept to %u Hz (the game asked for fullscreen at %u Hz; this is windowed)\n", hz,
                        hz);
        else
            std::printf("frame rate: not limited (the game's device is windowed, or asked for no rate)\n");
        std::fflush(stdout);
    }
    if (hz) waitForSlot(hz);
}

// ---- the record switch ---------------------------------------------------------------------------

void executeOp(Op op, uint32_t handle, Reader& r)
{
    g_op = op;
    HRESULT hr = D3D_OK;
    switch (op) {
#include "generated/decode.inc"
#include "generated/replay.inc"
    // Hand-written records: skip the handle field (it's passed separately).
    case Op::Cap_CreateDevice: r.get<uint32_t>(); createDevice(handle, r); return;
    case Op::Cap_IDirect3D9_GetAdapterCount:
    case Op::Cap_IDirect3D9_GetAdapterIdentifier:
    case Op::Cap_IDirect3D9_GetAdapterModeCount:
    case Op::Cap_IDirect3D9_EnumAdapterModes:
    case Op::Cap_IDirect3D9_GetAdapterDisplayMode:
    case Op::Cap_IDirect3D9_CheckDeviceType:
    case Op::Cap_IDirect3D9_CheckDeviceFormat:
    case Op::Cap_IDirect3D9_CheckDeviceMultiSampleType:
    case Op::Cap_IDirect3D9_CheckDepthStencilMatch:
    case Op::Cap_IDirect3D9_CheckDeviceFormatConversion:
    case Op::Cap_IDirect3D9_GetDeviceCaps:
    case Op::Cap_IDirect3D9_GetAdapterMonitor: r.get<uint32_t>(); direct3DQuery(op, r); return;
    case Op::Cap_IDirect3DDevice9_TestCooperativeLevel:
    case Op::Cap_IDirect3DDevice9_GetAvailableTextureMem:
    case Op::Cap_IDirect3DDevice9_GetDeviceCaps:
    case Op::Cap_IDirect3DDevice9_GetDisplayMode:
    case Op::Cap_IDirect3DDevice9_GetNumberOfSwapChains: r.get<uint32_t>(); deviceQuery(op, handle, r); return;
    case Op::Cap_Destroy: r.get<uint32_t>(); destroy(handle); return;
    // The game's AddRef/Release: the replayer holds its own reference per
    // handle until FreeHandle, so these only check that the handle is bound.
    case Op::Ref_AddRef:
    case Op::Ref_Release:
        r.get<uint32_t>();
        r.get<uint32_t>();
        if (!lookup(handle)) {
            ++g_err.stale;
            report("stale: %s of handle %u, which isn't bound", opName(op), handle);
        }
        return;
    case Op::FreeHandle: r.get<uint32_t>(); destroy(handle); return;
    case Op::UploadBuffer: r.get<uint32_t>(); uploadBuffer(handle, r); return;  // a staged lock: same layout
    case Op::UploadRect: r.get<uint32_t>(); uploadRect(handle, r); return;      // a staged texture lock: same layout
    case Op::Cap_UploadBuffer: r.get<uint32_t>(); uploadBuffer(handle, r); return;
    case Op::Cap_UploadRect: r.get<uint32_t>(); uploadRect(handle, r); return;
    case Op::Cap_UploadBox: r.get<uint32_t>(); uploadBox(handle, r); return;
    case Op::Cap_Missed: r.get<uint32_t>(); {
        uint32_t n = 0;
        const uint8_t* name = r.bytes(&n);
        ++g_err.missed;
        report("the capture missed a call here: %.*s", name ? static_cast<int>(n) : 0,
               name ? reinterpret_cast<const char*>(name) : "?");
        return;
    }
    case Op::Cap_DeferredFailed: r.get<uint32_t>(); {
        const auto failedOp = static_cast<Op>(r.get<uint32_t>());
        ++g_deferredExpected[opName(failedOp)];  // it failed in the game too
        return;
    }
    // Recorded for the render host's reply. The game's result isn't compared
    // here: whether a query is done yet depends on timing.
    case Op::Cap_IDirect3DQuery9_GetData: {
        auto* self_ = r.object<IDirect3DQuery9>();
        const auto size = r.get<DWORD>();
        const auto flags = r.get<DWORD>();
        r.get<uint32_t>();
        if (!self_ || r.bad()) {
            staleHandle(op);
            break;
        }
        static std::vector<uint8_t> data;
        data.assign(size, 0);
        hr = self_->GetData(size ? data.data() : nullptr, size, flags);
        if (hr == S_OK && size) {
            g_last.dataBytes = std::min<uint32_t>(size, proxy::lb::kMaxReplyData);
            std::memcpy(g_last.data, data.data(), g_last.dataBytes);
        }
        break;
    }
    default:
        ++g_err.malformed;
        report("unknown op %u", static_cast<unsigned>(op));
        return;
    }
    g_last.hr = hr;
    // Deferred calls: the game was told D3D_OK. A failure is compared at the
    // end with the failures the capture recorded.
    if (FAILED(hr) && static_cast<size_t>(op) < g_firstCaptureOp) {
        if (g_deferredActual[opName(op)]++ < 3)
            report("deferred %s failed: 0x%08lX", opName(op), static_cast<unsigned long>(hr));
    }
}

// Deferred failures that the capture didn't have, or that it had but the replay didn't.
void compareDeferredFailures()
{
    std::map<std::string, std::pair<unsigned, unsigned>> both;  // op -> (expected, actual)
    for (const auto& [name, n] : g_deferredExpected) both[name].first = n;
    for (const auto& [name, n] : g_deferredActual) both[name].second = n;
    for (const auto& [name, ea] : both) {
        std::printf("deferred failures in %s: %u in the capture, %u on replay\n", name.c_str(), ea.first, ea.second);
        if (ea.first != ea.second) {
            g_err.deferredFailed += ea.first > ea.second ? ea.first - ea.second : ea.second - ea.first;
            g_failedByOp[name] += ea.first > ea.second ? ea.first - ea.second : ea.second - ea.first;
        }
    }
}

}  // namespace

// ---- the API ---------------------------------------------------------------------------------

bool checkHeader(const proxy::lb::CaptureHeader& h)
{
    if (std::memcmp(h.magic, "D3D9CAP", 8) != 0 || h.version != proxy::lb::kCaptureVersion) {
        std::puts("not a capture of this version");
        return false;
    }
    if (h.opCount != static_cast<uint32_t>(Op::Count) || h.opHash != proxy::lb::opTableHash()) {
        std::printf("the stream was made by a proxy with a different op table (%u ops, hash %08X; this "
                    "replayer: %u ops, hash %08X). Rebuild both from the same generator output.\n",
                    h.opCount, h.opHash, static_cast<unsigned>(Op::Count), proxy::lb::opTableHash());
        return false;
    }
    return true;
}

void setup(IDirect3D9* d3d, HWND window, bool hidden, bool gameWindow)
{
    g_d3d = d3d;
    g_window = window;
    g_hidden = hidden;
    g_gameWindow = gameWindow;
    for (size_t i = 0; i < static_cast<size_t>(Op::Count); ++i)
        if (std::strncmp(proxy::lb::kOpNames[i], "Cap_", 4) == 0) {
            g_firstCaptureOp = i;
            break;
        }
}

bool peek(const uint8_t* p, Op* op, uint32_t* total)
{
    uint16_t op16;
    std::memcpy(&op16, p, 2);
    std::memcpy(total, p + 4, 4);
    *op = static_cast<Op>(op16);
    if (*total >= proxy::lb::kHeaderBytes) return true;
    ++g_err.malformed;
    report("malformed record (op %u, %u bytes)", op16, *total);
    return false;
}

void execute(const uint8_t* p, uint32_t total)
{
    Op op;
    uint32_t n, handle;
    peek(p, &op, &n);
    std::memcpy(&handle, p + 8, 4);
    Reader r(p + 8, p + total);  // starts at the handle field: the generated cases read their object from it
    g_last.ran = true;
    g_last.hr = D3D_OK;
    g_last.dataBytes = 0;
    const unsigned long long notRun = g_err.stale + g_err.malformed;
    if (isPresent(op)) beforePresent(op, handle);
    executeOp(op, handle, r);
    if (g_err.stale + g_err.malformed != notRun) g_last.ran = false;
    // The rate a device asked for: from its CreateDevice and every Reset.
    if ((op == Op::Cap_CreateDevice || op == Op::Cap_IDirect3DDevice9_Reset) && g_last.ran && SUCCEEDED(g_last.hr))
        if (IUnknown* dev = lookup(handle)) g_requestedHz[dev] = g_lastRequestedHz;
}

const Outcome& lastOutcome() { return g_last; }

void limitRate(bool on) { g_limitRate = on; }

double rateWaitSeconds() { return g_rateWaitSeconds; }

bool isPresent(Op op) { return op == Op::Cap_IDirect3DDevice9_Present || op == Op::Cap_IDirect3DSwapChain9_Present; }

IDirect3DDevice9* currentDevice() { return g_devices.empty() ? nullptr : g_devices.back(); }

void countRecord(Op op) { ++g_opCounts[opName(op)]; }

bool dumpBackBuffer(IDirect3DDevice9* dev, const std::wstring& path)
{
    IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
    D3DSURFACE_DESC d{};
    bb->GetDesc(&d);
    bool ok = false;
    if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            const uint32_t rowBytes = (d.Width * 3 + 3) & ~3u;
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof fh + sizeof ih;
            fh.bfSize = fh.bfOffBits + rowBytes * d.Height;
            ih.biSize = sizeof ih;
            ih.biWidth = static_cast<LONG>(d.Width);
            ih.biHeight = static_cast<LONG>(d.Height);  // bottom-up
            ih.biPlanes = 1;
            ih.biBitCount = 24;
            FILE* f = nullptr;
            _wfopen_s(&f, path.c_str(), L"wb");
            if (f) {
                std::fwrite(&fh, sizeof fh, 1, f);
                std::fwrite(&ih, sizeof ih, 1, f);
                std::vector<uint8_t> row(rowBytes);
                for (uint32_t y = d.Height; y-- > 0;) {
                    const auto* src = static_cast<const uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch;
                    for (uint32_t x = 0; x < d.Width; ++x) std::memcpy(&row[x * 3], src + x * 4, 3);  // BGRA -> BGR
                    std::fwrite(row.data(), rowBytes, 1, f);
                }
                ok = std::fclose(f) == 0;
            }
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release();
    bb->Release();
    return ok;
}

unsigned long long finish(unsigned long long records, unsigned long long frames, double seconds, double megabytes)
{
    // Whatever is still bound (the stream may end before the game released it).
    size_t live = 0;
    for (IUnknown*& o : g_objects)
        if (o) ++live;
    for (size_t pass = 0; pass < 2; ++pass)  // devices last
        for (IUnknown*& o : g_objects) {
            if (!o) continue;
            IDirect3DDevice9* d = nullptr;
            const bool isDevice = SUCCEEDED(o->QueryInterface(IID_IDirect3DDevice9, reinterpret_cast<void**>(&d)));
            if (d) d->Release();
            if (isDevice != (pass == 1)) continue;
            o->Release();
            o = nullptr;
        }
    g_devices.clear();

    std::printf("\n");
    compareDeferredFailures();
    std::printf("replayed %llu records, %llu frames in %.2f s (%.1f MB)\n", records, frames, seconds, megabytes);
    std::printf("objects still bound at the end: %zu\n", live);
    if (g_err.deviceLost)
        std::printf("the game lost its device %llu times (not an error: the replay is windowed)\n", g_err.deviceLost);
    std::printf("errors: %llu result mismatches, %llu stale handles, %llu binding mismatches, %llu deferred failures, "
                "%llu failed uploads, %llu malformed; %llu calls the capture missed\n",
                g_err.resultMismatch, g_err.stale, g_err.bindMismatch, g_err.deferredFailed, g_err.uploadFailed,
                g_err.malformed, g_err.missed);
    for (const auto& [name, n] : g_failedByOp) std::printf("  failures in %s: %u\n", name.c_str(), n);
    std::vector<std::pair<unsigned long long, std::string>> busiest;
    for (const auto& [name, n] : g_opCounts) busiest.push_back({n, name});
    std::sort(busiest.rbegin(), busiest.rend());
    std::printf("busiest records:");
    for (size_t i = 0; i < busiest.size() && i < 12; ++i)
        std::printf("%s %s %llu", i ? "," : "", busiest[i].second.c_str(), busiest[i].first);
    std::printf("\n");
    std::fflush(stdout);
    return g_err.total();
}

}  // namespace replay
