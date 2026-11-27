// Module categories: who address space is charged to. Shared by the in-game
// plugin (x86) and the external monitor (x64) so both classify the same way.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>
#include <vector>

#include "owner_table.h"

namespace modules {

enum class Category : uint8_t {
    Game,         // GTAIV.exe and the game's own DLLs in its folder
    Renderer,     // DXVK (vulkan.dll), FusionFix's d3d9.dll switcher, Vulkan loader and layers
    Driver,       // GPU driver DLLs (DriverStore, AMD/NVIDIA/Intel)
    Mods,         // ASI loader and the plugins folder
    Other,        // Steam, Social Club, anything else
    System,       // Windows DLL code
    ViaSystem,    // allocations whose stack only showed Windows DLLs
    Unrecorded,   // made after the hooks, but not through a hooked call
    BeforeHooks,  // existed before the hooks were installed
    Count
};
constexpr int kCategoryCount = static_cast<int>(Category::Count);

inline const char* name(Category c)
{
    static const char* const kNames[] = {"game",
                                         "renderer (DXVK, d3d9, Vulkan loader)",
                                         "GPU driver",
                                         "mods (ASI loader, plugins)",
                                         "other (Steam, Social Club, ...)",
                                         "Windows DLL code",
                                         "via Windows DLLs only",
                                         "unrecorded (no hooked call)",
                                         "before hooks"};
    const auto i = static_cast<size_t>(c);
    return i < _countof(kNames) ? kNames[i] : "?";
}

inline const char* shortName(Category c)  // for table columns
{
    static const char* const kNames[] = {"game",    "renderer", "driver",     "mods",     "other",
                                         "windows", "via-win",  "unrecorded", "pre-hooks"};
    const auto i = static_cast<size_t>(c);
    return i < _countof(kNames) ? kNames[i] : "?";
}

// Charged to the render host once rendering moves out of process.
inline bool movable(Category c) { return c == Category::Renderer || c == Category::Driver; }

inline std::wstring lower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

inline std::wstring companyOf(const std::wstring& path)
{
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!size) return {};
    std::vector<BYTE> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return {};
    struct LangCodePage {
        WORD lang, codepage;
    }* tr = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&tr), &len) ||
        len < sizeof *tr)
        return {};
    wchar_t key[64];
    swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\CompanyName", tr->lang, tr->codepage);
    wchar_t* value = nullptr;
    if (!VerQueryValueW(buf.data(), key, reinterpret_cast<void**>(&value), &len) || !value) return {};
    return value;
}

// path: full module path. gameDir: lower-case folder of GTAIV.exe, with a
// trailing backslash. isMain / isSelf: the game exe / AddrSpaceDiag.asi.
inline Category classify(const std::wstring& modulePath, bool isMain, bool isSelf, const std::wstring& gameDir)
{
    const std::wstring path = lower(modulePath);
    const std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
    const bool inGameDir = !gameDir.empty() && path.rfind(gameDir, 0) == 0;

    if (isMain) return Category::Game;
    if (isSelf) return Category::Mods;

    const std::wstring company = lower(companyOf(modulePath));
    if (path.find(L"\\driverstore\\") != std::wstring::npos || company.find(L"advanced micro devices") != std::wstring::npos ||
        company.find(L"nvidia") != std::wstring::npos || company.find(L"intel corporation") != std::wstring::npos)
        return Category::Driver;

    // Vulkan layers (Steam's fossilize, overlays) load into the Vulkan chain,
    // so they'd live in the render host too.
    // dxvk*: DXVK under another name, e.g. dxvk_d3d9.dll behind the proxy.
    if (name == L"vulkan.dll" || name == L"vulkan-1.dll" || name == L"d3d9.dll" || name.rfind(L"vklayer_", 0) == 0 ||
        name.find(L"dxvk") != std::wstring::npos)
        return Category::Renderer;

    if (inGameDir) {
        if (path.rfind(gameDir + L"plugins\\", 0) == 0 || name == L"dinput8.dll" ||
            name.size() > 4 && name.compare(name.size() - 4, 4, L".asi") == 0)
            return Category::Mods;
        return Category::Game;
    }

    // Unreadable version info under \Windows\ is usually WOW64 file-system
    // redirection hiding a 64-bit system file (wow64cpu.dll), so count it too.
    if (path.find(L"\\windows\\") != std::wstring::npos &&
        (company.empty() || company.find(L"microsoft") != std::wstring::npos))
        return Category::System;
    return Category::Other;
}

// Category of a private or mapped allocation from its owner-table entry.
// moduleCategory(base) returns the category of the module at base, or
// Category::Count if no such module is loaded.
template <class ModuleCategory>
Category categoryOfEntry(uint32_t e, ModuleCategory moduleCategory)
{
    if (!(e & tracker::kValid)) return Category::Unrecorded;
    if (e & tracker::kBefore) return Category::BeforeHooks;
    const tracker::Method method = tracker::methodOf(e);
    if (method == tracker::kUnknown || method == tracker::kViaSystem) return Category::ViaSystem;
    const Category c = moduleCategory(tracker::moduleOf(e));
    if (c == Category::Count) return Category::Other;  // module unloaded since
    if (c == Category::System) return Category::ViaSystem;
    return c;
}

}  // namespace modules
