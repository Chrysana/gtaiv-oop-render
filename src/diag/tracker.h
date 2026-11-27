// Allocation attribution (milestone 0b).
//
// Hooks the ntdll calls that create and destroy address-space allocations
// (NtAllocateVirtualMemory[Ex], NtFreeVirtualMemory, NtMapViewOfSection[Ex],
// NtUnmapViewOfSection[Ex]). For every new allocation it walks the caller's
// stack and charges the allocation to the first module that isn't a Windows
// DLL. HeapAlloc, malloc and VirtualAlloc all end up in these calls.
//
// The owner table (layout in owner_table.h) lives in named shared memory, so
// the external monitor (AddrSpaceMon.exe) can read it live. The hooks never
// lock or allocate.
#pragma once

#include <windows.h>

#include <cstdint>

#include "owner_table.h"

namespace tracker {

struct Stats {
    volatile LONG reserves, maps, releases, unmaps;
    volatile LONG byMethod[4];
    // Time spent in our own code inside the hooks (QueryPerformanceCounter
    // ticks), excluding the original call: the cost the diagnostic adds.
    volatile LONG64 overheadTicks, maxTicks;
    volatile LONG timedCalls;
};

// Creates the shared owner table, installs the hooks, then marks every
// allocation that already exists. On failure, returns false and names the
// step that failed in *error.
bool install(const char** error);
bool installed();
bool shared();  // owner table is in shared memory (visible to the monitor)
uint32_t entryFor(uintptr_t allocationBase);
const Stats& stats();

}  // namespace tracker
