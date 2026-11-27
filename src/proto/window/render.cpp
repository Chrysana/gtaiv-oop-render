// WinTestRender (x64): the render-host half of the cross-process window
// prototype. It draws with D3D9 into a window that belongs to another
// process (WinTestOwner, standing in for GTAIV.exe), in one of two ways:
//
//   child   creates its own WS_CHILD window inside the owner's window and
//           renders there (how Chromium's GPU process does it). The child is
//           WS_DISABLED so mouse and keyboard input go to the owner.
//   direct  hands the owner's window itself to CreateDevice.
//
// Every second it prints the frame rate and the worst frame time, and how
// long the owner took to answer a WM_NULL (to see whether an owner stall
// freezes rendering). It follows the owner's client size with Reset, and
// exits when the owner's window goes away.
//
// usage: WinTestRender --hwnd <hex> [--mode child|direct] [--d3d9 <dll>] [--vsync]

#include <windows.h>
#include <d3d9.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

static_assert(sizeof(void*) == 8, "WinTestRender is the 64-bit half: build it with the x64 preset");

namespace {

// DXVK answers QueryInterface for this IID on IDirect3D9 (its interop interface).
constexpr GUID kDxvkInteropIid = {0x3461a81b, 0xce41, 0x485b, {0xb6, 0xb5, 0xfc, 0xf0, 0x8b, 0xa6, 0xa6, 0xbd}};

LONG64 qpcFreq()
{
    static LONG64 f = [] { LARGE_INTEGER li; QueryPerformanceFrequency(&li); return li.QuadPart; }();
    return f;
}
double nowMs()
{
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return 1000.0 * static_cast<double>(li.QuadPart) / static_cast<double>(qpcFreq());
}

void say(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::printf("[render] ");
    std::vprintf(format, args);
    std::printf("\n");
    std::fflush(stdout);
    va_end(args);
}

LRESULT CALLBACK childProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1;  // D3D covers the whole client area
    case WM_PAINT: ValidateRect(hwnd, nullptr); return 0;
    case WM_NCHITTEST: return HTTRANSPARENT;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND createChild(HWND parent, int w, int h)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = childProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WinTestRenderChild";
    wc.hCursor = nullptr;
    RegisterClassW(&wc);
    return CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"",
                           WS_CHILD | WS_VISIBLE | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, w, h, parent,
                           nullptr, wc.hInstance, nullptr);
}

SIZE clientSize(HWND hwnd)
{
    RECT rc{};
    GetClientRect(hwnd, &rc);
    return {rc.right - rc.left, rc.bottom - rc.top};
}

void pumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct Vertex {
    float x, y, z, rhw;
    DWORD color;
};

void drawFrame(IDirect3DDevice9* dev, SIZE size, double t)
{
    // Slowly cycling background, so a frozen frame is obvious.
    auto channel = [&](double phase) { return static_cast<int>(64 + 48 * std::sin(t * 0.8 + phase)); };
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(channel(0), channel(2.1), channel(4.2)), 1.0f, 0);
    if (FAILED(dev->BeginScene())) return;

    const float cx = size.cx * 0.5f, cy = size.cy * 0.5f;
    const float r = 0.35f * static_cast<float>(size.cx < size.cy ? size.cx : size.cy);
    Vertex tri[3];
    const DWORD colors[3] = {D3DCOLOR_XRGB(255, 80, 60), D3DCOLOR_XRGB(60, 220, 90), D3DCOLOR_XRGB(70, 120, 255)};
    for (int i = 0; i < 3; ++i) {
        const double a = t * 1.5 + i * 2.0943951;
        tri[i] = {cx + r * static_cast<float>(std::cos(a)), cy + r * static_cast<float>(std::sin(a)), 0.5f, 1.0f,
                  colors[i]};
    }
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(Vertex));
    dev->EndScene();
}

