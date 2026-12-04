#include "proxy.h"

#include <intrin.h>
#include <share.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#include "host.h"
#include "interop.h"

namespace proxy {
namespace {

SRWLOCK g_logLock = SRWLOCK_INIT;
FILE* g_log;

LONG64 qpc()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double qpcSeconds(LONG64 ticks)
{
    static const double perSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    return ticks / perSecond;
}

std::string guidString(REFIID id)
{
    char buf[64];
    snprintf(buf, sizeof buf, "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", id.Data1, id.Data2, id.Data3,
             id.Data4[0], id.Data4[1], id.Data4[2], id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
    return buf;
}

std::string behaviorFlags(DWORD f)
{
    static const struct {
        DWORD bit;
        const char* name;
    } kFlags[] = {{D3DCREATE_FPU_PRESERVE, "FPU_PRESERVE"},
                  {D3DCREATE_MULTITHREADED, "MULTITHREADED"},
                  {D3DCREATE_PUREDEVICE, "PUREDEVICE"},
                  {D3DCREATE_SOFTWARE_VERTEXPROCESSING, "SOFTWARE_VP"},
                  {D3DCREATE_HARDWARE_VERTEXPROCESSING, "HARDWARE_VP"},
                  {D3DCREATE_MIXED_VERTEXPROCESSING, "MIXED_VP"},
                  {D3DCREATE_DISABLE_DRIVER_MANAGEMENT, "DISABLE_DRIVER_MANAGEMENT"},
                  {D3DCREATE_ADAPTERGROUP_DEVICE, "ADAPTERGROUP"},
                  {D3DCREATE_NOWINDOWCHANGES, "NOWINDOWCHANGES"}};
    std::string s;
    for (const auto& k : kFlags)
        if (f & k.bit) s += std::string(s.empty() ? "" : "|") + k.name;
    char rest[32];
    snprintf(rest, sizeof rest, "%s0x%lX", s.empty() ? "" : " = ", f);
    return s + rest;
}

void logPresentParams(const char* what, const D3DPRESENT_PARAMETERS* pp)
{
    if (!pp) {
        log("  %s: (null)", what);
        return;
    }
    log("  %s: %ux%u format %d x%u buffers, multisample %d/%lu, swap effect %d, window %p, %s, "
        "auto depth %d (format %d), flags 0x%lX, refresh %u Hz, interval 0x%X",
        what, pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, pp->BackBufferCount,
        pp->MultiSampleType, pp->MultiSampleQuality, pp->SwapEffect, static_cast<void*>(pp->hDeviceWindow),
        pp->Windowed ? "windowed" : "fullscreen", pp->EnableAutoDepthStencil, pp->AutoDepthStencilFormat, pp->Flags,
        pp->FullScreen_RefreshRateInHz, pp->PresentationInterval);
}

// Host=present: the real device's window. Never shown, so DXVK in the game
// never touches the game's window; the render host presents there instead.
HWND makeHiddenWindow(UINT width, UINT height)
{
    static const ATOM cls = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = self();
        wc.lpszClassName = L"D3D9ProxyOffscreen";
        return RegisterClassW(&wc);
    }();
    if (!cls) return nullptr;
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"D3D9ProxyOffscreen", L"D3D9 proxy (offscreen)",
                           WS_POPUP, 0, 0, static_cast<int>(width ? width : 640), static_cast<int>(height ? height : 480),
                           nullptr, nullptr, self(), nullptr);
}

// A windowed device with no back buffer size takes its window's: the game's.
void fillWindowSize(D3DPRESENT_PARAMETERS* p, HWND gameWindow)
{
    RECT rc{};
    if (p->BackBufferWidth && p->BackBufferHeight) return;
    if (!gameWindow || !GetClientRect(gameWindow, &rc)) return;
    if (!p->BackBufferWidth) p->BackBufferWidth = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    if (!p->BackBufferHeight) p->BackBufferHeight = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
}

// The real device's parameters: the game's, on the hidden window, windowed,
// without vsync (the game is paced by the host's Present replies).
D3DPRESENT_PARAMETERS offscreenParams(const D3DPRESENT_PARAMETERS& recorded, HWND hidden)
{
    D3DPRESENT_PARAMETERS p = recorded;
    p.hDeviceWindow = hidden;
    p.Windowed = TRUE;
    p.FullScreen_RefreshRateInHz = 0;
    p.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    return p;
}

// What D3D9 fills in (sizes, format, count) goes back from `from` to `to`.
void copyFilledIn(const D3DPRESENT_PARAMETERS& from, D3DPRESENT_PARAMETERS* to)
{
    to->BackBufferWidth = from.BackBufferWidth;
    to->BackBufferHeight = from.BackBufferHeight;
    to->BackBufferFormat = from.BackBufferFormat;
    to->BackBufferCount = from.BackBufferCount;
}

// ---- part 4b: CreateDevice and Reset without DXVK, by DXVK's rules ----

// D3D9InterfaceEx::ValidatePresentationParameters (a device that isn't Ex).
HRESULT validatePresentParams(const D3DPRESENT_PARAMETERS* pp)
{
    if (!pp) return D3DERR_INVALIDCALL;
    if (pp->SwapEffect > D3DSWAPEFFECT_COPY || !pp->SwapEffect) return D3DERR_INVALIDCALL;
    if (pp->BackBufferCount > D3DPRESENT_BACK_BUFFERS_MAX) return D3DERR_INVALIDCALL;
    if (pp->SwapEffect == D3DSWAPEFFECT_COPY && pp->BackBufferCount > 1) return D3DERR_INVALIDCALL;
    const UINT i = pp->PresentationInterval;
    if (!pp->Windowed && i != D3DPRESENT_INTERVAL_DEFAULT && i != D3DPRESENT_INTERVAL_ONE &&
        i != D3DPRESENT_INTERVAL_TWO && i != D3DPRESENT_INTERVAL_THREE && i != D3DPRESENT_INTERVAL_FOUR &&
        i != D3DPRESENT_INTERVAL_IMMEDIATE)
        return D3DERR_INVALIDCALL;
    return D3D_OK;
}

// D3D9InterfaceEx::CreateDeviceEx's checks before it makes anything.
HRESULT validateCreate(D3DDEVTYPE type, DWORD flags, const D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    if (!out || !pp) return D3DERR_INVALIDCALL;
    if (type == D3DDEVTYPE_SW) return D3DERR_INVALIDCALL;
    if ((flags & D3DCREATE_PUREDEVICE) && !(flags & D3DCREATE_HARDWARE_VERTEXPROCESSING) &&
        type != D3DDEVTYPE_REF && type != D3DDEVTYPE_NULLREF)
        return D3DERR_INVALIDCALL;
    return type == D3DDEVTYPE_NULLREF ? D3D_OK : validatePresentParams(pp);
}

// D3D9SwapChainEx::NormalizePresentParameters: what D3D9 fills in.
void normalizePresentParams(D3DPRESENT_PARAMETERS* p, HWND window)
{
    if (!p->hDeviceWindow) p->hDeviceWindow = window;
    p->BackBufferCount = std::max(p->BackBufferCount, 1u);
    if (p->Windowed) {
        fillWindowSize(p, p->hDeviceWindow);
    } else if (!p->BackBufferWidth || !p->BackBufferHeight) {
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            if (!p->BackBufferWidth) p->BackBufferWidth = static_cast<UINT>(mi.rcMonitor.right - mi.rcMonitor.left);
            if (!p->BackBufferHeight) p->BackBufferHeight = static_cast<UINT>(mi.rcMonitor.bottom - mi.rcMonitor.top);
        }
    }
    if (p->BackBufferFormat == D3DFMT_UNKNOWN) p->BackBufferFormat = D3DFMT_X8R8G8B8;
}

