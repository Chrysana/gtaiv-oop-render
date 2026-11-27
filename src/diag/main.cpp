// AddrSpaceDiag.asi — milestones 0 and 0b: measure who uses GTA IV's 32-bit
// address space.
//
// Loaded by the ASI loader (FusionFix's dinput8.dll / Ultimate ASI Loader).
// A background thread walks the whole user address space with VirtualQuery
// and writes:
//   AddrSpaceDiag.log  full reports: free space, fragmentation, owners
//   AddrSpaceDiag.csv  one summary row per snapshot, for graphing a session
// next to the .asi. The previous session's files are kept as *.prev.*.
//
// With Attribution=1 (the default), tracker.cpp hooks the ntdll allocation
// calls and records which module created each allocation, so private and
// mapped memory can be charged to the game, DXVK, the driver, and so on.
// The hooks only observe. They don't change any arguments or results.

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "modules.h"
#include "tracker.h"

static_assert(sizeof(void*) == 4, "AddrSpaceDiag runs inside GTAIV.exe: build it with the x86 preset");

namespace {

using modules::Category;
constexpr int kCategories = modules::kCategoryCount;
constexpr double kMB = 1024.0 * 1024.0;

struct Config {
    int intervalSec = 10;   // how often to take a snapshot
    int detailEvery = 6;    // full report every N snapshots (CSV gets every one)
    int topOwners = 40;     // rows in the owners table
    int topPrivate = 25;    // rows in the largest-private-allocations table
    bool attribution = true;
};

enum Kind { kImage = 0, kMapped = 1, kPrivate = 2, kKindCount = 3 };
const char* const kKindName[kKindCount] = {"image", "mapped", "private"};

// One allocation = every region sharing an AllocationBase.
struct Allocation {
    uintptr_t base = 0;
    uint64_t reserved = 0;  // reserved but not committed
    uint64_t committed = 0;
    Kind kind = kPrivate;
    std::wstring file;      // image or mapped file name, if any
    Category category = Category::Other;
    std::wstring owner;     // module that created it (or a <...> description)
    const char* method = "";
    uint64_t va() const { return reserved + committed; }
};

// Size classes used for both free blocks and private allocations.
constexpr int kBucketCount = 5;
constexpr uint64_t kBucketMin[kBucketCount] = {256 << 20, 64 << 20, 16 << 20, 1 << 20, 0};
const char* const kBucketName[kBucketCount] = {">=256MB", ">=64MB", ">=16MB", ">=1MB", "<1MB"};

int bucketOf(uint64_t size)
{
    for (int i = 0; i < kBucketCount; ++i)
        if (size >= kBucketMin[i]) return i;
    return kBucketCount - 1;
}

struct Snapshot {
    uint64_t freeTotal = 0, largestFree = 0;
    uint32_t freeCount[kBucketCount] = {};
    uint64_t kindReserved[kKindCount] = {}, kindCommitted[kKindCount] = {};
    uint32_t privCount[kBucketCount] = {};
    uint64_t privBytes[kBucketCount] = {};
    uint64_t catVa[kCategories][kKindCount] = {};
    uint64_t catCommitted[kCategories] = {};
    double tookMs = 0;  // how long the walk took (worker thread, not the game's)
    std::vector<Allocation> allocations;
    uint64_t used() const
    {
        uint64_t u = 0;
        for (int k = 0; k < kKindCount; ++k) u += kindReserved[k] + kindCommitted[k];
        return u;
    }
    uint64_t categoryTotal(Category c) const
    {
        const auto& v = catVa[static_cast<int>(c)];
        return v[0] + v[1] + v[2];
    }
};

HMODULE g_self = nullptr;
HANDLE g_stop = nullptr;
FILE* g_log = nullptr;
FILE* g_csv = nullptr;
Config g_cfg;
ULONGLONG g_startTick = 0;

double ticksToMs(LONG64 ticks)
{
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart / 1000.0;
    }();
    return ticks / perMs;
}

LONG64 qpcNow()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

std::string utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring baseName(const wchar_t* path)
{
    const wchar_t* slash = wcsrchr(path, L'\\');
    return slash ? slash + 1 : path;
}

