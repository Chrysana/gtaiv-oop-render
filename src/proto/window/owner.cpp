// WinTestOwner (x86): the game-side half of the cross-process window
// prototype. It stands in for GTAIV.exe: a 32-bit process with a top-level
// window and a message loop that never paints (the renderer covers it). It
// starts WinTestRender (x64) with its window handle, then runs a short script:
//
//   at 2 s       hit test: which window does the mouse land on at the centre?
//   --resize-at  resize the window (the renderer must follow with Reset)
//   --stall-at   block the UI thread for --stall-ms (like a loading hitch),
//                to see whether that freezes the renderer
//   --seconds    close the window; the renderer must notice and exit
//
// --interactive skips the script and runs until you close the window, so you
// can click, type and resize by hand; it then reports what input arrived.
//
// usage: WinTestOwner --host <WinTestRender.exe> [--mode child|direct] [--d3d9 <dll>]
//        [--vsync] [--seconds 10] [--resize-at 3] [--stall-at 6] [--stall-ms 1500] [--interactive]

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

namespace {

struct Options {
    std::wstring host, mode = L"child", d3d9;
    bool vsync = false, interactive = false;
    double seconds = 10, resizeAt = 3, stallAt = 6, stallMs = 1500;
} g_opt;

struct Counts {
    unsigned keys = 0, clicks = 0, moves = 0, activations = 0;
} g_counts;

DWORD g_start = 0;
bool g_hitTested = false, g_resized = false, g_stalled = false;
DWORD g_hostPid = 0;

void say(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    std::printf("[owner]  ");
    std::vprintf(format, args);
    std::printf("\n");
    std::fflush(stdout);
    va_end(args);
}

double elapsed() { return (GetTickCount() - g_start) / 1000.0; }

const char* describeWindowAt(HWND owner, POINT screen)
{
    HWND hit = WindowFromPoint(screen);
    if (hit == owner) return "the owner's window (input reaches the game)";
    DWORD pid = 0;
    GetWindowThreadProcessId(hit, &pid);
    if (pid == g_hostPid) return "the renderer's child window (input would NOT reach the game)";
    return "some other window (the test window is covered; result unknown)";
}

void script(HWND hwnd)
{
    const double t = elapsed();
    if (!g_hitTested && t >= 2) {
        g_hitTested = true;
        RECT rc;
        GetClientRect(hwnd, &rc);
        POINT centre{(rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2};
        ClientToScreen(hwnd, &centre);
        say("%.1f s: hit test at the window centre lands on %s", t, describeWindowAt(hwnd, centre));
        say("%.1f s: foreground window is %s", t, GetForegroundWindow() == hwnd ? "the owner" : "something else");
    }
    if (g_opt.interactive) return;
    if (!g_resized && g_opt.resizeAt > 0 && t >= g_opt.resizeAt) {
        g_resized = true;
        RECT rc{0, 0, 1280, 720};
        AdjustWindowRectEx(&rc, static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE)), FALSE,
                           static_cast<DWORD>(GetWindowLongW(hwnd, GWL_EXSTYLE)));
        SetWindowPos(hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
        say("%.1f s: resized to 1280x720", t);
    }
    if (!g_stalled && g_opt.stallAt > 0 && t >= g_opt.stallAt) {
        g_stalled = true;
        say("%.1f s: stalling the UI thread for %.0f ms", t, g_opt.stallMs);
        Sleep(static_cast<DWORD>(g_opt.stallMs));
        say("%.1f s: stall over", elapsed());
    }
    if (g_opt.seconds > 0 && t >= g_opt.seconds) {
        say("%.1f s: closing the window", t);
        DestroyWindow(hwnd);
    }
}

LRESULT CALLBACK ownerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND: return 1;  // like a game: never paint, the renderer covers the client area
    case WM_PAINT: ValidateRect(hwnd, nullptr); return 0;
    case WM_TIMER: script(hwnd); return 0;
    case WM_KEYDOWN:
        ++g_counts.keys;
        if (wp == VK_ESCAPE) DestroyWindow(hwnd);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: ++g_counts.clicks; return 0;
    case WM_MOUSEMOVE: ++g_counts.moves; return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) ++g_counts.activations;
        break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

