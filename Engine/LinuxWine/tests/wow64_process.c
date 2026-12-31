// SPDX-License-Identifier: GPL-3.0-only
// Build once for Win64 and again for i386. No graphics, services or game files.
#include <stdio.h>
#include <windows.h>
#include <wchar.h>

#ifdef _WIN64
static int check_child(const WCHAR *path)
{
    WCHAR command[MAX_PATH], image[MAX_PATH];
    int written = swprintf(command, ARRAYSIZE(command), L"\"%ls\"", path);
    if (written < 0 || (size_t)written >= ARRAYSIZE(command)) return 23;
    STARTUPINFOW startup = {.cb = sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION process = {0};
    if (!CreateProcessW(path, command, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL,
                        &startup, &process)) return 21;
    DWORD size = ARRAYSIZE(image), code;
    BOOL matches = QueryFullProcessImageNameW(process.hProcess, 0, image, &size) &&
                   size < ARRAYSIZE(image) && !_wcsicmp(image, path);
    DWORD previous = ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    DWORD result = WaitForSingleObject(process.hProcess, 20000);
    BOOL exited = result == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (previous == (DWORD)-1 || !exited || code != 37) return 22;
    return matches ? 0 : 24;
}
#endif

int main(void)
{
#ifdef _WIN64
    DWORD type;
    if (!GetBinaryTypeW(L"C:\\windows\\syswow64\\rundll32.exe", &type) ||
        type != SCS_32BIT_BINARY) return 20;
    int status = check_child(L"Z:\\game\\helper32.exe");
    if (status) return status;
    status = check_child(L"Z:\\game\\helper \u03b1.exe");
    if (status) return status;
    fprintf(stderr, "READY_LINUX_WOW64 rundll32=1 child32=1 exit=37 unicode=1 child_path=1\n");
    return 0;
#else
    BOOL wow = FALSE;
    if (sizeof(void *) != 4 || !IsWow64Process(GetCurrentProcess(), &wow)) return 31;
    return wow ? 37 : 32;
#endif
}