std::wstring hexName(const wchar_t* prefix, uintptr_t v)
{
    wchar_t buf[64];
    swprintf_s(buf, L"%s0x%08zX>", prefix, static_cast<size_t>(v));
    return buf;
}

std::wstring fileFor(Kind kind, uintptr_t base)
{
    wchar_t buf[MAX_PATH * 2];
    if (kind == kImage && GetModuleFileNameW(reinterpret_cast<HMODULE>(base), buf, _countof(buf)))
        return baseName(buf);
    if (kind != kPrivate &&
        GetMappedFileNameW(GetCurrentProcess(), reinterpret_cast<void*>(base), buf, _countof(buf)))
        return baseName(buf);
    return {};
}

// Works out who an allocation is charged to.
void resolveOwner(Allocation& a)
{
    if (a.kind == kImage) {
        const modules::Info* m = modules::find(a.base);
        a.owner = a.file.empty() ? L"<unnamed image>" : a.file;
        if (m) {
            a.category = m->category;
            return;
        }
        // Not in the 32-bit module list: the WOW64 layer's 64-bit DLLs
        // (wow64cpu.dll and friends), or images mapped without the loader.
        wchar_t path[MAX_PATH * 2];
        const bool windows = GetMappedFileNameW(GetCurrentProcess(), reinterpret_cast<void*>(a.base), path,
                                                _countof(path)) &&
                             (wcsstr(path, L"\\Windows\\") || wcsstr(path, L"\\WINDOWS\\"));
        a.category = windows ? Category::System : Category::Other;
        return;
    }
    if (!tracker::installed()) {
        a.category = Category::Unrecorded;
        a.owner = a.kind == kPrivate ? L"<private>" : L"<anonymous section>";
        return;
    }
    const uint32_t e = tracker::entryFor(a.base);
    if (!(e & tracker::kValid)) {
        a.category = Category::Unrecorded;
        a.owner = L"<unrecorded>";
        return;
    }
    if (e & tracker::kBefore) {
        a.category = Category::BeforeHooks;
        a.owner = L"<before hooks>";
        return;
    }
    const tracker::Method method = tracker::methodOf(e);
    static const char* const kMethodName[] = {"none", "frame", "scan", "system"};
    a.method = kMethodName[method];
    if (method == tracker::kUnknown) {
        a.category = Category::ViaSystem;
        a.owner = L"<unknown caller>";
        return;
    }
    const modules::Info* m = modules::find(tracker::moduleOf(e));
    if (!m) {
        a.category = Category::Other;
        a.owner = hexName(L"<unloaded module ", tracker::moduleOf(e));
        return;
    }
    if (method == tracker::kViaSystem || m->category == Category::System) {
        a.category = Category::ViaSystem;
        a.owner = L"via " + m->name;
        return;
    }
    a.category = m->category;
    a.owner = m->name;
}

Snapshot takeSnapshot()
{
    Snapshot s;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t end = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    std::map<uintptr_t, size_t> index;  // AllocationBase -> s.allocations[i]
    while (addr < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi)) break;
        const uint64_t size = mbi.RegionSize;

        if (mbi.State == MEM_FREE) {
            s.freeTotal += size;
            s.largestFree = std::max(s.largestFree, size);
            ++s.freeCount[bucketOf(size)];
        } else {
            const auto base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            auto [it, inserted] = index.try_emplace(base, s.allocations.size());
            if (inserted) {
                Allocation a;
                a.base = base;
                a.kind = mbi.Type == MEM_IMAGE ? kImage : mbi.Type == MEM_MAPPED ? kMapped : kPrivate;
                a.file = fileFor(a.kind, base);
                s.allocations.push_back(std::move(a));
            }
            Allocation& a = s.allocations[it->second];
            (mbi.State == MEM_COMMIT ? a.committed : a.reserved) += size;
        }

        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= addr) break;  // wrapped past the top of the address space
        addr = next;
    }

    for (Allocation& a : s.allocations) {
        resolveOwner(a);
        s.kindReserved[a.kind] += a.reserved;
        s.kindCommitted[a.kind] += a.committed;
        s.catVa[static_cast<int>(a.category)][a.kind] += a.va();
        s.catCommitted[static_cast<int>(a.category)] += a.committed;
        if (a.kind == kPrivate) {
            const int b = bucketOf(a.va());
            ++s.privCount[b];
            s.privBytes[b] += a.va();
        }
    }
    return s;
}