std::wstring quote(const std::wstring& s) { return L"\"" + s + L"\""; }

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    for (int i = 1; i < argc; ++i) {
        auto next = [&] { return i + 1 < argc ? argv[++i] : L""; };
        if (!wcscmp(argv[i], L"--host")) g_opt.host = next();
        else if (!wcscmp(argv[i], L"--mode")) g_opt.mode = next();
        else if (!wcscmp(argv[i], L"--d3d9")) g_opt.d3d9 = next();
        else if (!wcscmp(argv[i], L"--vsync")) g_opt.vsync = true;
        else if (!wcscmp(argv[i], L"--interactive")) g_opt.interactive = true;
        else if (!wcscmp(argv[i], L"--seconds")) g_opt.seconds = _wtof(next());
        else if (!wcscmp(argv[i], L"--resize-at")) g_opt.resizeAt = _wtof(next());
        else if (!wcscmp(argv[i], L"--stall-at")) g_opt.stallAt = _wtof(next());
        else if (!wcscmp(argv[i], L"--stall-ms")) g_opt.stallMs = _wtof(next());
    }
    if (g_opt.host.empty()) {
        std::printf("usage: WinTestOwner --host <WinTestRender.exe> [--mode child|direct] [--d3d9 <dll>] [--vsync]\n"
                    "       [--seconds 10] [--resize-at 3] [--stall-at 6] [--stall-ms 1500] [--interactive]\n");
        return 2;
    }
    if (g_opt.interactive) g_opt.seconds = 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = ownerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WinTestOwner";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    const DWORD style = WS_OVERLAPPEDWINDOW;
    // Scripted runs stay on top so the hit test isn't spoiled by other windows.
    const DWORD exStyle = g_opt.interactive ? 0 : WS_EX_TOPMOST;
    RECT rc{0, 0, 960, 540};
    AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    std::wstring title = L"WinTestOwner (x86) - renderer: " + g_opt.mode + L" mode";
    HWND hwnd = CreateWindowExW(exStyle, wc.lpszClassName, title.c_str(), style, 100, 100, rc.right - rc.left,
                                rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        say("CreateWindowEx failed: %lu", GetLastError());
        return 3;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    say("window %p (pid %lu, %s)", static_cast<void*>(hwnd), GetCurrentProcessId(),
        sizeof(void*) == 4 ? "32-bit" : "64-bit");

    // Start the renderer, sharing our console/stdout so both logs interleave.
    wchar_t hwndText[32];
    swprintf_s(hwndText, L"%llx", static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(hwnd)));
    std::wstring cmd = quote(g_opt.host) + L" --hwnd " + hwndText + L" --mode " + g_opt.mode;
    if (!g_opt.d3d9.empty()) cmd += L" --d3d9 " + quote(g_opt.d3d9);
    if (g_opt.vsync) cmd += L" --vsync";

    // DXVK writes its log to the current folder unless told otherwise; keep it
    // next to the renderer instead of wherever the test was started from.
    if (!GetEnvironmentVariableW(L"DXVK_LOG_PATH", nullptr, 0)) {
        const std::wstring dir = g_opt.host.substr(0, g_opt.host.find_last_of(L"\\/") + 1);
        if (!dir.empty()) SetEnvironmentVariableW(L"DXVK_LOG_PATH", dir.c_str());
    }

    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
    SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(err, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = err;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        say("can't start %ls: error %lu", g_opt.host.c_str(), GetLastError());
        DestroyWindow(hwnd);
        return 4;
    }
    g_hostPid = pi.dwProcessId;
    say("started the renderer, pid %lu", g_hostPid);

    g_start = GetTickCount();
    SetTimer(hwnd, 1, 50, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    say("window closed at %.1f s; input received: %u key presses, %u clicks, %u mouse moves, %u activations",
        elapsed(), g_counts.keys, g_counts.clicks, g_counts.moves, g_counts.activations);
    DWORD code = STILL_ACTIVE;
    if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_TIMEOUT) {
        say("the renderer didn't exit within 5 s of the window closing; terminating it");
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    GetExitCodeProcess(pi.hProcess, &code);
    say("renderer exit code %lu", code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
