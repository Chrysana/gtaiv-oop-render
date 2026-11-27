// The allocation-owner table, shared between AddrSpaceDiag.asi (x86, inside
// GTAIV.exe, writes it) and AddrSpaceMon.exe (x64, outside, reads it).
//
// It lives in a named shared-memory section. Only fixed-width types, so the
// layout is identical in 32- and 64-bit builds: the same rule the render
// host's command ring will need.
#pragma once

#include <cstdint>
#include <cstdio>

namespace tracker {

// One 32-bit entry per 64 KB of the 4 GB address space (allocation bases are
// always 64 KB aligned). Entry layout:
//   bits 16-31  base of the allocating module (modules are 64 KB aligned)
//   bit  0      valid
//   bits 1-2    Method: how the caller was found
//   bit  3      a section view, not a plain allocation
//   bit  4      existed before the hooks were installed
enum Method : uint32_t {
    kUnknown = 0,    // no module found anywhere on the stack
    kFrame = 1,      // found by walking frame pointers
    kScan = 2,       // found by scanning the raw stack for a return address
    kViaSystem = 3,  // only Windows DLLs found; module = the deepest one seen
};
constexpr uint32_t kValid = 1, kMapped = 8, kBefore = 16;
inline Method methodOf(uint32_t e) { return static_cast<Method>((e >> 1) & 3); }
inline uint32_t moduleOf(uint32_t e) { return e & 0xFFFF0000u; }

constexpr uint32_t kTableMagic = 0x314E574F;  // "OWN1"
constexpr uint32_t kTableEntries = 0x10000;

struct SharedTable {
    uint32_t magic;           // kTableMagic once the table is ready
    uint32_t entries;         // kTableEntries
    uint32_t hooksInstalled;  // 1 once the hooks are live
    uint32_t reserved;
    uint32_t owner[kTableEntries];
};
static_assert(sizeof(SharedTable) == 16 + 4 * kTableEntries, "layout must match across x86 and x64");

// Section name for the process with this id ("Local\" = this login session).
inline void sharedTableName(wchar_t (&buf)[64], uint32_t pid)
{
    swprintf_s(buf, L"Local\\AddrSpaceDiag.Owners.%u", pid);
}

}  // namespace tracker