void writeHeader(const char* attributionStatus)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, _countof(exe));
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    BOOL wow64 = FALSE;
    IsWow64Process(GetCurrentProcess(), &wow64);
    const auto top = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "AddrSpaceDiag (milestone 0b) — %04u-%02u-%02u %02u:%02u:%02u\n", t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond);
    fprintf(g_log, "process: %s\n", utf8(exe).c_str());
    fprintf(g_log, "WOW64: %s, highest user address 0x%08zX (%s)\n", wow64 ? "yes" : "no",
            static_cast<size_t>(top),
            top > 0x80000000u ? "Large Address Aware: ~4 GB usable" : "NOT Large Address Aware: 2 GB");
    fprintf(g_log, "attribution: %s\n", attributionStatus);
    fprintf(g_log, "interval %d s, full report every %d snapshots and on every new low of the largest free block\n\n",
            g_cfg.intervalSec, g_cfg.detailEvery);
    fflush(g_log);

    fprintf(g_csv, "elapsed_s,used_mb,free_mb,largest_free_mb,free_blocks_ge16mb,"
                   "image_mb,mapped_mb,private_mb,private_committed_mb,allocations,"
                   "game_mb,renderer_mb,driver_mb,mods_mb,other_mb,windows_code_mb,via_windows_mb,"
                   "unrecorded_mb,before_hooks_mb,movable_mb,snapshot_ms,hook_overhead_ms,hook_max_us\n");
    fflush(g_csv);
}

void writeCsv(const Snapshot& s, double elapsed)
{
    const uint32_t ge16 = s.freeCount[0] + s.freeCount[1] + s.freeCount[2];
    fprintf(g_csv, "%.0f,%.1f,%.1f,%.1f,%u,%.1f,%.1f,%.1f,%.1f,%zu", elapsed, s.used() / kMB, s.freeTotal / kMB,
            s.largestFree / kMB, ge16, (s.kindReserved[kImage] + s.kindCommitted[kImage]) / kMB,
            (s.kindReserved[kMapped] + s.kindCommitted[kMapped]) / kMB,
            (s.kindReserved[kPrivate] + s.kindCommitted[kPrivate]) / kMB, s.kindCommitted[kPrivate] / kMB,
            s.allocations.size());
    uint64_t movable = 0;
    for (int c = 0; c < kCategories; ++c) {
        const uint64_t total = s.categoryTotal(static_cast<Category>(c));
        fprintf(g_csv, ",%.1f", total / kMB);
        if (modules::movable(static_cast<Category>(c))) movable += total;
    }
    const tracker::Stats& st = tracker::stats();
    fprintf(g_csv, ",%.1f,%.1f,%.1f,%.0f\n", movable / kMB, s.tookMs, ticksToMs(st.overheadTicks),
            ticksToMs(st.maxTicks) * 1000.0);
    fflush(g_csv);
}

void writeCategories(const Snapshot& s)
{
    fprintf(g_log, "address space by category:\n  image MB  private MB  mapped MB   total MB  commit MB  category\n");
    uint64_t movable = 0;
    for (int c = 0; c < kCategories; ++c) {
        const auto cat = static_cast<Category>(c);
        const auto& v = s.catVa[c];
        const uint64_t total = v[kImage] + v[kPrivate] + v[kMapped];
        if (!total) continue;
        if (modules::movable(cat)) movable += total;
        fprintf(g_log, "%10.1f  %10.1f  %9.1f  %9.1f  %9.1f  %s%s\n", v[kImage] / kMB, v[kPrivate] / kMB,
                v[kMapped] / kMB, total / kMB, s.catCommitted[c] / kMB, modules::name(cat),
                modules::movable(cat) ? "  *" : "");
    }
    fprintf(g_log, "  * would move to the render host: %.0f MB of %.0f MB used", movable / kMB, s.used() / kMB);
    const uint64_t unrecorded = s.categoryTotal(Category::Unrecorded);
    if (unrecorded)
        fprintf(g_log, " (plus up to %.0f MB unrecorded, likely kernel-side driver mappings)", unrecorded / kMB);
    fprintf(g_log, "\n\n");
}

