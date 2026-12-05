// AddrSpaceMon.exe — live address-space monitor for GTA IV (x64).
//
// Runs next to the game and watches GTAIV.exe from outside, read-only:
// VirtualQueryEx on its address space every interval, plus (if
// AddrSpaceDiag.asi is loaded with Attribution=1) its shared owner table for
// the category split. Nothing is injected; the game isn't modified.
//
// Output, one line per interval on stdout (flushed, so it can be tailed):
//   19:42:10 +612s used 3364 free 732 largest 655 MB [#############-------] ...
// plus "!!" alert lines when the largest free block crosses a threshold, and
// an exit line with the exit code when the game closes or crashes.
// A CSV with one row per interval goes to --csv (default: AddrSpaceMon.csv
// next to the exe).
//
//   AddrSpaceMon.exe [--interval <seconds>] [--csv <path>] [--once]
//     --once   exit after the game exits, instead of waiting for the next launch
//              (a run counts once it was watched for 20 s; one that couldn't be
//              opened, or crashed sooner, is followed by waiting for the next)

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "classify.h"
#include "owner_table.h"

namespace {

using modules::Category;
constexpr int kCategories = modules::kCategoryCount;
constexpr double kMB = 1024.0 * 1024.0;
constexpr uint64_t kTopLaa = 0xFFFF0000ull;  // top of a Large Address Aware 32-bit space
constexpr uint64_t kTop2GB = 0x7FFF0000ull;  // ... and of one without the flag
constexpr int kAlertMB[] = {512, 256, 128, 64};

struct Options {
    int intervalSec = 2;
    std::wstring csvPath;
    bool once = false;
    std::wstring process = L"GTAIV.exe";  // --process: watch another exe (for testing with loadtest.exe)
};

struct ModuleInfo {
    uint32_t size = 0;
    Category category = Category::Other;
};

// The game's 32-bit modules, re-read when the module list changes.
class ModuleTable {
public:
    explicit ModuleTable(std::wstring mainName) : mainName_(modules::lower(std::move(mainName))) {}

    void refresh(HANDLE proc)
    {
        HMODULE mods[1024];
        DWORD needed = 0;
        if (!EnumProcessModulesEx(proc, mods, sizeof mods, &needed, LIST_MODULES_32BIT)) return;
        const DWORD n = std::min<DWORD>(needed / sizeof(HMODULE), _countof(mods));
        std::vector<std::pair<uint32_t, uint32_t>> now;
        std::map<uint32_t, std::wstring> paths;
        for (DWORD i = 0; i < n; ++i) {
            MODULEINFO mi{};
            if (!GetModuleInformation(proc, mods[i], &mi, sizeof mi)) continue;
            const auto base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mi.lpBaseOfDll));
            now.emplace_back(base, mi.SizeOfImage);
            wchar_t buf[MAX_PATH * 2];
            if (GetModuleFileNameExW(proc, mods[i], buf, _countof(buf))) paths[base] = buf;
        }
        std::sort(now.begin(), now.end());
        if (now == last_) return;
        last_ = now;

        // Main module, game folder and the diagnostic plugin, by name.
        std::wstring gameDir;
        uint32_t mainBase = 0, selfBase = 0;
        for (const auto& [base, path] : paths) {
            const std::wstring l = modules::lower(path);
            const std::wstring name = l.substr(l.find_last_of(L'\\') + 1);
            if (name == mainName_) {
                mainBase = base;
                gameDir = l.substr(0, l.find_last_of(L'\\') + 1);
            }
            if (name == L"addrspacediag.asi") selfBase = base;
        }

        std::map<uint32_t, ModuleInfo> next;
        for (const auto& [base, size] : now) {
            auto old = info_.find(base);
            if (old != info_.end() && old->second.size == size) {
                next.emplace(base, old->second);
                continue;
            }
            ModuleInfo m;
            m.size = size;
            auto p = paths.find(base);
            m.category = p == paths.end() ? Category::Other
                                          : modules::classify(p->second, base == mainBase, base == selfBase, gameDir);
            next.emplace(base, m);
        }
        info_ = std::move(next);
    }

    // Category of the module at base, or Category::Count if none.
    Category categoryAt(uint32_t base) const
    {
        auto it = info_.find(base);
        return it == info_.end() ? Category::Count : it->second.category;
    }

private:
    std::wstring mainName_;
    std::map<uint32_t, ModuleInfo> info_;
    std::vector<std::pair<uint32_t, uint32_t>> last_;
};

struct Sample {
    double elapsed = 0;
    uint64_t used = 0, free = 0, largest = 0;
    uint32_t freeGe16 = 0;
    uint64_t image = 0, mapped = 0, priv = 0;
    uint64_t cat[kCategories] = {};
    bool attributed = false;
    uint64_t movable() const
    {
        return cat[static_cast<int>(Category::Renderer)] + cat[static_cast<int>(Category::Driver)];
    }
};

