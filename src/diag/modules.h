// Loaded-module table: names and categories for reports, plus a lock-free
// address-range table the allocation hooks use to tell which module a return
// address belongs to.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

#include "classify.h"

namespace modules {

// Range-table flags.
constexpr uint8_t kSkip = 1;  // Windows DLL: keep walking the stack past it
constexpr uint8_t kSelf = 2;  // this plugin

struct Info {
    uintptr_t base = 0;
    uint32_t size = 0;
    std::wstring path, name;
    Category category = Category::Other;
};

// Worker thread only. Re-reads the loaded-module list and republishes the
// range table. Returns true if the list changed.
bool refresh(HMODULE self);
// Worker thread only. The module whose image starts at base, or nullptr.
const Info* find(uintptr_t base);

// Any thread; no locks, no allocation, no system calls. Returns the base of
// the module containing addr (0 if none known) and its flags.
uint32_t lookup(uint32_t addr, uint8_t* flags);

}  // namespace modules