void writeReport(const Snapshot& s, int number, double elapsed, const char* reason)
{
    fprintf(g_log, "=== snapshot %d at %.0f s (%s) ===\n", number, elapsed, reason);
    fprintf(g_log, "address space: used %.0f MB, free %.0f MB, largest free block %.1f MB\n", s.used() / kMB,
            s.freeTotal / kMB, s.largestFree / kMB);

    fprintf(g_log, "free blocks:  ");
    for (int b = 0; b < kBucketCount; ++b) fprintf(g_log, " %u %s", s.freeCount[b], kBucketName[b]);
    fprintf(g_log, "\nby type:      ");
    for (int k = 0; k < kKindCount; ++k)
        fprintf(g_log, " %s %.0f MB (committed %.0f)", kKindName[k],
                (s.kindReserved[k] + s.kindCommitted[k]) / kMB, s.kindCommitted[k] / kMB);
    fprintf(g_log, "\nprivate allocations by size:");
    for (int b = 0; b < kBucketCount; ++b)
        fprintf(g_log, " %u %s (%.0f MB)", s.privCount[b], kBucketName[b], s.privBytes[b] / kMB);
    fprintf(g_log, "\n");
    if (tracker::installed()) {
        const tracker::Stats& st = tracker::stats();
        fprintf(g_log,
                "hooks: %ld reserves, %ld maps, %ld releases, %ld unmaps; caller found by frame %ld, scan %ld, "
                "Windows-only %ld, none %ld\n",
                st.reserves, st.maps, st.releases, st.unmaps, st.byMethod[tracker::kFrame],
                st.byMethod[tracker::kScan], st.byMethod[tracker::kViaSystem], st.byMethod[tracker::kUnknown]);
        const double totalMs = ticksToMs(st.overheadTicks);
        fprintf(g_log,
                "diagnostic cost: hooks %.1f ms in total over %ld calls (avg %.1f us, max %.0f us), "
                "this snapshot %.1f ms on its own thread\n",
                totalMs, st.timedCalls, st.timedCalls ? totalMs * 1000.0 / st.timedCalls : 0.0,
                ticksToMs(st.maxTicks) * 1000.0, s.tookMs);
    }
    fprintf(g_log, "\n");

    writeCategories(s);

    // Owners: images by module; allocations by (kind, owner). Named mapped
    // files keep their file name, with the owner in brackets.
    struct Row {
        Category category;
        Kind kind;
        std::wstring label;
        uint64_t va = 0, committed = 0;
        uint32_t count = 0;
    };
    std::map<std::tuple<int, int, std::wstring>, Row> rows;
    for (const Allocation& a : s.allocations) {
        std::wstring label = a.owner;
        if (a.kind == kMapped && !a.file.empty()) label = a.file + L" [" + a.owner + L"]";
        Row& r = rows[{static_cast<int>(a.category), a.kind, label}];
        r.category = a.category;
        r.kind = a.kind;
        r.label = label;
        r.va += a.va();
        r.committed += a.committed;
        ++r.count;
    }
    std::vector<const Row*> sorted;
    for (const auto& [key, r] : rows) sorted.push_back(&r);
    std::sort(sorted.begin(), sorted.end(), [](const Row* a, const Row* b) { return a->va > b->va; });

    fprintf(g_log, "top owners by address space:\n   VA MB  commit MB  allocs  type     category    name\n");
    for (int i = 0; i < (int)sorted.size() && i < g_cfg.topOwners; ++i) {
        const Row& r = *sorted[i];
        fprintf(g_log, "%8.1f  %9.1f  %6u  %-7s  %-10s  %s\n", r.va / kMB, r.committed / kMB, r.count,
                kKindName[r.kind], modules::shortName(r.category), utf8(r.label).c_str());
    }

    std::vector<const Allocation*> priv;
    for (const Allocation& a : s.allocations)
        if (a.kind == kPrivate) priv.push_back(&a);
    std::sort(priv.begin(), priv.end(), [](const Allocation* a, const Allocation* b) { return a->va() > b->va(); });

    fprintf(g_log, "\nlargest private allocations:\n  base         VA MB  commit MB  found by  owner\n");
    for (int i = 0; i < (int)priv.size() && i < g_cfg.topPrivate; ++i)
        fprintf(g_log, "  0x%08zX %8.1f  %9.1f  %-8s  %s\n", static_cast<size_t>(priv[i]->base),
                priv[i]->va() / kMB, priv[i]->committed / kMB, priv[i]->method, utf8(priv[i]->owner).c_str());
    fprintf(g_log, "\n");
    fflush(g_log);
}

