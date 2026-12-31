// SPDX-License-Identifier: GPL-3.0-only
#include <stdint.h>
#include <windows.h>

typedef int32_t (WINAPI *EnumerateInstanceVersion)(uint32_t *);

int main(void)
{
    HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    if (!loader) return 41;
    EnumerateInstanceVersion version = (EnumerateInstanceVersion)GetProcAddress(loader, "vkEnumerateInstanceVersion");
    if (!version) return 42;
    uint32_t reported = 0;
    int32_t result = version(&reported);
    FreeLibrary(loader);
    return result == 0 && reported >= ((1u << 22) | (1u << 12)) ? 37 : 43;
}