// noReal's counts (proxy.h).
SRWLOCK g_noRealLock = SRWLOCK_INIT;
std::map<std::string, unsigned> g_noReal;

// Every sync call since the start, by method (defined with the report below).
std::string syncTotals();

}  // namespace

// ---- utilities --------------------------------------------------------------

HMODULE self()
{
    static HMODULE m = [] {
        HMODULE h = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&self), &h);
        return h;
    }();
    return m;
}

std::wstring moduleDir()
{
    wchar_t path[MAX_PATH * 2];
    GetModuleFileNameW(self(), path, _countof(path));
    std::wstring dir = path;
    return dir.substr(0, dir.find_last_of(L'\\') + 1);
}

std::string narrow(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

void log(const char* format, ...)
{
    char line[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);

    SYSTEMTIME t;
    GetLocalTime(&t);
    AcquireSRWLockExclusive(&g_logLock);
    if (!g_log) {
        const std::wstring path = moduleDir() + L"D3D9Proxy.log";
        const std::wstring prev = moduleDir() + L"D3D9Proxy.prev.log";
        MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
        g_log = _wfsopen(path.c_str(), L"w", _SH_DENYNO);  // readable while the game runs
    }
    if (g_log) {
        fprintf(g_log, "%02u:%02u:%02u.%03u  %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void noteFirstUse(const char* iface, const char* method) { log("first use: %s::%s", iface, method); }

HRESULT noReal(const char* what)
{
    AcquireSRWLockExclusive(&g_noRealLock);
    const bool first = g_noReal[what]++ == 0;
    ReleaseSRWLockExclusive(&g_noRealLock);
    if (first)
        log("no DXVK: %s needs a real object and there is none (GameDxvk=0): D3DERR_INVALIDCALL or nothing (logged "
            "once; counted at the end)",
            what);
    return D3DERR_INVALIDCALL;
}

HRESULT presentWithoutHost()
{
    static LONG logged = 0;
    if (!InterlockedExchange(&logged, 1))
        log("present: no DXVK in the game and the render host is gone: Present says D3DERR_DEVICELOST from here");
    return D3DERR_DEVICELOST;
}

std::string noRealTotals()
{
    AcquireSRWLockShared(&g_noRealLock);
    std::string s;
    for (const auto& [what, n] : g_noReal) s += (s.empty() ? "" : ", ") + what + " " + std::to_string(n);
    ReleaseSRWLockShared(&g_noRealLock);
    return s.empty() ? s : "calls without a real object (no DXVK): " + s;
}

// Logs each pass-through QueryInterface IID once per interface.
void noteBypass(const char* who, REFIID riid, HRESULT hr)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static std::set<std::string> seen;
    const std::string id = guidString(riid);
    AcquireSRWLockExclusive(&lock);
    const bool first = seen.insert(std::string(who) + id).second;
    ReleaseSRWLockExclusive(&lock);
    if (first)
        log("%s::QueryInterface(%s) -> 0x%08lX, passed to the real object%s", who, id.c_str(), hr,
            SUCCEEDED(hr) ? " (the caller now holds an unwrapped interface)" : "");
}

IDirect3D9* wrapDirect3D9(IDirect3D9* real)
{
    lb::init();  // decides the mode once, before any device exists
    if (lb::g_enabled) {
        lb::lock();
        cap::onDirect3D();  // the host starts here (GameDxvk=0: it has), to answer IDirect3D9's queries too
        lb::unlock();
    }
    // GameDxvk=0: the host is all there is. It was ready at the first export
    // call (or the game would have its own D3D9), so this is a host that died
    // since: the game gets no IDirect3D9, and says it can't start Direct3D.
    if (!real && !host::streaming()) {
        log("Direct3DCreate9: no DXVK in the game and the render host isn't running: no IDirect3D9");
        return nullptr;
    }
    return new Direct3D9Proxy(real);
}

// ---- IDirect3D9 ---------------------------------------------------------------

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::QueryInterface(REFIID riid, void** out)
{
    countCall(kIdx_QueryInterface);
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3D9) {
        AddRef();
        *out = this;
        return S_OK;
    }
    HRESULT hr;
    if (interop::query(this, real_, riid, out, _ReturnAddress(), &hr)) return hr;  // DXVK's interop (1c)
    if (!real_) {  // GameDxvk=0: DXVK has nothing else for a plain IDirect3D9 either
        *out = nullptr;
        noteBypass("IDirect3D9 (no DXVK)", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    hr = real_->QueryInterface(riid, out);
    noteBypass("IDirect3D9", riid, hr);
    return hr;
}

ULONG STDMETHODCALLTYPE Direct3D9Proxy::AddRef()
{
    countCall(kIdx_AddRef);
    if (!real_) return static_cast<ULONG>(InterlockedIncrement(&refs_));
    return real_->AddRef();
}

// The wrapper lives exactly as long as the real object: it goes when the
// real reference count reaches zero.
ULONG STDMETHODCALLTYPE Direct3D9Proxy::Release()
{
    countCall(kIdx_Release);
    const ULONG n = real_ ? real_->Release() : static_cast<ULONG>(InterlockedDecrement(&refs_));
    if (n == 0) {
        log("IDirect3D9 released");
        // The game never releases its device at exit, only this: the totals go here too.
        if (lb::g_enabled) log("  %s; %s", cacheTotals().c_str(), refcountTotals().c_str());
        if (const std::string d = host::direct3DStats(false); !d.empty()) log("  %s", d.c_str());
        if (lb::g_enabled) log("  %s", syncTotals().c_str());
        if (const std::string r = noRealTotals(); !r.empty()) log("  %s", r.c_str());
        delete this;
    }
    return n;
}

HRESULT STDMETHODCALLTYPE Direct3D9Proxy::CreateDevice(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                                       D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    countCall(kIdx_CreateDevice);
    log("CreateDevice(adapter %u, type %d, focus window %p, flags %s)", adapter, type, static_cast<void*>(focus),
        behaviorFlags(flags).c_str());
    logPresentParams("requested", pp);
    if (!real_) return createWithoutDxvk(adapter, type, focus, flags, pp, out);

    // Host=present: the real device goes on a hidden window of ours; the
    // stream records the game's window, for the render host.
    HWND hidden = nullptr, gameWindow = nullptr;
    D3DPRESENT_PARAMETERS realPP{}, recorded{};
    D3DPRESENT_PARAMETERS* use = pp;
    if (lb::g_enabled && host::presenting() && pp) {
        gameWindow = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
        recorded = *pp;
        recorded.hDeviceWindow = gameWindow;
        fillWindowSize(&recorded, gameWindow);
        hidden = makeHiddenWindow(recorded.BackBufferWidth, recorded.BackBufferHeight);
        if (hidden) {
            realPP = offscreenParams(recorded, hidden);
            use = &realPP;
            log("  present: the game's DXVK renders to a hidden window (%p), windowed and without vsync; the "
                "render host presents into the game's window %p%s",
                static_cast<void*>(hidden), static_cast<void*>(gameWindow),
                pp->Windowed ? "" : " (the game asked for fullscreen: the host shows it windowed)");
        } else {
            log("  present: can't make a hidden window (error %lu); the game presents itself", GetLastError());
        }
    }

    IDirect3DDevice9* device = nullptr;
    const HRESULT hr = real_->CreateDevice(adapter, type, hidden ? hidden : focus, flags, use, out ? &device : nullptr);
    if (hidden && SUCCEEDED(hr)) {
        copyFilledIn(realPP, pp);
        copyFilledIn(realPP, &recorded);
    }
    if (SUCCEEDED(hr) && device) {
        auto* wrapped = new Device9Proxy(device, this);
        *out = wrapped;
        wrapped->setCreationParameters({adapter, type, focus, flags});
        if (hidden) {
            wrapped->setOffscreen(hidden, gameWindow, *pp);
            wrapped->showBorderless(!pp->Windowed);
        }
        if (lb::g_enabled) {
            lb::lock();
            cap::startDevice(wrapped->handle(), adapter, type, flags, hidden ? &recorded : pp);
            // Part 4a: the implicit objects' wrappers, and the shadow from the device's defaults.
            D3DPRESENT_PARAMETERS seen = *pp;
            if (hidden && !seen.hDeviceWindow) seen.hDeviceWindow = gameWindow;
            wrapped->setPresentParams(seen);
            creates::implicitObjects(*wrapped, seen, true);
            // No-draw (3b): only once the host is there to draw instead.
            if (hidden && !host::gameDraws() && host::streaming() && !lb::g_skipDraws &&
                !lb::g_drawsBack) {
                lb::g_skipDraws = true;
                log("  no-draw: the game's DXVK skips draws and clears from here (GameDraws=0); the render host draws");
            }
            lb::unlock();
        }
        logPresentParams("actual", pp);
        log("  -> device %p, wrapped as %p", static_cast<void*>(device), static_cast<void*>(*out));
    } else {
        log("  -> failed: 0x%08lX", hr);
        if (hidden) DestroyWindow(hidden);
        if (lb::g_enabled) {  // the render host tries the same call (step 4)
            lb::lock();
            cap::failedDevice(adapter, type, flags, hidden ? &recorded : pp, hr);
            lb::unlock();
        }
    }
    return hr;
}

// GameDxvk=0 (part 4b): DXVK's checks on the game side (the game's first
// try, a pure device without a vertex processing flag, fails here, and the
// host tries it too, as before), then the device is the render host's to
// make: its answer decides. The present parameters are filled in as DXVK
// fills them; the host's device goes on the game's window.
HRESULT Direct3D9Proxy::createWithoutDxvk(UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                          D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    if (out) *out = nullptr;
    HWND gameWindow = pp ? (pp->hDeviceWindow ? pp->hDeviceWindow : focus) : nullptr;
    D3DPRESENT_PARAMETERS filled{};
    if (pp) {
        filled = *pp;
        normalizePresentParams(&filled, gameWindow);
    }
    HRESULT hr = validateCreate(type, flags, pp, out);
    if (FAILED(hr)) {
        log("  -> failed: 0x%08lX (DXVK's checks, on the game side: no DXVK in the game)", hr);
        lb::lock();
        cap::failedDevice(adapter, type, flags, pp ? &filled : nullptr, hr);  // the host's answer is checked
        lb::unlock();
        return hr;
    }
    // DXVK's D3DRS_POINTSIZE_MAX after a reset is the caps' MaxPointSize: the host's caps.
    D3DCAPS9 caps{};
    const bool haveCaps = SUCCEEDED(GetDeviceCaps(adapter, type, &caps));

    auto* wrapped = new Device9Proxy(nullptr, this);
    wrapped->setCreationParameters({adapter, type, focus, flags});
    HRESULT result = D3DERR_NOTAVAILABLE;
    lb::lock();
    {
        host::HostAnswer answer;
        cap::startDevice(wrapped->handle(), adapter, type, flags, &filled);
        if (!answer.take(&result)) log("  no answer from the render host");
    }
    lb::unlock();
    log("  the host's answer: 0x%08lX", result);
    if (FAILED(result)) {
        wrapped->Release();
        log("  -> failed: 0x%08lX", result);
        return result;
    }
    copyFilledIn(filled, pp);
    *out = wrapped;
    wrapped->setOffscreen(nullptr, gameWindow, *pp);
    wrapped->showBorderless(!pp->Windowed);
    if (haveCaps) {
        DWORD bits;
        std::memcpy(&bits, &caps.MaxPointSize, sizeof bits);
        wrapped->shadow().setPointSizeMax(bits);
    }
    lb::lock();
    wrapped->setPresentParams(filled);
    creates::implicitObjects(*wrapped, filled, true);
    lb::unlock();
    log("  present: no DXVK in the game: the render host makes the device and presents into the game's window %p",
        static_cast<void*>(gameWindow));
    logPresentParams("actual", pp);
    log("  -> no real device (GameDxvk=0), wrapped as %p", static_cast<void*>(wrapped));
    return D3D_OK;
}

// ---- IDirect3DDevice9 ---------------------------------------------------------

Device9Proxy::Device9Proxy(IDirect3DDevice9* real, Direct3D9Proxy* parent) : real_(real), parent_(parent)
{
    parent_->AddRef();
    if (lb::g_enabled && !real) {  // GameDxvk=0: the game's AddRef/Release are all there is
        handle_ = lb::allocHandle(nullptr);
        refs_ = 1;
    } else if (lb::g_enabled) {
        handle_ = lb::allocHandle(real);
        real->AddRef();
        refs_ = static_cast<LONG>(real->Release());  // 1: no object of the device has a count yet
    }
    if (real) findAutoDepthStencil();
    const std::wstring ini = moduleDir() + L"D3D9Proxy.ini";
    reportSeconds_ = std::max(1u, GetPrivateProfileIntW(L"Proxy", L"ReportSeconds", 10, ini.c_str()));
}

void Device9Proxy::findAutoDepthStencil()
{
    autoDepth_ = nullptr;
    IDirect3DSurface9* ds = nullptr;
    if (SUCCEEDED(real_->GetDepthStencilSurface(&ds)) && ds) {
        autoDepth_ = ds;
        ds->Release();
    }
}

Device9Proxy::~Device9Proxy()
{
    log("device released after %u stats reports", reports_);
    if (lb::g_enabled) log("  %s; %s", cacheTotals().c_str(), refcountTotals().c_str());
    purgeDevice(this);
    if (lb::g_enabled) {
        lb::lock();
        cap::onDeviceDestroyed(handle_);
        lb::unlock();
    }
    lb::freeHandle(handle_);
    parent_->Release();
    showBorderless(false);  // as DXVK leaves fullscreen when its swap chain goes
    // The real device is gone. DestroyWindow works only on the thread that
    // made the window; from any other, the window closes itself.
    if (hidden_ && !DestroyWindow(hidden_)) PostMessageW(hidden_, WM_CLOSE, 0, 0);
}

void Device9Proxy::setOffscreen(HWND hidden, HWND gameWindow, const D3DPRESENT_PARAMETERS& game)
{
    hidden_ = hidden;
    gameWindow_ = gameWindow;
    gamePP_ = game;
}

void Device9Proxy::showBorderless(bool fullscreen)
{
    HWND w = gameWindow_;
    if (!w || !IsWindow(w)) return;
    if (fullscreen) {
        HMONITOR mon = MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(mon, &mi)) return;
        const RECT& m = mi.rcMonitor;
        if (!borderless_) {
            savedStyle_ = GetWindowLongPtrW(w, GWL_STYLE);
            savedExStyle_ = GetWindowLongPtrW(w, GWL_EXSTYLE);
            GetWindowRect(w, &savedRect_);
            borderless_ = true;
            log("present: the game asked for fullscreen (%ux%u at %u Hz): its window becomes borderless over its "
                "monitor (%ldx%ld at %ld,%ld), and the render host shows the frame there without a mode change",
                gamePP_.BackBufferWidth, gamePP_.BackBufferHeight, gamePP_.FullScreen_RefreshRateInHz,
                m.right - m.left, m.bottom - m.top, m.left, m.top);
        }
        // What D3D9 does for exclusive fullscreen: a popup, no frame, over the whole monitor.
        const LONG_PTR style = (savedStyle_ & ~(WS_OVERLAPPEDWINDOW | WS_DLGFRAME | WS_BORDER)) | WS_POPUP;
        const LONG_PTR exStyle =
            savedExStyle_ & ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE);
        SetWindowLongPtrW(w, GWL_STYLE, style);
        SetWindowLongPtrW(w, GWL_EXSTYLE, exStyle);
        SetWindowPos(w, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    } else if (borderless_) {
        borderless_ = false;
        SetWindowLongPtrW(w, GWL_STYLE, savedStyle_);
        SetWindowLongPtrW(w, GWL_EXSTYLE, savedExStyle_);
        SetWindowPos(w, nullptr, savedRect_.left, savedRect_.top, savedRect_.right - savedRect_.left,
                     savedRect_.bottom - savedRect_.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        log("present: the game's window has its own style and place back");
    }
}

HWND Device9Proxy::presentWindow(HWND override)
{
    if (!hidden_ || host::streaming()) return override;
    if (!fellBack_) {
        fellBack_ = true;
        log("present: the render host is gone; the game presents to its own window again");
    }
    return override ? override : gameWindow_;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::QueryInterface(REFIID riid, void** out)
{
    countCall(kIdx_QueryInterface);
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DDevice9) {
        AddRef();
        *out = this;
        return S_OK;
    }
    // Part 4a: DXVK's answer for a device that isn't extended (Direct3DCreate9
    // makes none), on the game side. GTA IV asks once.
    if (lb::g_enabled && riid == IID_IDirect3DDevice9Ex && !lb::g_verifyShadow) {
        *out = nullptr;
        noteBypass("IDirect3DDevice9 (answered on the game side)", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    if (!real_) {  // GameDxvk=0: DXVK has nothing else for this device either
        *out = nullptr;
        noteBypass("IDirect3DDevice9 (no DXVK)", riid, E_NOINTERFACE);
        return E_NOINTERFACE;
    }
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_QueryInterface);
    const HRESULT hr = real_->QueryInterface(riid, out);
    noteBypass("IDirect3DDevice9", riid, hr);
    return hr;
}

// Loopback mode (part 4a): counted on the game side, with DXVK's rule (see
// childRefs); the real AddRef/Release are commands that check the count. The
// last Release is a sync call, so the device only goes once DXVK agrees.
ULONG STDMETHODCALLTYPE Device9Proxy::AddRef()
{
    countCall(kIdx_AddRef);
    if (!lb::g_enabled || handle_ == lb::kNoHandle) return real_->AddRef();
    lb::lock();
    const LONG n = InterlockedIncrement(&refs_);
    {
        lb::Encoder e(lb::Op::Ref_AddRef, handle_, 4);
        e.put(static_cast<uint32_t>(n));
    }
    lb::unlock();
    return static_cast<ULONG>(n);
}

ULONG STDMETHODCALLTYPE Device9Proxy::Release()
{
    countCall(kIdx_Release);
    if (lb::g_enabled && handle_ != lb::kNoHandle) {
        lb::lock();
        const LONG n = InterlockedDecrement(&refs_);
        if (n > 0) {
            {
                lb::Encoder e(lb::Op::Ref_Release, handle_, 4);
                e.put(static_cast<uint32_t>(n));
            }
            lb::unlock();
            return static_cast<ULONG>(n);
        }
        lb::unlock();
    }
    lb::SyncScope sync;  // run queued commands before the device can go away
    if (sync.active()) countSync(kIdx_Release);
    const ULONG n = real_ ? real_->Release() : 0;  // GameDxvk=0: the game-side count reached 0
    if (sync.active() && real_) {
        checkDeferredRef("Release", handle_, 0, n);
        refs_ = static_cast<LONG>(n);  // DXVK's, if they differ
    }
    if (n == 0) delete this;
    return n;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::GetDirect3D(IDirect3D9** out)
{
    countCall(kIdx_GetDirect3D);
    if (!out) return D3DERR_INVALIDCALL;
    parent_->AddRef();
    *out = parent_;
    return D3D_OK;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::Reset(D3DPRESENT_PARAMETERS* pp)
{
    countCall(kIdx_Reset);
    if (!real_) return resetWithoutDxvk(pp);
    lb::SyncScope sync;
    if (sync.active()) countSync(kIdx_Reset);
    log("Reset");
    logPresentParams("requested", pp);
    // Reset replaces the back buffers and the automatic depth stencil: drop
    // their idle wrappers first (in a capture, their handles are destroyed
    // before the Reset record, as a replayer needs).
    dropImplicitWrappers(this);
    // Host=present: the real device stays on the hidden window, windowed.
    D3DPRESENT_PARAMETERS realPP{}, recorded{};
    D3DPRESENT_PARAMETERS* use = pp;
    if (hidden_ && pp) {
        if (pp->hDeviceWindow) gameWindow_ = pp->hDeviceWindow;
        recorded = *pp;
        recorded.hDeviceWindow = gameWindow_;
        fillWindowSize(&recorded, gameWindow_);
        realPP = offscreenParams(recorded, hidden_);
        SetWindowPos(hidden_, nullptr, 0, 0, static_cast<int>(realPP.BackBufferWidth),
                     static_cast<int>(realPP.BackBufferHeight), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        use = &realPP;
    }
    const HRESULT hr = real_->Reset(use);
    log("  -> 0x%08lX", hr);
    if (use != pp && SUCCEEDED(hr)) {
        copyFilledIn(realPP, pp);
        copyFilledIn(realPP, &recorded);
        gamePP_ = *pp;
        showBorderless(!pp->Windowed);
    }
    if (SUCCEEDED(hr)) findAutoDepthStencil();
    HRESULT result = hr;  // with the host's answers (4c part 3), the host's; its DXVK's is checked
    if (cap::g_on && sync.active()) {
        host::HostAnswer answer;
        capture_Reset(handle_, use != pp ? &recorded : pp, static_cast<uint32_t>(hr));
        if (answer.take(&result)) log("  the host's answer: 0x%08lX", result);
    }
    if (lb::g_enabled) {
        shadow_.endRecording();
        // Part 4a: the new implicit objects' wrappers, and the shadow back to
        // the device's defaults; without deferred creates, every state unknown.
        bool known = false;
        if (SUCCEEDED(result) && pp) {
            D3DPRESENT_PARAMETERS seen = *pp;
            if (hidden_ && !seen.hDeviceWindow) seen.hDeviceWindow = gameWindow_;
            setPresentParams(seen);
            known = creates::implicitObjects(*this, seen, false);
        }
        if (!known) shadow_.invalidate();
    }
    return result;
}

// GameDxvk=0 (part 4b): DXVK's checks, then the host resets its device (its
// answer decides) and the game side does the rest as after any Reset.
HRESULT Device9Proxy::resetWithoutDxvk(D3DPRESENT_PARAMETERS* pp)
{
    lb::SyncScope sync;
    countSync(kIdx_Reset);
    log("Reset");
    logPresentParams("requested", pp);
    if (const HRESULT bad = validatePresentParams(pp); FAILED(bad)) {
        log("  -> 0x%08lX (DXVK's checks, on the game side)", bad);
        return bad;
    }
    dropImplicitWrappers(this);
    if (pp->hDeviceWindow) gameWindow_ = pp->hDeviceWindow;
    D3DPRESENT_PARAMETERS filled = *pp;
    filled.hDeviceWindow = gameWindow_;
    normalizePresentParams(&filled, gameWindow_);
    HRESULT result = D3DERR_DEVICELOST;  // with no host, there's no device to reset
    if (cap::g_on) {
        host::HostAnswer answer;
        capture_Reset(handle_, &filled, D3D_OK);  // the host's answer is checked against D3D_OK too
        if (!answer.take(&result)) log("  no answer from the render host");
    }
    log("  the host's answer: 0x%08lX", result);
    shadow_.endRecording();
    bool known = false;
    if (SUCCEEDED(result)) {
        copyFilledIn(filled, pp);
        gamePP_ = *pp;
        showBorderless(!pp->Windowed);
        setPresentParams(filled);
        known = creates::implicitObjects(*this, filled, false);
    }
    if (!known) shadow_.invalidate();
    return result;
}

HRESULT STDMETHODCALLTYPE Device9Proxy::Present(CONST RECT* src, CONST RECT* dst, HWND window, CONST RGNDATA* dirty)
{
    countCall(kIdx_Present);
    lb::SyncScope sync;
    // With the host's answers (4c part 3) Present isn't a round trip: the game
    // is told D3D_OK, and the host's reply is checked (and paces the game).
    if (sync.active() && !host::answers()) countSync(kIdx_Present);
    onFrame();
    if (!real_) {  // GameDxvk=0: the host's Present is the only one (its reply is checked against D3D_OK)
        if (!cap::g_on || !sync.active()) return presentWithoutHost();
        capture_Present(handle_, src, dst, window, dirty, D3D_OK);
        cap::onPresent();
        return D3D_OK;
    }
    const HRESULT hr = real_->Present(src, dst, presentWindow(window), dirty);
    if (cap::g_on && sync.active()) {
        capture_Present(handle_, src, dst, window, dirty, static_cast<uint32_t>(hr));
        cap::onPresent();
    }
    return sync.active() && host::answers() ? D3D_OK : hr;
}

void Device9Proxy::onFrame()
{
    const LONG64 now = qpc();
    if (!lastReport_) {  // first frame: start the clock
        lastReport_ = now;
        report(0);       // baseline only (seconds == 0 prints nothing)
        return;
    }
    ++frames_;
    const double elapsed = qpcSeconds(now - lastReport_);
    if (elapsed >= reportSeconds_) {
        report(elapsed);
        lastReport_ = now;
        frames_ = 0;
    }
}

namespace {

// Call counters of every wrapper class, for the periodic report.
struct StatsSource {
    const char* iface;
    const char* const* names;
    unsigned* calls;
    unsigned* syncs;  // loopback: calls that flushed and ran directly
    int count;
    std::vector<unsigned> last, lastSyncs;
};

std::vector<StatsSource>& statsSources()
{
    static std::vector<StatsSource> sources = [] {
        std::vector<StatsSource> v;
#define PROXY_STATS(cls) \
    v.push_back({cls::kInterfaceName, cls::kMethodNames, cls::calls_, cls::syncs_, cls::kMethodCount,                  std::vector<unsigned>(cls::kMethodCount), std::vector<unsigned>(cls::kMethodCount)});
#include "generated/stats_classes.inc"
#undef PROXY_STATS
        return v;
    }();
    return sources;
}

// Part 4a: what still went to the game's DXVK directly over the whole run
// (startup and Resets included, which the per-frame lines miss): what part
// 4b has to answer without it.
std::string syncTotals()
{
    struct Row {
        unsigned n;
        std::string name;
    };
    std::vector<Row> rows;
    for (const StatsSource& src : statsSources())
        for (int i = 0; i < src.count; ++i)
            if (src.syncs[i]) rows.push_back({src.syncs[i], std::string(src.iface) + "::" + src.names[i]});
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.n > b.n; });
    std::string s = "sync calls since the start (each a call to the game's DXVK, or the host's answer):";
    for (size_t i = 0; i < rows.size(); ++i) s += (i ? ", " : " ") + rows[i].name + " " + std::to_string(rows[i].n);
    return rows.empty() ? s + " none" : s;
}

}  // namespace

// Every ReportSeconds: frame rate, D3D9 calls per frame (all interfaces), the
// busiest methods and the number of live wrappers. Every 6th report (about a
// minute) also lists every method used so far.
void Device9Proxy::report(double seconds)
{
    struct Row {
        unsigned delta;
        const char* iface;
        const char* method;
    };
    std::vector<Row> rows, syncRows;
    unsigned long long total = 0;
    int used = 0, methods = 0;
    for (StatsSource& src : statsSources()) {
        for (int i = 0; i < src.count; ++i) {
            const unsigned now = src.calls[i];
            const unsigned delta = now - src.last[i];
            src.last[i] = now;
            ++methods;
            if (now) ++used;
            if (delta) rows.push_back({delta, src.iface, src.names[i]});
            total += delta;
            const unsigned syncDelta = src.syncs[i] - src.lastSyncs[i];
            src.lastSyncs[i] = src.syncs[i];
            if (syncDelta) syncRows.push_back({syncDelta, src.iface, src.names[i]});
        }
    }
    if (seconds <= 0) return;  // baseline

    const auto busiestFirst = [](const Row& a, const Row& b) { return a.delta > b.delta; };
    std::sort(rows.begin(), rows.end(), busiestFirst);
    std::sort(syncRows.begin(), syncRows.end(), busiestFirst);
    const double frames = frames_ ? frames_ : 1;
    ++reports_;
    log("--- %.1f s: %u frames (%.1f fps), %.0f D3D9 calls per frame, %d of %d methods used so far, %zu live "
        "wrappers ---",
        seconds, frames_, frames_ / seconds, total / frames, used, methods, liveWrappers());
    log("  wrappers by kind (live, +created -destroyed this interval): %s", wrapperStats().c_str());
    if (lb::g_enabled) {
        log("  %s", lb::stats(frames).c_str());
        if (const std::string s = staging::stats(frames); !s.empty()) log("  %s", s.c_str());
        if (const std::string s = staging::transientStats(frames); !s.empty()) log("  %s", s.c_str());
        if (const std::string s = creates::stats(frames); !s.empty()) log("  %s", s.c_str());
        log("  %s", lb::shadowStats(frames).c_str());
        log("  %s", cacheStats(frames).c_str());
        log("  %s", refcountStats().c_str());
        if (const std::string c = cap::stats(); !c.empty()) log("  %s", c.c_str());
        if (const std::string h = host::stats(); !h.empty()) log("  %s", h.c_str());
        if (const std::string h = host::replyStats(frames); !h.empty()) log("  %s", h.c_str());
        if (const std::string d = host::direct3DStats(true); !d.empty()) log("  %s", d.c_str());
        std::string top;
        for (size_t i = 0; i < syncRows.size() && i < 15; ++i) {
            char item[160];
            snprintf(item, sizeof item, "%s%s::%s %.1f", top.empty() ? "" : ", ", syncRows[i].iface,
                     syncRows[i].method, syncRows[i].delta / frames);
            top += item;
        }
        log("  sync calls per frame (each would be a round trip): %s", top.c_str());
    }
    for (size_t i = 0; i < rows.size() && i < 30; ++i)
        log("  %10.1f  %s::%s", rows[i].delta / frames, rows[i].iface, rows[i].method);

    if (reports_ % 6 == 1) {
        for (const StatsSource& src : statsSources()) {
            std::string list;
            for (int i = 0; i < src.count; ++i)
                if (src.calls[i]) list += std::string(list.empty() ? "" : ", ") + src.names[i];
            if (!list.empty()) log("  %s methods used so far: %s", src.iface, list.c_str());
        }
    }
}

}  // namespace proxy