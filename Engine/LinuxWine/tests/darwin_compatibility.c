// SPDX-License-Identifier: GPL-3.0-only
#include <windows.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
#if defined(__aarch64__)
    const char *cpu = "arm64";
#elif defined(__x86_64__)
    const char *cpu = "x64";
#else
#error "unexpected test architecture"
#endif
    SYSTEM_INFO host;
    GetSystemInfo(&host);
    if (argc != 3 || strcmp(argv[1], "two words") || strcmp(argv[2], "a$b")) return 21;
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!event || !SetEvent(event) || WaitForSingleObject(event, 1000) != WAIT_OBJECT_0) return 22;
    CloseHandle(event);
    volatile DWORD *words = VirtualAlloc(NULL, 3 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!words) return 23;
    words[0] = 0x52445931;
    words[1024] = words[0] + 1;
    words[2048] = words[1024] + 1;
    const DWORD value = words[2048];
    if (!VirtualFree((void *)words, 0, MEM_RELEASE) || value != 0x52445933) return 24;
    printf("READY_DARWIN_PROBE cpu=%s page=%lu event=1 memory=%08lx args=1\n", cpu, host.dwPageSize, value);
    fflush(stdout);
    return host.dwPageSize == 4096 ? 0 : 25;
}
