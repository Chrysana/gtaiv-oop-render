// replay: plays a capture made by the proxy (D3D9Proxy.ini Capture=, loopback
// mode) on a D3D9 device in this process. The x64 build shows that the
// command stream carries everything needed to render from another process,
// which is what the render host (milestone 3) will do live. The x86 build
// can replay small captures through the game's own x86 DXVK.
//
//   replay.exe <capture file> [options]
//     --d3d9 <dll>          the D3D9 to use (default: the system's d3d9.dll;
//                           an x64 DXVK d3d9.dll works too)
//     --frames <n>          stop after n presents
//     --dump <frame> <bmp>  save the back buffer just before that present (1-based);
//                           may be given several times
//     --hidden              don't show the window
//
// Every call is checked: a recorded success that fails on replay (or the
// reverse), a handle that doesn't exist, and a returned object that doesn't
// match the recorded handle are all counted, and the first few are printed.
// The exit code is the number of such errors (at most 255).

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "protocol.h"

namespace {

using proxy::lb::kNull;
using proxy::lb::Op;
using proxy::lb::opName;

// ---- state ------------------------------------------------------------------------------

HWND g_window;
bool g_hidden = false;
IDirect3D9* g_d3d;
std::vector<IDirect3DDevice9*> g_devices;  // live devices, oldest first (no extra references)
IDirect3DDevice9* currentDevice() { return g_devices.empty() ? nullptr : g_devices.back(); }
std::vector<IUnknown*> g_objects;  // handle -> object; one reference held per handle

struct Errors {
    unsigned long long resultMismatch = 0, stale = 0, bindMismatch = 0, deferredFailed = 0, uploadFailed = 0,
                       missed = 0, malformed = 0, deviceLost = 0;
    unsigned long long total() const
    {
        return resultMismatch + stale + bindMismatch + deferredFailed + uploadFailed + malformed;
    }
};
Errors g_err;
std::map<std::string, unsigned> g_failedByOp;
std::map<std::string, unsigned> g_deferredExpected, g_deferredActual;  // per op name
unsigned g_printed = 0;

void report(const char* format, ...)
{
    if (g_printed++ >= 30) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(stdout, format, args);
    va_end(args);
    std::fputc('\n', stdout);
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
    // Present parameters with this process's window, always windowed.
    D3DPRESENT_PARAMETERS* presentParams(D3DPRESENT_PARAMETERS* out)
    {
        const auto* words = blob<uint32_t>();
        if (!words) return nullptr;
        proxy::lb::unpackPresentParams(words, g_window, out);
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
                report("binding: handle %u was returned in the capture but not on replay", h);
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
    RECT rc{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(g_window, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
    if (!g_hidden) ShowWindow(g_window, SW_SHOW);
    IDirect3DDevice9* dev = nullptr;
    const HRESULT hr = g_d3d->CreateDevice(adapter < g_d3d->GetAdapterCount() ? adapter : D3DADAPTER_DEFAULT, type,
                                           g_window, flags, &pp, &dev);
    std::printf("CreateDevice: %ux%u format %d, flags 0x%lX -> 0x%08lX\n", w, h, pp.BackBufferFormat, flags,
                static_cast<unsigned long>(hr));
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
    o->Release();
    setObject(handle, nullptr);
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

// ---- frames ------------------------------------------------------------------------------

// Saves the current back buffer as a 24-bit BMP.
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

bool isPresent(Op op)
{
    return op == Op::Cap_IDirect3DDevice9_Present || op == Op::Cap_IDirect3DSwapChain9_Present;
}

// ---- the record loop ---------------------------------------------------------------------------

size_t g_firstCaptureOp = static_cast<size_t>(Op::Count);

void execute(Op op, uint32_t handle, Reader& r)
{
    HRESULT hr = D3D_OK;
    switch (op) {
#include "generated/decode.inc"
#include "generated/replay.inc"
    // Hand-written records: skip the handle field (it's passed separately).
    case Op::Cap_CreateDevice: r.get<uint32_t>(); createDevice(handle, r); return;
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
    default:
        ++g_err.malformed;
        report("unknown op %u", static_cast<unsigned>(op));
        return;
    }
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

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::fputs("usage: replay <capture> [--d3d9 <dll>] [--frames <n>] [--dump <frame> <bmp>]... [--hidden]\n",
                   stderr);
        return 255;
    }
    std::wstring d3d9Path = L"d3d9.dll";
    unsigned long long maxFrames = 0;
    std::map<unsigned long long, std::wstring> dumps;
    for (int i = 2; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--d3d9") && i + 1 < argc) d3d9Path = argv[++i];
        else if (!wcscmp(argv[i], L"--frames") && i + 1 < argc) maxFrames = _wtoi64(argv[++i]);
        else if (!wcscmp(argv[i], L"--dump") && i + 2 < argc) {
            const unsigned long long frame = _wtoi64(argv[++i]);
            dumps[frame] = argv[++i];
        } else if (!wcscmp(argv[i], L"--hidden")) g_hidden = true;
        else {
            std::fwprintf(stderr, L"unknown option %ls\n", argv[i]);
            return 255;
        }
    }

    // The capture, mapped into memory.
    HANDLE file = CreateFileW(argv[1], GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size{};
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart < 24) {
        std::fwprintf(stderr, L"can't read %ls\n", argv[1]);
        return 255;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    const auto* base = mapping ? static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;
    if (!base) {
        std::fputs("can't map the capture (a 32-bit build can't map a large one)\n", stderr);
        return 255;
    }
    proxy::lb::CaptureHeader header{};
    std::memcpy(&header, base, sizeof header);
    if (std::memcmp(header.magic, "D3D9CAP", 8) != 0 || header.version != proxy::lb::kCaptureVersion) {
        std::fputs("not a capture of this version\n", stderr);
        return 255;
    }
    if (header.opCount != static_cast<uint32_t>(Op::Count) || header.opHash != proxy::lb::opTableHash()) {
        std::fprintf(stderr, "the capture was made by a proxy with a different op table (%u ops, hash %08X; this "
                             "replayer: %u ops, hash %08X). Rebuild both from the same generator output.\n",
                     header.opCount, header.opHash, static_cast<unsigned>(Op::Count), proxy::lb::opTableHash());
        return 255;
    }
    for (size_t i = 0; i < static_cast<size_t>(Op::Count); ++i)
        if (std::strncmp(proxy::lb::kOpNames[i], "Cap_", 4) == 0) {
            g_firstCaptureOp = i;
            break;
        }

    // The D3D9 implementation and a window.
    HMODULE d3d9 = LoadLibraryW(d3d9Path.c_str());
    using CreateFn = IDirect3D9*(WINAPI*)(UINT);
    auto create = d3d9 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
    g_d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!g_d3d) {
        std::fwprintf(stderr, L"can't load Direct3DCreate9 from %ls\n", d3d9Path.c_str());
        return 255;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"replay";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    g_window = CreateWindowW(L"replay", L"D3D9 capture replay", WS_OVERLAPPEDWINDOW, 100, 100, 640, 480, nullptr,
                             nullptr, wc.hInstance, nullptr);

    // Replay.
    const uint8_t* p = base + header.headerBytes;
    const uint8_t* end = base + size.QuadPart;
    unsigned long long records = 0, frames = 0;
    std::map<std::string, unsigned long long> opCounts;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceCounter(&t0);
    while (end - p >= static_cast<ptrdiff_t>(proxy::lb::kHeaderBytes)) {
        uint16_t op16;
        uint32_t total, handle;
        std::memcpy(&op16, p, 2);
        std::memcpy(&total, p + 4, 4);
        std::memcpy(&handle, p + 8, 4);
        if (total < proxy::lb::kHeaderBytes || total > static_cast<size_t>(end - p)) {
            ++g_err.malformed;
            report("malformed record (op %u, %u bytes) at offset %lld; stopping", op16, total,
                   static_cast<long long>(p - base));
            break;
        }
        const Op op = static_cast<Op>(op16);
        if (isPresent(op)) {
            auto dump = dumps.find(frames + 1);
            if (dump != dumps.end()) {
                IDirect3DDevice9* dev = currentDevice();
                const bool ok = dev && dumpBackBuffer(dev, dump->second);
                std::wprintf(L"frame %llu: %ls %ls\n", frames + 1, ok ? L"saved" : L"couldn't save",
                             dump->second.c_str());
            }
        }
        // Starts at the handle field: the generated cases read their object from it.
        Reader r(p + 8, p + total);
        execute(op, handle, r);
        ++records;
        ++opCounts[opName(op)];
        p += total;
        if (isPresent(op)) {
            ++frames;
            pump();
            if (maxFrames && frames >= maxFrames) break;
        }
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    const double seconds = static_cast<double>(t1.QuadPart - t0.QuadPart) / freq.QuadPart;

    // Whatever is still bound (the capture may end before the game released it).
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
    g_d3d->Release();
    DestroyWindow(g_window);

    std::printf("\n");
    compareDeferredFailures();
    std::printf("replayed %llu records, %llu frames in %.2f s (%.1f MB)\n", records, frames, seconds,
                static_cast<double>(p - base) / 1048576.0);
    std::printf("objects still bound at the end: %zu\n", live);
    if (g_err.deviceLost)
        std::printf("the game lost its device %llu times (not an error: the replay is windowed)\n", g_err.deviceLost);
    std::printf("errors: %llu result mismatches, %llu stale handles, %llu binding mismatches, %llu deferred failures, "
                "%llu failed uploads, %llu malformed; %llu calls the capture missed\n",
                g_err.resultMismatch, g_err.stale, g_err.bindMismatch, g_err.deferredFailed, g_err.uploadFailed,
                g_err.malformed, g_err.missed);
    for (const auto& [name, n] : g_failedByOp) std::printf("  failures in %s: %u\n", name.c_str(), n);
    std::vector<std::pair<unsigned long long, std::string>> busiest;
    for (const auto& [name, n] : opCounts) busiest.push_back({n, name});
    std::sort(busiest.rbegin(), busiest.rend());
    std::printf("busiest records:");
    for (size_t i = 0; i < busiest.size() && i < 12; ++i)
        std::printf("%s %s %llu", i ? "," : "", busiest[i].second.c_str(), busiest[i].first);
    std::printf("\n");
    UnmapViewOfFile(base);
    CloseHandle(mapping);
    CloseHandle(file);
    const unsigned long long errors = g_err.total();
    return errors > 255 ? 255 : static_cast<int>(errors);
}