FILE* openRotated(const std::wstring& stem, const wchar_t* ext)
{
    const std::wstring path = stem + ext;
    const std::wstring prev = stem + L".prev" + ext;
    MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    // Shared read access, so the log can be read while the game is running.
    return _wfsopen(path.c_str(), L"w", _SH_DENYNO);
}

DWORD WINAPI worker(void*)
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(g_self, self, _countof(self));
    std::wstring stem = self;
    stem.erase(stem.find_last_of(L'.'));  // ...\plugins\AddrSpaceDiag

    const std::wstring ini = stem + L".ini";
    auto readInt = [&](const wchar_t* key, int def) { return (int)GetPrivateProfileIntW(L"Diag", key, def, ini.c_str()); };
    g_cfg.intervalSec = std::max(1, readInt(L"IntervalSeconds", g_cfg.intervalSec));
    g_cfg.detailEvery = std::max(1, readInt(L"DetailEvery", g_cfg.detailEvery));
    g_cfg.topOwners = readInt(L"TopOwners", g_cfg.topOwners);
    g_cfg.topPrivate = readInt(L"TopPrivate", g_cfg.topPrivate);
    g_cfg.attribution = readInt(L"Attribution", 1) != 0;

    g_log = openRotated(stem, L".log");
    g_csv = openRotated(stem, L".csv");
    if (!g_log || !g_csv) return 1;

    // The range table must exist before the hooks run.
    modules::refresh(g_self);
    char status[160] = "off (Attribution=0 in AddrSpaceDiag.ini)";
    if (g_cfg.attribution) {
        const char* error = "";
        if (tracker::install(&error))
            snprintf(status, sizeof status, "on, hooks installed at %.1f s; owner table %s",
                     (GetTickCount64() - g_startTick) / 1000.0,
                     tracker::shared() ? "shared (AddrSpaceMon can read it)" : "private (shared memory failed)");
        else
            snprintf(status, sizeof status, "FAILED at %s; reporting without attribution", error);
    }
    writeHeader(status);

    // Tick every second to keep the module table current; snapshot every interval.
    uint64_t lowestLargestFree = UINT64_MAX;
    for (int tick = 0, n = 0;; ++tick) {
        modules::refresh(g_self);
        if (tick % g_cfg.intervalSec == 0) {
            const LONG64 t0 = qpcNow();
            Snapshot s = takeSnapshot();
            s.tookMs = ticksToMs(qpcNow() - t0);
            const double elapsed = (GetTickCount64() - g_startTick) / 1000.0;
            writeCsv(s, elapsed);

            const char* reason = nullptr;
            if (n == 0) reason = "plugin loaded, before the game starts its renderer";
            else if (s.largestFree < lowestLargestFree) reason = "new low of largest free block";
            else if (n % g_cfg.detailEvery == 0) reason = "periodic";
            if (reason) writeReport(s, n, elapsed, reason);
            lowestLargestFree = std::min(lowestLargestFree, s.largestFree);
            ++n;
        }
        if (WaitForSingleObject(g_stop, 1000) != WAIT_TIMEOUT) break;
    }
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = instance;
        g_startTick = GetTickCount64();
        DisableThreadLibraryCalls(instance);
        g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // The thread starts running only after the loader lock is released.
        if (HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr)) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        // FreeLibrary (not process exit): ask the thread to stop. At process
        // exit the thread is already gone and the files were flushed per write.
        if (g_stop) SetEvent(g_stop);
    }
    return TRUE;
}
