// replay: plays a capture made by the proxy (D3D9Proxy.ini Capture=, loopback
// mode) on a D3D9 device in this process. The x64 build shows that the
// command stream carries everything needed to render from another process;
// RenderHost.exe does the same live (replayer.cpp is shared). The x86 build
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

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "replayer.h"

namespace {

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
    bool hidden = false;
    std::map<unsigned long long, std::wstring> dumps;
    for (int i = 2; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--d3d9") && i + 1 < argc) d3d9Path = argv[++i];
        else if (!wcscmp(argv[i], L"--frames") && i + 1 < argc) maxFrames = _wtoi64(argv[++i]);
        else if (!wcscmp(argv[i], L"--dump") && i + 2 < argc) {
            const unsigned long long frame = _wtoi64(argv[++i]);
            dumps[frame] = argv[++i];
        } else if (!wcscmp(argv[i], L"--hidden")) hidden = true;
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
    if (!replay::checkHeader(header)) return 255;

    // The D3D9 implementation and a window.
    HMODULE d3d9 = LoadLibraryW(d3d9Path.c_str());
    using CreateFn = IDirect3D9*(WINAPI*)(UINT);
    auto create = d3d9 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!d3d) {
        std::fwprintf(stderr, L"can't load Direct3DCreate9 from %ls\n", d3d9Path.c_str());
        return 255;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"replay";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    HWND window = CreateWindowW(L"replay", L"D3D9 capture replay", WS_OVERLAPPEDWINDOW, 100, 100, 640, 480, nullptr,
                                nullptr, wc.hInstance, nullptr);
    replay::setup(d3d, window, hidden);

    // Replay.
    const uint8_t* p = base + header.headerBytes;
    const uint8_t* end = base + size.QuadPart;
    unsigned long long records = 0, frames = 0;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceCounter(&t0);
    while (end - p >= static_cast<ptrdiff_t>(proxy::lb::kHeaderBytes)) {
        proxy::lb::Op op;
        uint32_t total;
        if (!replay::peek(p, &op, &total) || total > static_cast<size_t>(end - p)) {
            std::printf("malformed record at offset %lld; stopping\n", static_cast<long long>(p - base));
            if (total >= proxy::lb::kHeaderBytes) ++replay::g_err.malformed;
            break;
        }
        if (replay::isPresent(op)) {
            auto dump = dumps.find(frames + 1);
            if (dump != dumps.end()) {
                IDirect3DDevice9* dev = replay::currentDevice();
                const bool ok = dev && replay::dumpBackBuffer(dev, dump->second);
                std::wprintf(L"frame %llu: %ls %ls\n", frames + 1, ok ? L"saved" : L"couldn't save",
                             dump->second.c_str());
            }
        }
        replay::execute(p, total);
        ++records;
        replay::countRecord(op);
        p += total;
        if (replay::isPresent(op)) {
            ++frames;
            pump();
            if (maxFrames && frames >= maxFrames) break;
        }
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    const double seconds = static_cast<double>(t1.QuadPart - t0.QuadPart) / freq.QuadPart;

    const unsigned long long errors =
        replay::finish(records, frames, seconds, static_cast<double>(p - base) / 1048576.0);
    d3d->Release();
    DestroyWindow(window);
    UnmapViewOfFile(base);
    CloseHandle(mapping);
    CloseHandle(file);
    return errors > 255 ? 255 : static_cast<int>(errors);
}
