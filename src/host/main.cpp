// RenderHost: the 64-bit process that owns DXVK and the GPU driver
// (milestone 3). Started by the proxy in the game (host.h), it reads the
// game's command stream from a shared-memory ring (ring.h) and replays it
// with the replayer's core (replayer.cpp) through x64 DXVK.
//
// First step, the live mirror: the game still renders itself; the host
// renders the same frames in its own window (hidden unless --show). Records
// that ask for a reply (protocol.h, kFlagReply) get one on the reply ring:
// the host's result, its output and when it finished.
//
//   RenderHost.exe --game <pid> [options]
//     --d3d9 <dll>          the D3D9 to use (default: d3d9.dll next to this exe)
//     --log <file>          where to write the log (default: RenderHost.log next to this exe)
//     --show                show the mirror window
//     --present             present into the game's window (Host=present, step 3a)
//     --dump <frame> <bmp>  save the back buffer just before that present
//                           (1-based, relative paths next to this exe); may be given several times
//     --quit-after <n>      stop after n presents, as if the host had died (tests the game's fallback)
//     --hang-at-start       never say it's ready, as if it hung starting (tests the proxy's start limit)
//     --fail-after <n> <how>  after n presents, fail as it might mid-game (tests milestone 5b): hang
//                           (stop reading and replying), crash (an access violation) or device-lost
//                           (as if its GPU device was lost)
//     --exit-grace <s>      once the game is gone, how long the host may take to stop
//                           before it ends itself (milestone 5c; default 10, 1-120)
//
//   RenderHost.exe --message <text>   only shows the proxy's message that the
//                           host stopped mid-game (milestone 5b), then exits
//
// It exits when the game closes the stream or exits. The exit code is the
// replayer's error count (at most 255). Milestone 5b: if its GPU device is
// lost it exits at once with ring::kHostExitDeviceLost, and if it crashes it
// logs where, writes RenderHost.dmp next to its log and exits with the
// exception's code, so the proxy can tell the player which it was.
// Milestone 5c: if it's still there --exit-grace after the game has gone
// (stuck), it ends itself with ring::kHostExitGameGone (watchGame).

#include <windows.h>
#include <d3d9.h>
#include <dbghelp.h>
#include <io.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "replayer.h"
#include "ring.h"

static_assert(sizeof(void*) == 8, "RenderHost must be built for x64 (use the x64 preset)");

namespace {

using proxy::lb::Op;
namespace ring = proxy::ring;

std::wstring exeDir()
{
    wchar_t path[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, path, _countof(path));
    std::wstring dir = path;
    return dir.substr(0, dir.find_last_of(L'\\') + 1);
}

std::wstring besideExe(const std::wstring& p)
{
    return p.size() >= 2 && (p[1] == L':' || p[0] == L'\\') ? p : exeDir() + p;
}

void log(const char* format, ...)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::printf("%02u:%02u:%02u.%03u  ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

// Milestone 5c: the host never outlives the game. The main loop sees the game
// exit and stops, its summary in the log; this thread is for when it can't
// (stuck in a D3D call, as on a GPU hang, or in its teardown). Once the game
// is gone the main loop has the grace time to finish; then this thread says
// where it was and ends the process (ring::kHostExitGameGone), so a stuck host
// never keeps the GPU and the game's window. Its line goes straight to the log
// file, not through the CRT's stdout, whose lock the stuck thread may hold.
// (A job object that kills the host when the game's last handle closes would
// kill it at every game exit too, before its summary.)
std::atomic<const char*> g_stage{"starting"};
std::atomic<unsigned long long> g_frames{0};
struct Watch {
    HANDLE game;
    DWORD graceMs;
};

DWORD WINAPI watchGame(void* p)
{
    const Watch w = *static_cast<Watch*>(p);
    WaitForSingleObject(w.game, INFINITE);
    Sleep(w.graceMs);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[320];
    const int n = snprintf(line, sizeof line,
                           "%02u:%02u:%02u.%03u  the game exited %.0f s ago and the host is still here (%s, frame "
                           "%llu): stuck; ending it (code %u)\n",
                           t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, w.graceMs / 1000.0, g_stage.load(),
                           g_frames.load(), ring::kHostExitGameGone);
    DWORD written = 0;
    const auto file = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stdout)));
    if (file != INVALID_HANDLE_VALUE && n > 0) WriteFile(file, line, static_cast<DWORD>(n), &written, nullptr);
    TerminateProcess(GetCurrentProcess(), ring::kHostExitGameGone);
    return 0;
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

void pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

double seconds(LONG64 ticks)
{
    static const double perSecond = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    return ticks / perSecond;
}

LONG64 now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// A crash, on any thread (DXVK's too): where, a small dump, and out with the
// exception's code at once (no Windows error report holding the process).
std::wstring g_dumpPath;
LONG WINAPI onCrash(EXCEPTION_POINTERS* e)
{
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    const auto at = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(at), &module))
        GetModuleFileNameW(module, path, _countof(path));
    const wchar_t* name = wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path;
    log("crashed: exception 0x%08lX at %ls+0x%llX (thread %lu); writing %ls", code, name,
        static_cast<unsigned long long>(at - reinterpret_cast<uintptr_t>(module)), GetCurrentThreadId(),
        g_dumpPath.c_str());
    HANDLE f = CreateFileW(g_dumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
        const auto type =
            static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
        if (!MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, &info, nullptr, nullptr))
            log("couldn't write the dump (error %lu)", GetLastError());
        CloseHandle(f);
    }
    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_EXECUTE_HANDLER;
}

// The host's device is windowed (a fullscreen request becomes a borderless
// window), so it never loses its device to focus or alt-tab: a Present that
// says it's lost means the GPU's device is (a driver reset, or DXVK's
// VK_ERROR_DEVICE_LOST). D3DERR_DEVICELOST counts only if TestCooperativeLevel
// agrees (D3DERR_DEVICENOTRESET would be a failed Reset, not the GPU).
bool deviceLost(HRESULT presented, HRESULT* cooperative)
{
    if (presented == D3DERR_DEVICEHUNG || presented == D3DERR_DEVICEREMOVED) return true;
    if (presented != D3DERR_DEVICELOST) return false;
    IDirect3DDevice9* dev = replay::currentDevice();
    *cooperative = dev ? dev->TestCooperativeLevel() : D3DERR_DEVICELOST;
    return *cooperative == D3DERR_DEVICELOST;
}

