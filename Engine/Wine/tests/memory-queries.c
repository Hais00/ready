// SPDX-License-Identifier: GPL-3.0-only
// VirtualQuery with patches/0011: cost by size of the region, with changes in between and with four threads, and a
// hash of the answers to random queries between random commits, decommits and protections. The sequence has a fixed
// seed: the hash of a patched Wine must equal that of an unpatched one (874047ce2a14768b on Wine 12.0-rc1).
// x86_64-w64-mingw32-clang -O2 memory-queries.c -o memory-queries.exe, and aarch64-w64-mingw32-clang: only the ARM64
// program shows the wrong answer of the original patch in the first line, FEX changes a protection of its own meanwhile.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
static double now(void) { LARGE_INTEGER a, b; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&b); return (double)a.QuadPart * 1e9 / b.QuadPart; }
static uint64_t seed = 88172645463325252ull;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; return seed ^= seed << 17; }
static double ask(char *p, size_t step, int span, int n)
{
    MEMORY_BASIC_INFORMATION m; double best = 1e30;
    for (int r = 0; r < 7; ++r) {
        double t = now();
        for (int i = 0; i < n; ++i) VirtualQuery(p + (i % span) * step, &m, sizeof m);
        t = (now() - t) / n; if (t < best) best = t;
    }
    return best;
}
static char *shared; static volatile LONG go; static int changes;
static DWORD WINAPI worker(void *a)
{
    MEMORY_BASIC_INFORMATION m; DWORD o; char *own = VirtualAlloc(0, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    while (!go) YieldProcessor();
    for (int i = 0; i < 40000; ++i) {
        VirtualQuery(shared + (i & 255) * 4096, &m, sizeof m);
        if (changes && !(i & 15)) VirtualProtect(own, 4096, i & 16 ? PAGE_READONLY : PAGE_READWRITE, &o);
    }
    return 0;
}
// A section that takes the place of a queried placeholder: its committed size is known to the server only.
static const char *section_over_placeholder(void)
{
    typedef void *(WINAPI *alloc2)(HANDLE, void *, SIZE_T, ULONG, ULONG, void *, ULONG);
    typedef void *(WINAPI *map3)(HANDLE, HANDLE, void *, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
    HMODULE base = GetModuleHandleA("kernelbase.dll"); MEMORY_BASIC_INFORMATION m;
    alloc2 reserve = (alloc2)(void *)GetProcAddress(base, "VirtualAlloc2"); map3 map = (map3)(void *)GetProcAddress(base, "MapViewOfFile3");
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, 0, PAGE_READWRITE | SEC_RESERVE, 0, 1 << 20, 0);
    char *first = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0);
    if (!reserve || !map || !first || !VirtualAlloc(first, 65536, MEM_COMMIT, PAGE_READWRITE)) return "not available";
    char *hole = reserve(GetCurrentProcess(), 0, 1 << 20, MEM_RESERVE | 0x40000 /* MEM_RESERVE_PLACEHOLDER */, PAGE_NOACCESS, 0, 0);
    if (!hole || !VirtualQuery(hole, &m, sizeof m) || m.State != MEM_RESERVE) return "no placeholder";
    if (map(h, GetCurrentProcess(), hole, 0, 1 << 20, 0x4000 /* MEM_REPLACE_PLACEHOLDER */, PAGE_READWRITE, 0, 0) != hole) return "not replaced";
    if (!VirtualQuery(hole, &m, sizeof m) || m.State != MEM_COMMIT || m.RegionSize != 65536) return "WRONG";
    if (!VirtualAlloc(first + 65536, 65536, MEM_COMMIT, PAGE_READWRITE)) return "no second commit"; // seen through the other view
    if (!VirtualQuery(hole, &m, sizeof m) || m.State != MEM_COMMIT || m.RegionSize != 131072) return "WRONG after a commit";
    return "right";
}
int main(void)
{
    printf("section over a placeholder: %s\n", section_over_placeholder());
    static const size_t kb[] = {64, 1024, 16384, 262144, 1048576, 4194304}; MEMORY_BASIC_INFORMATION m; DWORD o;
    for (int i = 0; i < 6; ++i) {
        char *p = VirtualAlloc(0, kb[i] * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) { printf("%zu KB: no memory\n", kb[i]); continue; }
        printf("region %8zu KB: %9.0f ns per query", kb[i], ask(p, 4096, 16, kb[i] > 100000 ? 2000 : 50000));
        char *q = VirtualAlloc(0, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); double t = now();
        for (int k = 0; k < 2000; ++k) { VirtualProtect(q, 4096, k & 1 ? PAGE_READWRITE : PAGE_READONLY, &o); VirtualQuery(p, &m, sizeof m); }
        printf(" | %9.0f ns with a change elsewhere before each (change included)\n", (now() - t) / 2000);
        VirtualFree(q, 0, MEM_RELEASE); VirtualFree(p, 0, MEM_RELEASE);
    }
    shared = VirtualAlloc(0, 64 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    for (changes = 0; changes < 2; ++changes) {
        HANDLE h[4]; go = 0;
        for (int i = 0; i < 4; ++i) h[i] = CreateThread(0, 0, worker, 0, 0, 0);
        Sleep(50); double t = now(); go = 1; WaitForMultipleObjects(4, h, TRUE, INFINITE);
        printf("4 threads, 64 MB%s: %.0f ns per query and thread\n", changes ? ", a change every 16" : "", (now() - t) / 40000);
    }
    enum { P = 4096 }; char *a = VirtualAlloc(0, P * 4096ull, MEM_RESERVE, PAGE_READWRITE); uint64_t h = 1469598103934665603ull;
    static const DWORD prot[] = {PAGE_READWRITE, PAGE_READONLY, PAGE_NOACCESS, PAGE_EXECUTE_READ, PAGE_READWRITE | PAGE_GUARD};
#define MIX(v) (h = (h ^ (uint64_t)(v)) * 1099511628211ull)
    for (int i = 0; i < 200000; ++i) {
        size_t at = rnd() % P, n = 1 + rnd() % 64; if (at + n > P) n = P - at;
        char *p = a + at * 4096;
        switch (rnd() % 12) {
        case 0: case 1: VirtualAlloc(p, n * 4096, MEM_COMMIT, prot[rnd() % 5]); break;
        case 2: VirtualFree(p, n * 4096, MEM_DECOMMIT); break;
        case 3: VirtualProtect(p, n * 4096, prot[rnd() % 5], &o); break;
        case 4: {
            size_t s = 65536 * (1 + rnd() % 8); DWORD kind = MEM_RESERVE | (rnd() & 1 ? MEM_COMMIT : 0), pr = prot[rnd() % 3];
            char *t = VirtualAlloc(0, s, kind, pr); if (!t) { MIX(1); break; }
            VirtualQuery(t + 4096, &m, sizeof m); MIX(m.RegionSize); MIX(m.State); MIX(m.Protect); VirtualFree(t, 0, MEM_RELEASE); break; }
        default:
            for (int k = 0; k < 3; ++k) {
                char *w = a + (at + k * (rnd() % 5)) % P * 4096;
                VirtualQuery(w, &m, sizeof m); MIX(m.RegionSize); MIX((char *)m.BaseAddress - a); MIX(m.State); MIX(m.Protect); MIX(m.AllocationProtect); MIX(m.Type);
            }
        }
    }
    printf("answers %016llx\n", (unsigned long long)h); return 0;
}
