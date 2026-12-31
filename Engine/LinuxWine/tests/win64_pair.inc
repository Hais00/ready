// SPDX-License-Identifier: GPL-3.0-only
// Only build controlled sibling fixtures. No global process list,
// inherited handles, shell invocation or executable-based GPU policy.
#include <stdlib.h>
static int finish(PROCESS_INFORMATION *p)
{
    DWORD result = 1;
    DWORD waited = WaitForSingleObject(p->hProcess, 90000);
    int ok = waited == WAIT_OBJECT_0 && GetExitCodeProcess(p->hProcess, &result);
    CloseHandle(p->hProcess);
    printf("READY_PAIR closed=%lu status=%lu wait=%lu\n", p->dwProcessId, result, waited);
    fflush(stdout);
    return ok && !result;
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    const int sequential = !strcmp(argv[1], "serial");
    const int detach = !strcmp(argv[1], "detach");
    const int graphics = !strcmp(argv[2], "graphics");
    if ((!sequential && !detach && strcmp(argv[1], "parallel")) ||
        (!graphics && strcmp(argv[2], "cpu"))) return 3;
    WCHAR image[1024], line[1152];
    DWORD n = GetModuleFileNameW(NULL, image, ARRAYSIZE(image));
    if (!n || n >= ARRAYSIZE(image)) return 4;
    WCHAR *name = wcsrchr(image, '\\');
    if (!name || name - image > 980) return 5;
    PROCESS_INFORMATION process[2] = {0};
    DWORD self = GetCurrentProcessId();
    for (unsigned i = 0; i < 2; ++i) {
        wcscpy(name + 1, graphics ? (i ? L"direct12.exe" : L"direct11.exe") : L"pair_cpu.exe");
        int length = swprintf(line, ARRAYSIZE(line), L"\"%ls\" %lu %u %u", image, self, i, !sequential);
        if (length <= 0 || (size_t)length >= ARRAYSIZE(line)) return 6;
        STARTUPINFOW start = {.cb = sizeof(start)};
        if (!CreateProcessW(image, line, NULL, NULL, FALSE, 0, NULL, NULL, &start, process + i)) {
            fprintf(stderr, "READY_PAIR create_error=%lu slot=%u\n", GetLastError(), i);
            if (i && !sequential) finish(process);
            return 7;
        }
        CloseHandle(process[i].hThread);
        printf("READY_PAIR parent=%lu child=%lu slot=%u\n", self, process[i].dwProcessId, i);
        fflush(stdout);
        if (self == process[i].dwProcessId) return 8;
        if (sequential && !finish(process + i)) return 9;
    }
    if (detach) {
        CloseHandle(process[0].hProcess);
        CloseHandle(process[1].hProcess);
    } else if (!sequential) {
        int ok = finish(process);
        if (!finish(process + 1) || !ok) return 10;
    }
    printf("READY_PAIR parent_done=1 detached=%d\n", detach);
    return 0;
}
