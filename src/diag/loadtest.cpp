// loadtest: load a 32-bit plugin into a throwaway process and keep it alive
// for a while, so its snapshot thread can be tested without starting the game.
//   loadtest.exe <path\to\plugin.asi> [seconds]
//
// After loading, it makes a few known allocations that AddrSpaceDiag's
// attribution should charge to loadtest.exe (category "game", because it's
// the main executable):
//   64 MB VirtualAlloc reserve, 32 MB committed VirtualAlloc,
//   16 MB anonymous section view, 8 MB HeapAlloc (goes straight to the OS).

#include <windows.h>

#include <cstdio>
#include <cwchar>

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::fputs("usage: loadtest <plugin.asi> [seconds]\n", stderr);
        return 2;
    }
    const int seconds = argc > 2 ? _wtoi(argv[2]) : 3;
    HMODULE m = LoadLibraryW(argv[1]);
    if (!m) {
        std::fprintf(stderr, "LoadLibrary failed: error %lu\n", GetLastError());
        return 1;
    }
    Sleep(500);  // let the plugin install its hooks

    void* reserve = VirtualAlloc(nullptr, 64 << 20, MEM_RESERVE, PAGE_NOACCESS);
    void* commit = VirtualAlloc(nullptr, 32 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 16 << 20, nullptr);
    void* view = section ? MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, 0) : nullptr;
    void* heap = HeapAlloc(GetProcessHeap(), 0, 8 << 20);
    std::printf("loaded; test allocations: reserve %p, commit %p, view %p, heap %p; waiting %d s\n", reserve, commit,
                view, heap, seconds);

    Sleep(seconds * 1000);
    return 0;  // exit without FreeLibrary, as the game does
}
