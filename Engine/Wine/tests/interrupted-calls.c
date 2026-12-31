// SPDX-License-Identifier: GPL-3.0-only
// What Wine's protected sections cost, and whether they stay whole when a thread is stopped inside one.
//   interrupted-calls.exe cost | stress SECONDS [keep] [read] | exit      keep: no TerminateThread, read: no SetThreadContext
// cost: one line per kind of call. stress: threads that query, allocate, protect, duplicate handles, wait and raise
// exceptions, while the main thread suspends, reads, rewrites, resumes and terminates them and uses the same locks
// itself: a thread stopped with a lock in its hands blocks the main thread for ever (the caller sets the time limit).
// x86_64-w64-mingw32-clang -O2 interrupted-calls.c -o interrupted-calls.exe, and aarch64-w64-mingw32-clang for ARM64
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static double now(void) { LARGE_INTEGER a, b; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&b); return (double)a.QuadPart / b.QuadPart; }

static __thread volatile LONG caught;
static LONG CALLBACK handler(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode == 0xe0001234) { ++caught; return EXCEPTION_CONTINUE_EXECUTION; }
    return EXCEPTION_CONTINUE_SEARCH;
}

static char *page; static HANDLE event_handle, process;
static void once(int kind, int i)
{
    MEMORY_BASIC_INFORMATION m; DWORD o; HANDLE h;
    switch (kind) {
    case 0: VirtualQuery(page, &m, sizeof m); break;
    case 1: VirtualProtect(page, 4096, i & 1 ? PAGE_READONLY : PAGE_READWRITE, &o); break;
    case 2: { char *p = VirtualAlloc(0, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (p) VirtualFree(p, 0, MEM_RELEASE); break; }
    case 3: if (DuplicateHandle(process, event_handle, process, &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) CloseHandle(h); break;
    case 4: WaitForSingleObject(process, 0); break;
    case 5: RaiseException(0xe0001234, 0, 0, 0); break;
    case 6: SetEvent(event_handle); break;
    }
}
static const char *const names[] = {"VirtualQuery", "VirtualProtect", "VirtualAlloc + VirtualFree", "DuplicateHandle + CloseHandle",
                                    "wait on a process", "exception, continued", "SetEvent"};

static int cost(void)
{
    for (int kind = 0; kind < 7; ++kind) {
        double best = 1e9; const int n = kind == 5 ? 4000 : 20000;
        for (int r = 0; r < 9; ++r) {
            const double t = now();
            for (int i = 0; i < n; ++i) once(kind, i);
            const double each = (now() - t) * 1e9 / n; if (each < best) best = each;
        }
        printf("%-30s %8.0f ns\n", names[kind], best);
    }
    return 0;
}

typedef struct { HANDLE thread; volatile LONG rounds, stop, wrong; int seed; } worker;
static DWORD WINAPI work(void *argument)
{
    worker *w = argument; unsigned x = 2463534242u + w->seed * 7919u; MEMORY_BASIC_INFORMATION m; DWORD o; HANDLE h;
    char *own = VirtualAlloc(0, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!own) { w->wrong = 1; return 0; }
    while (!w->stop) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        char *at = own + (x % 250) * 4096;
        switch (x >> 28) {
        case 0: case 1: { char *p = VirtualAlloc(0, 65536 * (1 + (x & 7)), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (p) { p[4096] = 1; VirtualFree(p, 0, MEM_RELEASE); } else w->wrong = 2; break; }
        case 2: case 3:
            if (!VirtualProtect(at, 8192, PAGE_READONLY, &o)) w->wrong = 3;
            if (!VirtualQuery(at, &m, sizeof m) || m.Protect != PAGE_READONLY || m.BaseAddress != at) w->wrong = 4;
            if (!VirtualProtect(at, 8192, PAGE_READWRITE, &o) || o != PAGE_READONLY) w->wrong = 5;
            at[100] = 1; break;
        case 4: case 5: if (!DuplicateHandle(process, event_handle, process, &h, 0, FALSE, DUPLICATE_SAME_ACCESS) || !CloseHandle(h)) w->wrong = 6; break;
        case 6: if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT) w->wrong = 7; break;
        case 7: { const LONG before = caught; RaiseException(0xe0001234, 0, 0, 0); if (caught != before + 1) w->wrong = 8; break; }
        case 8: if (WaitForSingleObject(event_handle, 1) == WAIT_FAILED) w->wrong = 9; break;
        case 9: SetEvent(event_handle); break;
        default: if (!VirtualQuery(at, &m, sizeof m) || m.State != MEM_COMMIT) w->wrong = 10; break;
        }
        InterlockedIncrement(&w->rounds);
    }
    VirtualFree(own, 0, MEM_RELEASE); return 0;
}

static int stress(double seconds, int terminate, int rewrite)
{
    enum { N = 6 }; static worker w[N]; unsigned long suspended = 0, rewritten = 0, terminated = 0; int seed = 0, wrong = 0; unsigned x = 88675123u;
    for (int i = 0; i < N; ++i) { w[i].seed = ++seed; w[i].thread = CreateThread(0, 0, work, &w[i], 0, 0); }
    const double begin = now(); double shown = begin; long long rounds = 0;
    while (now() - begin < seconds && !wrong) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5; worker *t = &w[x % N]; CONTEXT c;
        if (SuspendThread(t->thread) == (DWORD)-1) { wrong = 20; break; }
        ++suspended; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
        if (!GetThreadContext(t->thread, &c)) { wrong = 21; break; }
        // The locks a stopped thread must not hold: address space, descriptor cache.
        char *p = VirtualAlloc(0, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); if (!p) { wrong = 22; break; }
        VirtualFree(p, 0, MEM_RELEASE); once(3, 0);
        const LONG still = t->rounds; if (!(x & 0xf00)) { SwitchToThread(); if (t->rounds != still) { wrong = 23; break; } }
        if (rewrite && !(x & 0x7000)) { if (!SetThreadContext(t->thread, &c)) { wrong = 24; break; } ++rewritten; }
        if (ResumeThread(t->thread) == (DWORD)-1) { wrong = 25; break; }
        if (terminate && !(x & 0x1ff0000)) {
            TerminateThread(t->thread, 0);
            if (WaitForSingleObject(t->thread, 20000) != WAIT_OBJECT_0) { wrong = 26; break; }
            ++terminated; CloseHandle(t->thread); rounds += t->rounds; if (t->wrong) wrong = t->wrong;
            memset(t, 0, sizeof *t); t->seed = ++seed; t->thread = CreateThread(0, 0, work, t, 0, 0); if (!t->thread) { wrong = 27; break; }
        }
        for (int i = 0; i < N; ++i) if (w[i].wrong) wrong = w[i].wrong;
        if (now() - shown > 5) { shown = now(); printf("  %3.0f s: %lu stops\n", shown - begin, suspended); fflush(stdout); }
    }
    for (int i = 0; i < N; ++i) w[i].stop = 1;
    for (int i = 0; i < N; ++i) { if (WaitForSingleObject(w[i].thread, 20000) != WAIT_OBJECT_0 && !wrong) wrong = 30 + i; rounds += w[i].rounds; }
    printf("stress: %lu stops, %lu contexts rewritten, %lu threads terminated, %lld rounds, result %d\n", suspended, rewritten, terminated, rounds, wrong);
    return wrong;
}

int main(int count, char **args)
{
    AddVectoredExceptionHandler(1, handler);
    page = VirtualAlloc(0, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); event_handle = CreateEventA(0, FALSE, FALSE, 0);
    DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &process, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (count > 1 && !strcmp(args[1], "cost")) return cost();
    if (count > 2 && !strcmp(args[1], "stress")) {
        int terminate = 1, rewrite = 1;
        for (int i = 3; i < count; ++i) { if (!strcmp(args[i], "keep")) terminate = 0; else if (!strcmp(args[i], "read")) rewrite = 0; }
        return stress(atof(args[2]), terminate, rewrite);
    }
    if (count > 1 && !strcmp(args[1], "exit")) { // the process ends while its threads are inside protected sections
        static worker w[8]; for (int i = 0; i < 8; ++i) { w[i].seed = i + 1; CreateThread(0, 0, work, &w[i], 0, 0); }
        Sleep(200); printf("exit\n"); fflush(stdout); ExitProcess(37);
    }
    fprintf(stderr, "interrupted-calls.exe cost | stress SECONDS [keep] [read] | exit\n"); return 2;
}