// Out at once with kHostExitDeviceLost: DXVK's teardown on a lost device can
// hang, and the game only needs to hear it's over (the proxy sees the exit
// code). The window is let go with the process.
[[noreturn]] void exitDeviceLost(ring::Header* rh)
{
    log("exiting (code %u) without releasing the device", ring::kHostExitDeviceLost);
    rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone), std::memory_order_release);
    TerminateProcess(GetCurrentProcess(), ring::kHostExitDeviceLost);
    for (;;) Sleep(INFINITE);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // Milestone 5b: the proxy's message that the host stopped mid-game, shown
    // apart from the game so the game can end under it (host.cpp,
    // showMessageApart). The text is the rest of the command line as it is
    // (its paths end in '\', which argv parsing would take as an escape).
    // Before the log is opened: the one there is the host's that stopped.
    if (argc >= 2 && !wcscmp(argv[1], L"--message")) {
        const wchar_t* text = wcsstr(GetCommandLineW(), L" --message ");
        MessageBoxW(nullptr, text ? text + wcslen(L" --message ") : L"", L"GTA IV: the renderer stopped",
                    MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
        return 0;
    }
    DWORD game = 0;
    std::wstring d3d9Path = L"d3d9.dll", logPath = L"RenderHost.log";
    bool show = false, present = false, hangAtStart = false;
    unsigned long long quitAfter = 0, failAfter = 0;
    DWORD exitGraceMs = 10000;
    std::wstring failHow;
    std::map<unsigned long long, std::wstring> dumps;
    std::wstring bad;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--game") && i + 1 < argc) game = static_cast<DWORD>(_wtoi64(argv[++i]));
        else if (!wcscmp(argv[i], L"--d3d9") && i + 1 < argc) d3d9Path = argv[++i];
        else if (!wcscmp(argv[i], L"--log") && i + 1 < argc) logPath = argv[++i];
        else if (!wcscmp(argv[i], L"--show")) show = true;
        else if (!wcscmp(argv[i], L"--present")) present = true;
        else if (!wcscmp(argv[i], L"--quit-after") && i + 1 < argc) quitAfter = _wtoi64(argv[++i]);
        else if (!wcscmp(argv[i], L"--hang-at-start")) hangAtStart = true;
        else if (!wcscmp(argv[i], L"--exit-grace") && i + 1 < argc)
            exitGraceMs = static_cast<DWORD>(std::clamp(_wtoi(argv[++i]), 1, 120)) * 1000;
        else if (!wcscmp(argv[i], L"--fail-after") && i + 2 < argc) {
            failAfter = _wtoi64(argv[++i]);
            failHow = argv[++i];
            if (failHow != L"hang" && failHow != L"crash" && failHow != L"device-lost") bad = L"--fail-after ... " + failHow;
        } else if (!wcscmp(argv[i], L"--dump") && i + 2 < argc) {
            const unsigned long long frame = _wtoi64(argv[++i]);
            dumps[frame] = besideExe(argv[++i]);
        } else bad = argv[i];
    }
    FILE* f = nullptr;
    if (_wfreopen_s(&f, besideExe(logPath).c_str(), L"w", stdout) != 0) return 255;
    g_dumpPath = besideExe(logPath);
    if (g_dumpPath.size() > 4 && !_wcsicmp(g_dumpPath.c_str() + g_dumpPath.size() - 4, L".log")) g_dumpPath.resize(g_dumpPath.size() - 4);
    g_dumpPath += L".dmp";
    SetUnhandledExceptionFilter(onCrash);
    log("RenderHost (x64): game process %lu%s", game, present ? ", presenting into the game's window" : " (mirror)");
    if (!bad.empty()) log("unknown option %ls (ignored)", bad.c_str());

    // The game and its rings: the stream in, the replies out.
    auto openRing = [game](const wchar_t* what, HANDLE* mapping) -> ring::Header* {
        *mapping = game ? OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ring::name(game, what).c_str()) : nullptr;
        return *mapping ? static_cast<ring::Header*>(MapViewOfFile(*mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0)) : nullptr;
    };
    HANDLE gameProcess = game ? OpenProcess(SYNCHRONIZE, FALSE, game) : nullptr;
    static Watch watch;
    watch = {gameProcess, exitGraceMs};
    if (gameProcess) {
        if (HANDLE t = CreateThread(nullptr, 64 * 1024, watchGame, &watch, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
            CloseHandle(t);
        else
            log("can't start the thread that watches the game (error %lu)", GetLastError());
    }
    HANDLE mapping = nullptr, replyMapping = nullptr;
    ring::Header* rh = openRing(L"ring", &mapping);
    ring::Header* replies = openRing(L"reply", &replyMapping);
    HANDLE dataEvent = OpenEventW(SYNCHRONIZE, FALSE, ring::name(game, L"data").c_str());
    HANDLE spaceEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, ring::name(game, L"space").c_str());
    HANDLE replyDataEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, ring::name(game, L"reply-data").c_str());
    HANDLE replySpaceEvent = OpenEventW(SYNCHRONIZE, FALSE, ring::name(game, L"reply-space").c_str());
    if (!gameProcess || !rh || !dataEvent || !spaceEvent || !replies || !replyDataEvent || !replySpaceEvent) {
        log("can't open the game's rings (error %lu); exiting", GetLastError());
        if (rh) rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone));
        return 255;
    }
    // Refused before Ready, so the game can still load its own D3D9 (milestone 5a).
    if (!ring::valid(rh) || !ring::valid(replies)) {
        log("the rings are from another version of the proxy; exiting");
        rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone));
        return 255;
    }
    if (rh->streamVersion != proxy::lb::kCaptureVersion || rh->opHash != proxy::lb::opTableHash()) {
        log("the proxy is from another build (stream version %u, op table %08X; this host: %u, %08X); exiting",
            rh->streamVersion, rh->opHash, proxy::lb::kCaptureVersion, proxy::lb::opTableHash());
        rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone));
        return 255;
    }
    if (hangAtStart) {
        log("--hang-at-start: not saying it's ready");
        for (;;) Sleep(1000);
    }

    // A reply for the record just executed (protocol.h). If the game stops
    // taking them in for 10 s, the host stops replying (the game notices the gap).
    uint32_t replySeq = 0;
    unsigned long long repliesSent = 0, reportReplies = 0;
    bool replying = true;
    auto reply = [&](Op op) {
        ++replySeq;
        if (!replying) return;
        const replay::Outcome& o = replay::lastOutcome();
        uint8_t msg[sizeof(proxy::lb::Reply) + proxy::lb::kMaxReplyData] = {};
        const proxy::lb::Reply head{replySeq,
                                    static_cast<uint16_t>(op),
                                    static_cast<uint16_t>(o.ran ? proxy::lb::ReplyStatus::Ran
                                                                : proxy::lb::ReplyStatus::NotRun),
                                    static_cast<uint32_t>(o.hr),
                                    o.dataBytes,
                                    static_cast<uint64_t>(now())};
        std::memcpy(msg, &head, sizeof head);
        std::memcpy(msg + sizeof head, o.data, o.dataBytes);
        const size_t n = sizeof head + ((o.dataBytes + 3) & ~3u);
        const ULONGLONG limit = GetTickCount64() + 10000;
        while (ring::room(replies) < n) {
            if (GetTickCount64() > limit || WaitForSingleObject(gameProcess, 0) == WAIT_OBJECT_0) {
                log("the game took in no replies for 10 s; not replying any more");
                replying = false;
                return;
            }
            WaitForSingleObject(replySpaceEvent, 50);
        }
        ring::put(replies, msg, n);
        SetEvent(replyDataEvent);
        ++repliesSent;
        ++reportReplies;
    };

    // DXVK's settings: the game's DXVK profile doesn't reach this exe (DXVK
    // picks profiles by exe name), so dxvk.conf next to it carries it over.
    // An explicit DXVK_CONFIG_FILE wins.
    wchar_t confEnv[MAX_PATH * 2] = L"";
    if (GetEnvironmentVariableW(L"DXVK_CONFIG_FILE", confEnv, _countof(confEnv))) {
        log("DXVK config: %ls (DXVK_CONFIG_FILE)", confEnv);
    } else {
        const std::wstring conf = exeDir() + L"dxvk.conf";
        if (GetFileAttributesW(conf.c_str()) != INVALID_FILE_ATTRIBUTES) {
            SetEnvironmentVariableW(L"DXVK_CONFIG_FILE", conf.c_str());
            log("DXVK config: %ls", conf.c_str());
        } else {
            log("DXVK config: none (no dxvk.conf next to the host): DXVK runs without the game's profile");
        }
    }

    // D3D9 (x64 DXVK) and a window.
    d3d9Path = besideExe(d3d9Path);
    HMODULE d3d9 = LoadLibraryW(d3d9Path.c_str());
    using CreateFn = IDirect3D9*(WINAPI*)(UINT);
    auto create = d3d9 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!d3d) {
        log("can't load Direct3DCreate9 from %ls (error %lu); exiting", d3d9Path.c_str(), GetLastError());
        rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone));
        return 255;
    }
    log("D3D9: %ls", d3d9Path.c_str());
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RenderHost";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE, L"RenderHost", L"GTA IV render host (mirror)", WS_OVERLAPPEDWINDOW,
                                  100, 100, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    replay::setup(d3d, window, !show || present, present);
    replay::limitRate(present);  // the game's fullscreen refresh rate, without exclusive mode
    rh->reader.store(static_cast<uint32_t>(ring::Reader::Ready), std::memory_order_release);
    g_stage = "replaying";

    // Read and replay.
    std::vector<uint8_t> buf;  // bytes read and not yet replayed: [start, buf.size())
    size_t start = 0;
    bool headerSeen = false, ok = true;
    unsigned long long records = 0, frames = 0, bytesIn = 0;
    unsigned long long reportFrames = 0, reportBytes = 0;
    double busy = 0, reportBusy = 0;
    const LONG64 t0 = now();
    LONG64 lastReport = t0;
    const char* why = "the game closed the stream";
    for (;;) {
        // Everything the game has written so far.
        if (const size_t n = static_cast<size_t>(ring::available(rh))) {
            if (start) {
                buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(start));
                start = 0;
            }
            const size_t old = buf.size();
            buf.resize(old + n);
            ring::take(rh, buf.data() + old, n);
            SetEvent(spaceEvent);
            bytesIn += n;
            reportBytes += n;
        }

        // Replay every complete record.
        const LONG64 b0 = now();
        const double waited0 = replay::rateWaitSeconds();
        if (!headerSeen && buf.size() - start >= sizeof(proxy::lb::CaptureHeader)) {
            proxy::lb::CaptureHeader h{};
            std::memcpy(&h, buf.data() + start, sizeof h);
            if (!replay::checkHeader(h)) {
                why = "the stream's header doesn't match this build";
                ok = false;
                break;
            }
            headerSeen = true;
            start += h.headerBytes;
        }
        while (headerSeen && buf.size() - start >= proxy::lb::kHeaderBytes) {
            const uint8_t* p = buf.data() + start;
            Op op;
            uint32_t total;
            if (!replay::peek(p, &op, &total)) {
                why = "a malformed record";
                ok = false;
                break;
            }
            if (buf.size() - start < total) break;  // the rest hasn't arrived yet
            if (replay::isPresent(op)) {
                auto dump = dumps.find(frames + 1);
                if (dump != dumps.end()) {
                    IDirect3DDevice9* dev = replay::currentDevice();
                    const bool saved = dev && replay::dumpBackBuffer(dev, dump->second);
                    log("frame %llu: %s %ls", frames + 1, saved ? "saved" : "couldn't save", dump->second.c_str());
                }
            }
            replay::execute(p, total);
            if (replay::wantsReply(p)) reply(op);
            replay::countRecord(op);
            ++records;
            start += total;
            if (replay::isPresent(op)) {
                ++frames;
                g_frames.store(frames, std::memory_order_relaxed);
                ++reportFrames;
                HRESULT cooperative = D3D_OK;
                if (deviceLost(replay::lastOutcome().hr, &cooperative)) {
                    log("frame %llu: the GPU device was lost: Present said 0x%08lX, TestCooperativeLevel 0x%08lX",
                        frames, static_cast<unsigned long>(replay::lastOutcome().hr),
                        static_cast<unsigned long>(cooperative));
                    exitDeviceLost(rh);
                }
                pump();
                if (quitAfter && frames >= quitAfter) {
                    why = "--quit-after";
                    ok = false;
                    break;
                }
                if (failAfter && frames >= failAfter) {
                    if (failHow == L"hang") {
                        log("frame %llu: --fail-after: hanging (reading and replying no more)", frames);
                        for (;;) Sleep(1000);
                    } else if (failHow == L"crash") {
                        log("frame %llu: --fail-after: crashing", frames);
                        volatile int* nowhere = nullptr;
                        *nowhere = 1;
                    } else {
                        log("frame %llu: --fail-after: acting as if the GPU device was lost", frames);
                        exitDeviceLost(rh);
                    }
                }
            }
        }
        const double spent = seconds(now() - b0) - (replay::rateWaitSeconds() - waited0);  // not the frame-rate waits
        busy += spent;
        reportBusy += spent;
        if (!ok) break;

        // Every 10 s: what came through.
        const LONG64 t = now();
        if (seconds(t - lastReport) >= 10.0) {
            const double s = seconds(t - lastReport);
            log("%.1f frames/s, %.1f MB/s in, %.1f replies/s, busy %.0f%% (replaying), %llu errors so far",
                reportFrames / s, reportBytes / 1048576.0 / s, reportReplies / s, 100.0 * reportBusy / s,
                replay::g_err.total());
            reportFrames = reportBytes = reportReplies = 0;
            reportBusy = 0;
            lastReport = t;
        }

        // Wait for more, unless the game is done.
        if (rh->read.load(std::memory_order_relaxed) == rh->written.load(std::memory_order_acquire)) {
            if (rh->writerClosed.load(std::memory_order_acquire)) break;
            if (WaitForSingleObject(gameProcess, 0) == WAIT_OBJECT_0) {
                why = "the game exited";
                break;
            }
            WaitForSingleObject(dataEvent, 50);
            pump();
        }
    }
    g_stage = "finishing: the summary and the devices' release";
    const double total = seconds(now() - t0);
    log("stopped: %s; %.1f s, busy %.1f s replaying, %llu replies sent", why, total, busy, repliesSent);

    // The devices go before the game hears the host is gone: with --present,
    // the game then presents into its window again, and the window must be
    // free of the host's swap chain by then.
    const unsigned long long errors = replay::finish(records, frames, total, bytesIn / 1048576.0);
    d3d->Release();
    rh->reader.store(static_cast<uint32_t>(ring::Reader::Gone), std::memory_order_release);
    SetEvent(spaceEvent);
    DestroyWindow(window);
    UnmapViewOfFile(rh);
    UnmapViewOfFile(replies);
    CloseHandle(mapping);
    CloseHandle(replyMapping);
    LocalFree(argv);
    return errors > 255 ? 255 : static_cast<int>(errors);
}