const char* hrName(HRESULT hr)
{
    switch (hr) {
    case D3D_OK: return "D3D_OK";
    case D3DERR_DEVICELOST: return "D3DERR_DEVICELOST";
    case D3DERR_DEVICENOTRESET: return "D3DERR_DEVICENOTRESET";
    case D3DERR_INVALIDCALL: return "D3DERR_INVALIDCALL";
    case D3DERR_NOTAVAILABLE: return "D3DERR_NOTAVAILABLE";
    case D3DERR_DRIVERINTERNALERROR: return "D3DERR_DRIVERINTERNALERROR";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    case D3DERR_OUTOFVIDEOMEMORY: return "D3DERR_OUTOFVIDEOMEMORY";
    }
    return "?";
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    HWND owner = nullptr;
    bool child = true, vsync = false;
    const wchar_t* d3d9Path = L"d3d9.dll";
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--hwnd") && i + 1 < argc) owner = reinterpret_cast<HWND>(std::wcstoull(argv[++i], nullptr, 16));
        else if (!wcscmp(argv[i], L"--mode") && i + 1 < argc) child = wcscmp(argv[++i], L"direct") != 0;
        else if (!wcscmp(argv[i], L"--d3d9") && i + 1 < argc) d3d9Path = argv[++i];
        else if (!wcscmp(argv[i], L"--vsync")) vsync = true;
    }
    if (!owner || !IsWindow(owner)) {
        say("no valid --hwnd given");
        return 2;
    }
    DWORD ownerPid = 0;
    GetWindowThreadProcessId(owner, &ownerPid);
    say("owner window %p belongs to pid %lu (this is pid %lu); mode %s", static_cast<void*>(owner), ownerPid,
        GetCurrentProcessId(), child ? "child" : "direct");

    HMODULE lib = LoadLibraryW(d3d9Path);
    if (!lib) {
        say("can't load %ls (error %lu)", d3d9Path, GetLastError());
        return 3;
    }
    using CreateFn = IDirect3D9*(WINAPI*)(UINT);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(lib, "Direct3DCreate9"));
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!d3d) {
        say("Direct3DCreate9 failed");
        return 3;
    }
    IUnknown* interop = nullptr;
    const bool isDxvk = SUCCEEDED(d3d->QueryInterface(kDxvkInteropIid, reinterpret_cast<void**>(&interop)));
    if (interop) interop->Release();
    D3DADAPTER_IDENTIFIER9 id{};
    d3d->GetAdapterIdentifier(0, 0, &id);
    say("D3D9 from %ls: %s, adapter \"%s\"", d3d9Path, isDxvk ? "DXVK" : "not DXVK (native?)", id.Description);

    SIZE size = clientSize(owner);
    HWND target = owner;
    if (child) {
        target = createChild(owner, size.cx, size.cy);
        if (!target) {
            say("cross-process CreateWindowEx(WS_CHILD) failed: error %lu", GetLastError());
            return 4;
        }
        say("child window %p created inside the owner (%ldx%ld)", static_cast<void*>(target), size.cx, size.cy);
    }

    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.BackBufferWidth = static_cast<UINT>(size.cx);
    pp.BackBufferHeight = static_cast<UINT>(size.cy);
    pp.hDeviceWindow = target;
    pp.PresentationInterval = vsync ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;

    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, target,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &dev);
    if (FAILED(hr)) {
        say("CreateDevice on the %s window failed: 0x%08lX %s", child ? "child" : "owner's",
            static_cast<unsigned long>(hr), hrName(hr));
        return 5;
    }
    say("CreateDevice OK (%ux%u, %s)", pp.BackBufferWidth, pp.BackBufferHeight, vsync ? "vsync" : "no vsync");

    const double start = nowMs();
    double last = start, secondStart = start, worst = 0, ownerWorst = 0;
    unsigned frames = 0, totalFrames = 0, resets = 0, presentFailures = 0, slowFrames = 0;
    double overallWorst = 0;
    int exitCode = 0;

    while (IsWindow(owner) && IsWindow(target)) {
        pumpMessages();

        const SIZE now = clientSize(owner);
        if ((now.cx != size.cx || now.cy != size.cy) && now.cx > 0 && now.cy > 0) {
            size = now;
            if (child) MoveWindow(target, 0, 0, size.cx, size.cy, FALSE);
            pp.BackBufferWidth = static_cast<UINT>(size.cx);
            pp.BackBufferHeight = static_cast<UINT>(size.cy);
            hr = dev->Reset(&pp);
            ++resets;
            say("owner resized to %ldx%ld: Reset 0x%08lX %s", size.cx, size.cy, static_cast<unsigned long>(hr), hrName(hr));
        }

        const double t0 = nowMs();
        drawFrame(dev, size, (t0 - start) / 1000.0);
        hr = dev->Present(nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr)) {
            if (presentFailures++ < 5)
                say("Present failed: 0x%08lX %s", static_cast<unsigned long>(hr), hrName(hr));
            if (hr == D3DERR_DEVICELOST) Sleep(50);
        }

        const double t = nowMs();
        const double frameMs = t - last;
        last = t;
        ++frames;
        ++totalFrames;
        if (frameMs > worst) worst = frameMs;
        if (frameMs > overallWorst) overallWorst = frameMs;
        if (frameMs > 100) ++slowFrames;

        if (t - secondStart >= 1000) {
            // Does the owner's UI thread answer? (It doesn't block us: timeout 1 ms.)
            const double s0 = nowMs();
            DWORD_PTR result = 0;
            const bool answered = SendMessageTimeoutW(owner, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 1, &result) != 0;
            const double sendMs = nowMs() - s0;
            if (sendMs > ownerWorst) ownerWorst = sendMs;
            say("%5.1f s: %4u fps, worst frame %6.1f ms, owner %s", (t - start) / 1000.0,
                static_cast<unsigned>(frames * 1000.0 / (t - secondStart) + 0.5), worst,
                answered ? "answering" : "busy (no answer within 1 ms)");
            frames = 0;
            worst = 0;
            secondStart = t;
        }
    }

    const double seconds = (nowMs() - start) / 1000.0;
    say("owner window gone after %.1f s: %u frames (%.0f fps average), worst frame %.1f ms, %u frames over 100 ms, "
        "%u Resets, %u Present failures",
        seconds, totalFrames, totalFrames / seconds, overallWorst, slowFrames, resets, presentFailures);
    if (presentFailures) exitCode = 6;

    dev->Release();
    d3d->Release();
    if (child && IsWindow(target)) DestroyWindow(target);
    return exitCode;
}