// Opens the diagnostic's shared owner table for this process, if it exists.
const tracker::SharedTable* openTable(DWORD pid, HANDLE* section)
{
    wchar_t name[64];
    tracker::sharedTableName(name, pid);
    *section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    if (!*section) return nullptr;
    auto* t = static_cast<const tracker::SharedTable*>(
        MapViewOfFile(*section, FILE_MAP_READ, 0, 0, sizeof(tracker::SharedTable)));
    if (!t || t->magic != tracker::kTableMagic || t->entries != tracker::kTableEntries) {
        if (t) UnmapViewOfFile(t);
        CloseHandle(*section);
        *section = nullptr;
        return nullptr;
    }
    return t;
}

// Usable top of the target's address space, from the LAA flag in its exe. Without
// the flag, Windows reserves everything above 2 GB, which must not count as used.
uint64_t userTop(HANDLE proc)
{
    wchar_t path[MAX_PATH * 2];
    DWORD len = _countof(path);
    if (!QueryFullProcessImageNameW(proc, 0, path, &len)) return kTopLaa;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") || !f) return kTopLaa;
    IMAGE_DOS_HEADER dos{};
    IMAGE_FILE_HEADER file{};
    bool laa = true;
    if (fread(&dos, sizeof dos, 1, f) == 1 && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        fseek(f, dos.e_lfanew + 4, SEEK_SET) == 0 && fread(&file, sizeof file, 1, f) == 1)
        laa = (file.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
    fclose(f);
    return laa ? kTopLaa : kTop2GB;
}

Sample takeSample(HANDLE proc, uint64_t top, const ModuleTable& mods, const tracker::SharedTable* table)
{
    Sample s;
    s.attributed = table && table->hooksInstalled;
    std::map<uint64_t, Category> allocCategory;  // AllocationBase -> category, per sample

    uint64_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    while (addr < top && VirtualQueryEx(proc, reinterpret_cast<void*>(addr), &mbi, sizeof mbi)) {
        const uint64_t base = reinterpret_cast<uint64_t>(mbi.BaseAddress);
        uint64_t size = mbi.RegionSize;
        if (base + size > top) size = top - base;

        if (mbi.State == MEM_FREE) {
            s.free += size;
            s.largest = std::max(s.largest, size);
            if (size >= (16ull << 20)) ++s.freeGe16;
        } else {
            s.used += size;
            const uint64_t allocBase = reinterpret_cast<uint64_t>(mbi.AllocationBase);
            auto [it, inserted] = allocCategory.try_emplace(allocBase, Category::Unrecorded);
            if (inserted) {
                if (mbi.Type == MEM_IMAGE) {
                    const Category c = mods.categoryAt(static_cast<uint32_t>(allocBase));
                    // Not a 32-bit module: the WOW64 layer's 64-bit DLLs.
                    it->second = c == Category::Count ? Category::System : c;
                } else if (s.attributed) {
                    const uint32_t e = table->owner[(allocBase >> 16) & 0xFFFF];
                    it->second = modules::categoryOfEntry(e, [&](uint32_t b) { return mods.categoryAt(b); });
                }
            }
            s.cat[static_cast<int>(it->second)] += size;
            (mbi.Type == MEM_IMAGE ? s.image : mbi.Type == MEM_MAPPED ? s.mapped : s.priv) += size;
        }
        addr = base + mbi.RegionSize;
    }
    return s;
}

DWORD findGame(const std::wstring& exe)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{sizeof pe};
    DWORD pid = 0;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, exe.c_str()) == 0) {
            pid = pe.th32ProcessID;
            break;
        }
    CloseHandle(snap);
    return pid;
}

const char* describeExit(DWORD code)
{
    switch (code) {
    case 0: return "normal exit";
    case 0xC0000005: return "crash: access violation";
    case 0xC0000017: return "crash: out of memory (STATUS_NO_MEMORY)";
    case 0xC00000FD: return "crash: stack overflow";
    case 0xC0000409: return "crash: fail-fast / security check (often an abort after a failed allocation)";
    case 0xC000001D: return "crash: illegal instruction";
    case 0xC0000374: return "crash: heap corruption";
    case 0xE06D7363: return "crash: unhandled C++ exception";
    case 0x40010004: return "terminated (e.g. closed from Task Manager)";
    case 1: return "exit code 1 (often closed from Task Manager)";
    default: return code >= 0xC0000000 ? "crash: unhandled exception" : "exit with a non-zero code";
    }
}

std::string narrow(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string clock()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    char buf[16];
    snprintf(buf, sizeof buf, "%02u:%02u:%02u", t.wHour, t.wMinute, t.wSecond);
    return buf;
}

