#include "modules.h"

#include <psapi.h>

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

namespace modules {
namespace {

struct Range {
    uint32_t begin, end;
    uint8_t flags;
};

// Double-buffered range table. The worker fills the inactive buffer, then
// flips g_active. Readers in hooks hold a buffer for microseconds, and the
// worker refreshes at most once a second, so a buffer is never rewritten
// while being read.
constexpr int kMaxRanges = 2048;
Range g_ranges[2][kMaxRanges];
volatile LONG g_count[2];
volatile LONG g_active;

std::map<uintptr_t, Info> g_info;                    // worker only
std::vector<std::pair<uintptr_t, uint32_t>> g_last;  // worker only: last seen (base, size) list

}  // namespace

bool refresh(HMODULE self)
{
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &needed)) return false;
    const DWORD n = std::min<DWORD>(needed / sizeof(HMODULE), _countof(mods));

    std::vector<std::pair<uintptr_t, uint32_t>> now;
    now.reserve(n);
    for (DWORD i = 0; i < n; ++i) {
        MODULEINFO mi{};
        if (GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi))
            now.emplace_back(reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), mi.SizeOfImage);
    }
    std::sort(now.begin(), now.end());
    if (now == g_last) return false;
    g_last = now;

    wchar_t buf[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, buf, _countof(buf));
    std::wstring gameDir = lower(buf);
    gameDir.erase(gameDir.find_last_of(L'\\') + 1);
    const auto mainBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto selfBase = reinterpret_cast<uintptr_t>(self);

    std::map<uintptr_t, Info> next;
    for (const auto& [base, size] : now) {
        auto old = g_info.find(base);
        if (old != g_info.end() && old->second.size == size) {
            next.emplace(base, std::move(old->second));
            continue;
        }
        Info m;
        m.base = base;
        m.size = size;
        if (GetModuleFileNameW(reinterpret_cast<HMODULE>(base), buf, _countof(buf))) {
            m.path = buf;
            m.name = m.path.substr(m.path.find_last_of(L'\\') + 1);
        } else {
            m.name = L"<unnamed>";
        }
        m.category = classify(m.path, base == mainBase, base == selfBase, gameDir);
        next.emplace(base, std::move(m));
    }
    g_info = std::move(next);

    const LONG target = g_active ^ 1;
    LONG count = 0;
    for (const auto& [base, m] : g_info) {  // std::map: already sorted by base
        if (count == kMaxRanges) break;
        uint8_t flags = 0;
        if (base == selfBase) flags = kSelf;
        else if (m.category == Category::System) flags = kSkip;
        g_ranges[target][count++] = {static_cast<uint32_t>(base), static_cast<uint32_t>(base + m.size), flags};
    }
    g_count[target] = count;
    InterlockedExchange(&g_active, target);
    return true;
}

const Info* find(uintptr_t base)
{
    auto it = g_info.find(base);
    return it == g_info.end() ? nullptr : &it->second;
}

uint32_t lookup(uint32_t addr, uint8_t* flags)
{
    const LONG idx = g_active;
    const Range* r = g_ranges[idx];
    LONG lo = 0, hi = g_count[idx];
    while (lo < hi) {  // first range with begin > addr
        const LONG mid = (lo + hi) / 2;
        if (r[mid].begin <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0 || addr >= r[lo - 1].end) return 0;
    *flags = r[lo - 1].flags;
    return r[lo - 1].begin;
}

}  // namespace modules
