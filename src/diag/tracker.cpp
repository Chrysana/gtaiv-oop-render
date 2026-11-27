#include "tracker.h"

#include <MinHook.h>
#include <intrin.h>

#include "modules.h"

// Everything on the hook path below runs on game, driver and DXVK threads,
// sometimes while they hold the heap lock or the loader lock. Rules:
//   - never allocate (no std containers, no new)
//   - never take a lock (the tables are plain 32-bit stores)
//   - only system calls that take no user-mode locks (VirtualQuery, GetProcessId)

namespace tracker {
namespace {

// One entry per 64 KB of the 4 GB address space. Points into the shared
// section once it's created; the static array is the fallback if it can't be.
volatile LONG g_fallback[kTableEntries];
volatile LONG* g_owner = g_fallback;
SharedTable* g_shared;
Stats g_stats;
bool g_installed;

using AllocFn = LONG(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using AllocExFn = LONG(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG, ULONG, PVOID, ULONG);
using FreeFn = LONG(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
using MapFn = LONG(NTAPI*)(HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, DWORD, ULONG, ULONG);
using MapExFn = LONG(NTAPI*)(HANDLE, HANDLE, PVOID*, PLARGE_INTEGER, PSIZE_T, ULONG, ULONG, PVOID, ULONG);
using UnmapFn = LONG(NTAPI*)(HANDLE, PVOID);
using UnmapExFn = LONG(NTAPI*)(HANDLE, PVOID, ULONG);

AllocFn oAlloc;
AllocExFn oAllocEx;
FreeFn oFree;
MapFn oMap;
MapExFn oMapEx;
UnmapFn oUnmap;
UnmapExFn oUnmapEx;

bool isSelf(HANDLE process)
{
    return process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId();
}

// Reads a caller-supplied pointer. A bad pointer returns a non-null sentinel
// instead of crashing here; the real call then fails as it would have anyway.
PVOID readPtr(PVOID* p)
{
    __try {
        return p ? *p : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return reinterpret_cast<PVOID>(1);
    }
}

// Does the code just before v look like a call instruction? Used to tell
// return addresses apart from other values that happen to point into code.
bool looksLikeCallSite(uint32_t v, uint32_t moduleBegin)
{
    if (v - moduleBegin < 8) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(v);
    __try {
        if (p[-5] == 0xE8) return true;  // call rel32
        // call r/m32 (FF /2) in its 2, 3, 4, 6 and 7 byte encodings
        if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;
        if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;
        if (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10) return true;
        if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;
        if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Fallback when the frame-pointer chain gives up early (code built without
// frame pointers): scan the raw stack for the first plausible return address
// into a non-Windows module. Everything between here and StackBase is committed.
uint32_t scanStack()
{
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    auto p = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
    const uintptr_t stackBase = reinterpret_cast<uintptr_t>(tib->StackBase);
    const uintptr_t top = stackBase - p > 16384 ? p + 16384 : stackBase;
    for (; p + 4 <= top; p += 4) {
        const uint32_t v = *reinterpret_cast<const uint32_t*>(p);
        uint8_t flags = 0;
        const uint32_t m = modules::lookup(v, &flags);
        if (m && !(flags & (modules::kSkip | modules::kSelf)) && looksLikeCallSite(v, m)) return m;
    }
    return 0;
}

// Base of the image containing addr, for modules loaded since the last
// table refresh. Returns 0 if addr isn't inside an image.
uint32_t imageBaseOf(uint32_t addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) || mbi.Type != MEM_IMAGE) return 0;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
}

uint32_t attributeCaller()
{
    void* frames[48];
    const USHORT n = RtlCaptureStackBackTrace(0, _countof(frames), frames, nullptr);
    uint32_t deepestSystem = 0;
    bool leftSelf = false;  // past our own hook frames?
    for (USHORT i = 0; i < n; ++i) {
        const auto addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frames[i]));
        uint8_t flags = 0;
        uint32_t m = modules::lookup(addr, &flags);
        if (!m && (m = imageBaseOf(addr)) == 0) continue;  // trampolines, other mods' hook stubs
        if (flags & modules::kSelf) {
            if (leftSelf) return m | (kFrame << 1) | kValid;  // this plugin's own worker thread
            continue;
        }
        leftSelf = true;
        if (flags & modules::kSkip) {
            deepestSystem = m;
            continue;
        }
        return m | (kFrame << 1) | kValid;
    }
    if (const uint32_t m = scanStack()) return m | (kScan << 1) | kValid;
    if (deepestSystem) return deepestSystem | (kViaSystem << 1) | kValid;
    return kValid;  // kUnknown
}

LONG64 now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void addOverhead(LONG64 start)
{
    const LONG64 d = now() - start;
    InterlockedAdd64(&g_stats.overheadTicks, d);
    InterlockedIncrement(&g_stats.timedCalls);
    for (LONG64 m = g_stats.maxTicks; d > m; m = g_stats.maxTicks)
        if (InterlockedCompareExchange64(&g_stats.maxTicks, d, m) == m) break;
}

void record(PVOID base, bool mapped)
{
    if (!base) return;
    const LONG64 start = now();
    uint32_t e = attributeCaller();
    if (mapped) e |= kMapped;
    InterlockedIncrement(&g_stats.byMethod[methodOf(e)]);
    g_owner[reinterpret_cast<uintptr_t>(base) >> 16] = static_cast<LONG>(e);
    addOverhead(start);
}

void forget(PVOID base)
{
    if (base) g_owner[reinterpret_cast<uintptr_t>(base) >> 16] = 0;
}

PVOID allocationBaseOf(PVOID p)
{
    const LONG64 start = now();
    MEMORY_BASIC_INFORMATION mbi;
    const PVOID base = VirtualQuery(p, &mbi, sizeof mbi) ? mbi.AllocationBase : nullptr;
    addOverhead(start);
    return base;
}

// ---- hooks -----------------------------------------------------------------

LONG NTAPI hkAlloc(HANDLE process, PVOID* base, ULONG_PTR zeroBits, PSIZE_T size, ULONG type, ULONG protect)
{
    const PVOID requested = readPtr(base);
    const LONG st = oAlloc(process, base, zeroBits, size, type, protect);
    // A new allocation is a reserve, or a commit with no address given.
    if (st >= 0 && ((type & MEM_RESERVE) || !requested) && isSelf(process)) {
        InterlockedIncrement(&g_stats.reserves);
        record(*base, false);
    }
    return st;
}

LONG NTAPI hkAllocEx(HANDLE process, PVOID* base, PSIZE_T size, ULONG type, ULONG protect, PVOID params, ULONG count)
{
    const PVOID requested = readPtr(base);
    const LONG st = oAllocEx(process, base, size, type, protect, params, count);
    if (st >= 0 && ((type & MEM_RESERVE) || !requested) && isSelf(process)) {
        InterlockedIncrement(&g_stats.reserves);
        record(*base, false);
    }
    return st;
}

LONG NTAPI hkFree(HANDLE process, PVOID* base, PSIZE_T size, ULONG type)
{
    const LONG st = oFree(process, base, size, type);
    if (st >= 0 && (type & MEM_RELEASE) && isSelf(process)) {
        InterlockedIncrement(&g_stats.releases);
        forget(*base);
    }
    return st;
}

LONG NTAPI hkMap(HANDLE section, HANDLE process, PVOID* base, ULONG_PTR zeroBits, SIZE_T commit,
                 PLARGE_INTEGER offset, PSIZE_T viewSize, DWORD inherit, ULONG type, ULONG protect)
{
    const LONG st = oMap(section, process, base, zeroBits, commit, offset, viewSize, inherit, type, protect);
    if (st >= 0 && isSelf(process)) {
        InterlockedIncrement(&g_stats.maps);
        record(*base, true);
    }
    return st;
}

LONG NTAPI hkMapEx(HANDLE section, HANDLE process, PVOID* base, PLARGE_INTEGER offset, PSIZE_T viewSize, ULONG type,
                   ULONG protect, PVOID params, ULONG count)
{
    const LONG st = oMapEx(section, process, base, offset, viewSize, type, protect, params, count);
    if (st >= 0 && isSelf(process)) {
        InterlockedIncrement(&g_stats.maps);
        record(*base, true);
    }
    return st;
}

LONG NTAPI hkUnmap(HANDLE process, PVOID base)
{
    const bool self = isSelf(process);
    const PVOID alloc = self ? allocationBaseOf(base) : nullptr;
    const LONG st = oUnmap(process, base);
    if (st >= 0 && self) {
        InterlockedIncrement(&g_stats.unmaps);
        forget(alloc);
    }
    return st;
}

LONG NTAPI hkUnmapEx(HANDLE process, PVOID base, ULONG flags)
{
    const bool self = isSelf(process);
    const PVOID alloc = self ? allocationBaseOf(base) : nullptr;
    const LONG st = oUnmapEx(process, base, flags);
    if (st >= 0 && self) {
        InterlockedIncrement(&g_stats.unmaps);
        forget(alloc);
    }
    return st;
}

// ---- install ---------------------------------------------------------------

template <class Fn>
bool hook(const char* name, Fn detour, Fn* original, bool required, const char** error)
{
    const MH_STATUS s =
        MH_CreateHookApi(L"ntdll", name, reinterpret_cast<LPVOID>(detour), reinterpret_cast<LPVOID*>(original));
    if (s == MH_OK || (!required && s == MH_ERROR_FUNCTION_NOT_FOUND)) return true;
    *error = name;
    return false;
}

// Marks allocations that already exist, so they aren't reported as unrecorded.
void markExisting()
{
    uintptr_t addr = 0x10000;
    MEMORY_BASIC_INFORMATION mbi;
    while (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi)) {
        if (mbi.State != MEM_FREE && mbi.Type != MEM_IMAGE) {
            const LONG e = kValid | kBefore | (mbi.Type == MEM_MAPPED ? kMapped : 0);
            InterlockedCompareExchange(&g_owner[reinterpret_cast<uintptr_t>(mbi.AllocationBase) >> 16], e, 0);
        }
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= addr) break;
        addr = next;
    }
}

// Puts the owner table in a named section the monitor can open. The handle
// stays open for the life of the process.
void createSharedTable()
{
    wchar_t name[64];
    sharedTableName(name, GetCurrentProcessId());
    HANDLE section =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedTable), name);
    if (!section) return;
    auto* table = static_cast<SharedTable*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedTable)));
    if (!table) {
        CloseHandle(section);
        return;
    }
    table->entries = kTableEntries;
    g_owner = reinterpret_cast<volatile LONG*>(table->owner);
    g_shared = table;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&table->magic), kTableMagic);
}

}  // namespace