std::string bar(uint64_t used, uint64_t top)
{
    constexpr int kWidth = 20;
    const int filled = static_cast<int>(used * kWidth / top);
    return std::string(std::min(filled, kWidth), '#') + std::string(kWidth - std::min(filled, kWidth), '-');
}

void printLine(const Sample& s, uint64_t top, double ratePerSec)
{
    auto cat = [&](Category c) { return s.cat[static_cast<int>(c)] / kMB; };
    printf("%s +%.0fs used %4.0f free %4.0f largest %4.0f MB [%s] %+5.1f MB/s", clock().c_str(), s.elapsed,
           s.used / kMB, s.free / kMB, s.largest / kMB, bar(s.used, top).c_str(), ratePerSec);
    if (s.attributed)
        printf(" | game %.0f render %.0f driver %.0f unrec %.0f mods %.0f other %.0f | movable %.0f (+%.0f?)",
               cat(Category::Game), cat(Category::Renderer), cat(Category::Driver), cat(Category::Unrecorded),
               cat(Category::Mods), cat(Category::Other), s.movable() / kMB, cat(Category::Unrecorded));
    else
        printf(" | no attribution (AddrSpaceDiag.asi not loaded, or Attribution=0)");
    printf("\n");
    fflush(stdout);
}

FILE* openCsv(const std::wstring& path)
{
    // Shared read access, so the CSV can be read while the monitor runs.
    FILE* f = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
    if (f) {
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0) {
            fprintf(f, "time,pid,elapsed_s,used_mb,free_mb,largest_free_mb,free_blocks_ge16mb,image_mb,mapped_mb,"
                       "private_mb,attributed");
            for (int c = 0; c < kCategories; ++c) fprintf(f, ",%s_mb", modules::shortName(static_cast<Category>(c)));
            fprintf(f, ",movable_mb\n");
        }
    }
    return f;
}

void writeCsv(FILE* f, DWORD pid, const Sample& s)
{
    if (!f) return;
    fprintf(f, "%s,%lu,%.0f,%.1f,%.1f,%.1f,%u,%.1f,%.1f,%.1f,%d", clock().c_str(), pid, s.elapsed, s.used / kMB,
            s.free / kMB, s.largest / kMB, s.freeGe16, s.image / kMB, s.mapped / kMB, s.priv / kMB,
            s.attributed ? 1 : 0);
    for (int c = 0; c < kCategories; ++c) fprintf(f, ",%.1f", s.cat[c] / kMB);
    fprintf(f, ",%.1f\n", s.movable() / kMB);
    fflush(f);
}

bool elevated()
{
    HANDLE token = nullptr;
    TOKEN_ELEVATION e{};
    DWORD size = 0;
    const bool ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
                    GetTokenInformation(token, TokenElevation, &e, sizeof e, &size);
    if (token) CloseHandle(token);
    return ok && e.TokenIsElevated;
}

// Opens the game to read its memory, trying again every second while that
// process is there: it may refuse at first (a launcher still setting it up),
// or for good if it runs as administrator and this doesn't (error 5; a test
// package's tester did). Null if it exits first.
HANDLE openGame(DWORD pid, const std::wstring& exe)
{
    HANDLE alive = OpenProcess(SYNCHRONIZE, FALSE, pid);  // allowed even when reading isn't, as a rule
    DWORD lastError = 0;
    bool hinted = false;
    for (int tries = 0;; ++tries) {
        if (HANDLE proc = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid)) {
            if (tries) printf("%s opened the process (pid %lu) after %d s\n", clock().c_str(), pid, tries);
            fflush(stdout);
            if (alive) CloseHandle(alive);
            return proc;
        }
        const DWORD error = GetLastError();
        if (error != lastError) {
            printf("%s cannot open the process (pid %lu): error %lu; trying again while it runs\n", clock().c_str(),
                   pid, error);
            lastError = error;
        }
        if (error == ERROR_ACCESS_DENIED && tries >= 10 && !hinted && !elevated()) {
            printf("%s !! still refused: the game probably runs as administrator and this doesn't. Run this as "
                   "administrator to watch it\n",
                   clock().c_str());
            hinted = true;
        }
        fflush(stdout);
        bool gone;
        if (alive) {
            gone = WaitForSingleObject(alive, 1000) != WAIT_TIMEOUT;
        } else {
            Sleep(1000);
            gone = findGame(exe) != pid;
        }
        if (gone) {
            printf("%s the process (pid %lu) exited before it could be watched\n", clock().c_str(), pid);
            fflush(stdout);
            if (alive) CloseHandle(alive);
            return nullptr;
        }
    }
}

