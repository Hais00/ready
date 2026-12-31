// SPDX-License-Identifier: GPL-3.0-only
// Ordinary Windows process creation. The child is another local test PE.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#ifdef READY_LAB_PAIR
#include "win64_pair.inc"
#else
int main(int argc, char **argv)
{
    if (argc != 3 || strcmp(argv[1], "two words") || strcmp(argv[2], "a$b")) return 21;
    STARTUPINFOW start = {.cb = sizeof(start)};
    PROCESS_INFORMATION process = {0};
    WCHAR image[1024], child[1100];
    DWORD length = GetModuleFileNameW(NULL, image, ARRAYSIZE(image));
    if (length < 3 || length >= ARRAYSIZE(image) || image[1] != ':') return 25;
    if (image[0] != 'Z' && image[0] != 'z') {
        // A game on a second volume must be addressable by both the DOS
        // filename and the NT path of the file actually opened by Windows.
        WCHAR final[1024], processName[1024];
        HANDLE file = CreateFileW(image, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) return 26;
        DWORD count = GetFinalPathNameByHandleW(file, final, ARRAYSIZE(final), VOLUME_NAME_NT);
        CloseHandle(file);
        DWORD capacity = ARRAYSIZE(processName);
        if (!count || count >= ARRAYSIZE(final) ||
            !QueryFullProcessImageNameW(GetCurrentProcess(), PROCESS_NAME_NATIVE, processName, &capacity) ||
            _wcsicmp(final, processName)) return 27;
        puts("READY_WIN64_CHILD volume-path=verified");
    }
    WCHAR *name = wcsrchr(image, '\\');
    if (!name || (size_t)(name + 1 - image) + ARRAYSIZE(L"draw.exe") > ARRAYSIZE(image)) return 28;
    wcscpy(name + 1, L"draw.exe");
    int n = swprintf(child, ARRAYSIZE(child), L"\"%ls\" \"two words\" a$b", image);
    if (n <= 0 || (size_t)n >= ARRAYSIZE(child)) return 29;
    if (!CreateProcessW(image, child, NULL, NULL, FALSE, 0, NULL, NULL, &start, &process)) {
        fprintf(stderr, "READY_WIN64_CHILD launch-error=%lu\n", GetLastError());
        return 22;
    }
    CloseHandle(process.hThread);
    DWORD parent = GetCurrentProcessId();
    printf("READY_WIN64_CHILD parent=%lu child=%lu\n", parent, process.dwProcessId);
    fflush(stdout);
#ifdef READY_DETACH
    CloseHandle(process.hProcess);
    puts("READY_WIN64_CHILD detached=1");
    return parent == process.dwProcessId ? 24 : 0;
#else
    DWORD status = 23;
    int ok = parent != process.dwProcessId && WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
             GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hProcess);
    printf("READY_WIN64_CHILD exit=%lu\n", status);
    return ok ? (int)status : 24;
#endif
}
#endif
