/* SPDX-License-Identifier: GPL-3.0-only
 * A stand-in for the libraries of Apple's Game Porting Toolkit and the program that looks for them (test_d3dmetal.py).
 * The DLLs count in the one Unix library behind all of them, as D3DMetal's do in libd3dshared.dylib. */
#ifdef __APPLE__

#include <stdint.h>
static int32_t count(void *value) { static int calls; *(int *)value = ++calls; return 0; }
__attribute__((visibility("default"))) int32_t (*const __wine_unix_call_funcs[])(void *) = { count };

#else

#include <windows.h>
#include <stdio.h>

#ifdef TOOLKIT_LIBRARY

void **unix_call_address __attribute__((used));
/* A straight branch, as in d3dmetal.c. */
static LONG __attribute__((naked)) unix_call(UINT64 handle, unsigned code, void *value)
{
    __asm__("adrp x16, unix_call_address\n ldr x16, [x16, #:lo12:unix_call_address]\n ldr x16, [x16]\n br x16");
}
__declspec(dllexport) int ready_toolkit(void)
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"), self;
    UINT64 loaded = 0;
    int value = 0;
    unix_call_address = (void *)GetProcAddress(ntdll, "__wine_unix_call_dispatcher_arm64ec");
    LONG (WINAPI *query)(HANDLE, const void *, int, void *, SIZE_T, SIZE_T *) = (void *)GetProcAddress(ntdll, "NtQueryVirtualMemory");
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (const WCHAR *)ready_toolkit, &self);
    if (!unix_call_address || query(GetCurrentProcess(), self, 1000 /* MemoryWineLoadUnixLib */, &loaded, sizeof(loaded), NULL)) return -1;
    return unix_call(loaded, 0, &value) ? -2 : value;
}

#else

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        HMODULE module = LoadLibraryA(argv[i]);
        int (*toolkit)(void) = module ? (void *)GetProcAddress(module, "ready_toolkit") : NULL;
        if (toolkit) printf("LIBRARY %s toolkit %d\n", argv[i], toolkit());
        /* Two Direct3D 10 cores: only DXVK's exports the version. */
        else if (module && GetProcAddress(module, "D3D10CoreCreateDevice") && !GetProcAddress(module, "D3D10CoreGetVersion")) printf("LIBRARY %s wine\n", argv[i]);
        else printf("LIBRARY %s %s\n", argv[i], module ? "other" : "missing");
    }
    fflush(stdout);
    return 0;
}

#endif
#endif