// Watches one run of the game until it exits. False if it never could.
bool watch(DWORD pid, const Options& opt, FILE* csv)
{
    HANDLE proc = openGame(pid, opt.process);
    if (!proc) return false;
    const uint64_t top = userTop(proc);
    const std::string exe = narrow(opt.process);
    printf("%s watching %s (pid %lu), every %d s, %s address space\n", clock().c_str(), exe.c_str(), pid,
           opt.intervalSec, top == kTopLaa ? "4 GB (Large Address Aware)" : "2 GB (not Large Address Aware)");
    fflush(stdout);

    ModuleTable mods(opt.process);
    HANDLE section = nullptr;
    const tracker::SharedTable* table = nullptr;
    const ULONGLONG start = GetTickCount64();
    std::deque<std::pair<double, uint64_t>> history;  // (elapsed, used) for the rate
    int alertLevel = 0;                                 // thresholds already reported
    Sample last;

    while (WaitForSingleObject(proc, 0) == WAIT_TIMEOUT) {
        if (!table) {
            table = openTable(pid, &section);
            if (table) {
                printf("%s attribution: connected to AddrSpaceDiag's owner table\n", clock().c_str());
                fflush(stdout);
            }
        }
        mods.refresh(proc);
        Sample s = takeSample(proc, top, mods, table);
        s.elapsed = (GetTickCount64() - start) / 1000.0;
        if (s.used == 0) break;  // the process is going away

        history.emplace_back(s.elapsed, s.used);
        while (history.size() > 1 && s.elapsed - history.front().first > 30) history.pop_front();
        const double span = s.elapsed - history.front().first;
        const double rate = span > 0 ? (static_cast<double>(s.used) - history.front().second) / kMB / span : 0;

        printLine(s, top, rate);
        writeCsv(csv, pid, s);

        // Alerts once per threshold per run; re-armed if space recovers well above it.
        while (alertLevel < (int)_countof(kAlertMB) && s.largest / kMB < kAlertMB[alertLevel]) {
            printf("%s !! largest free block below %d MB (now %.0f MB, %.0f MB free in total)\n", clock().c_str(),
                   kAlertMB[alertLevel], s.largest / kMB, s.free / kMB);
            fflush(stdout);
            ++alertLevel;
        }
        while (alertLevel > 0 && s.largest / kMB > kAlertMB[alertLevel - 1] * 1.5) --alertLevel;

        last = s;
        if (WaitForSingleObject(proc, opt.intervalSec * 1000) != WAIT_TIMEOUT) break;
    }

    WaitForSingleObject(proc, 5000);
    DWORD code = 0;
    GetExitCodeProcess(proc, &code);
    printf("%s %s exited: 0x%08lX, %s, after %.0f s. Last sample: used %.0f MB, largest free block %.0f MB\n",
           clock().c_str(), exe.c_str(), code, describeExit(code), (GetTickCount64() - start) / 1000.0, last.used / kMB,
           last.largest / kMB);
    fflush(stdout);
    if (table) UnmapViewOfFile(table);
    if (section) CloseHandle(section);
    CloseHandle(proc);
    const double lasted = (GetTickCount64() - start) / 1000.0;
    if (lasted < 20) {
        printf("%s (it ran for under 20 s, so it doesn't count as the session: waiting for the next launch)\n",
               clock().c_str());
        fflush(stdout);
        return false;
    }
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    Options opt;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--interval") && i + 1 < argc) opt.intervalSec = std::max(1, _wtoi(argv[++i]));
        else if (!wcscmp(argv[i], L"--csv") && i + 1 < argc) opt.csvPath = argv[++i];
        else if (!wcscmp(argv[i], L"--once")) opt.once = true;
        else if (!wcscmp(argv[i], L"--process") && i + 1 < argc) opt.process = argv[++i];
        else {
            fwprintf(stderr, L"usage: AddrSpaceMon [--interval <seconds>] [--csv <path>] [--once] [--process <exe>]\n");
            return 2;
        }
    }
    if (opt.csvPath.empty()) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, _countof(self));
        opt.csvPath = self;
        opt.csvPath.erase(opt.csvPath.find_last_of(L'.'));
        opt.csvPath += L".csv";
    }
    FILE* csv = openCsv(opt.csvPath);
    const std::string exe = narrow(opt.process);
    printf("%s AddrSpaceMon: waiting for %s (CSV: %s)\n", clock().c_str(), exe.c_str(),
           csv ? "appending" : "could not open");
    fflush(stdout);

    for (;;) {
        if (const DWORD pid = findGame(opt.process)) {
            // --once: the run that was watched; a process that exited before
            // it could be opened (a launcher's first try, say) doesn't count.
            if (watch(pid, opt, csv) && opt.once) break;
            printf("%s waiting for %s to start again\n", clock().c_str(), exe.c_str());
            fflush(stdout);
        }
        Sleep(1000);
    }
    if (csv) fclose(csv);
    return 0;
}
