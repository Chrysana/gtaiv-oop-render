// RenderHost: the 64-bit process that will own DXVK and the GPU driver.
//
// Milestone 3 work. For now it only proves the x64 half of the build works.

#include <cstdio>

static_assert(sizeof(void*) == 8, "RenderHost must be built for x64 (use the x64 preset)");

int main()
{
    std::puts("RenderHost: x64 stub. Nothing to host yet; see ROADMAP.md milestone 3.");
    return 0;
}