bool install(const char** error)
{
    createSharedTable();  // before the hooks: they write into it
    if (MH_Initialize() != MH_OK) {
        *error = "MH_Initialize";
        return false;
    }
    const bool ok = hook("NtAllocateVirtualMemory", &hkAlloc, &oAlloc, true, error) &&
                    hook("NtAllocateVirtualMemoryEx", &hkAllocEx, &oAllocEx, false, error) &&
                    hook("NtFreeVirtualMemory", &hkFree, &oFree, true, error) &&
                    hook("NtMapViewOfSection", &hkMap, &oMap, true, error) &&
                    hook("NtMapViewOfSectionEx", &hkMapEx, &oMapEx, false, error) &&
                    hook("NtUnmapViewOfSection", &hkUnmap, &oUnmap, true, error) &&
                    hook("NtUnmapViewOfSectionEx", &hkUnmapEx, &oUnmapEx, false, error);
    if (!ok) {
        MH_Uninitialize();
        return false;
    }
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        *error = "MH_EnableHook";
        MH_Uninitialize();
        return false;
    }
    markExisting();
    g_installed = true;
    if (g_shared) InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_shared->hooksInstalled), 1);
    return true;
}

bool installed() { return g_installed; }

bool shared() { return g_shared != nullptr; }

uint32_t entryFor(uintptr_t allocationBase) { return static_cast<uint32_t>(g_owner[allocationBase >> 16]); }

const Stats& stats() { return g_stats; }

}  // namespace tracker
