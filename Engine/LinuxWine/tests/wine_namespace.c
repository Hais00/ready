// SPDX-License-Identifier: GPL-3.0-only
// An account-free check that independently started Wine clients see the
// same named NT object, including its initial contents and both process IDs.
#include <windows.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 3 || strlen(argv[2]) != 32 || strspn(argv[2], "0123456789abcdef") != 32) return 1;
    const int first = !strcmp(argv[1], "first");
    const int late = !strcmp(argv[1], "late");
    const int close = !strcmp(argv[1], "close");
    const int cancel = !strcmp(argv[1], "cancel");
    if (!strcmp(argv[1], "launcher") || cancel) {
        STARTUPINFOA startup = {.cb = sizeof(startup)};
        PROCESS_INFORMATION process = {0};
        char command[96];
        snprintf(command, sizeof(command), "Z:\\game\\namespace.exe %s %s", cancel ? "close" : "late", argv[2]);
        if (!CreateProcessA("Z:\\game\\namespace.exe", command, NULL, NULL, FALSE, 0,
                            NULL, NULL, &startup, &process)) return 7;
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return 0;
    }
    if (!first && !late && !close && strcmp(argv[1], "second")) return 2;
    char name[96], section[96];
    snprintf(name, sizeof(name), "Local\\ReadyTestEvent%s", argv[2]);
    snprintf(section, sizeof(section), "Local\\ReadyTestSection%s", argv[2]);
    HANDLE event = first ? CreateEventA(NULL, TRUE, FALSE, name) : OpenEventA(EVENT_MODIFY_STATE, FALSE, name);
    if (!event || (first && GetLastError() == ERROR_ALREADY_EXISTS)) return 3;
    HANDLE memory = first ? CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, section)
                          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, section);
    if (!memory || (first && GetLastError() == ERROR_ALREADY_EXISTS)) return 4;
    volatile DWORD *words = MapViewOfFile(memory, FILE_MAP_ALL_ACCESS, 0, 0, 4096);
    if (!words) return 5;
    const DWORD pid = GetCurrentProcessId();
    int ok;
    if (first) {
        words[0] = pid;
        words[1] = 0;
        words[2] = 0x52445931;
        words[3] = 0;
        words[4] = 0;
        MemoryBarrier();
        puts("READY_WINE_NAMESPACE waiting=1");
        fflush(stdout);
        ok = WaitForSingleObject(event, 45000) == WAIT_OBJECT_0 && words[2] == 0x52445932 &&
             words[1] && words[1] != pid && words[3] && words[3] != words[1] && words[4] == 1;
    } else if (close) {
        Sleep(500);
        if (!words[3] || words[4]) return 9;
        words[4] = 1;
        MemoryBarrier();
        HANDLE marker = CreateFileA("Z:\\home\\close-request", GENERIC_WRITE, FILE_SHARE_READ,
                                    NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (marker == INVALID_HANDLE_VALUE) return 10;
        CloseHandle(marker);
        Sleep(12000);
        words[4] = 2;  // Missed the cancellation request.
        return 11;
    } else if (late) {
        // The launcher has exited. Cross the old five-second retirement
        // limit while the independent provider still owns wineserver.
        Sleep(6200);
        if (!words[0] || words[1] || words[2] != 0x52445931 || words[3]) return 8;
        words[3] = pid;
        MemoryBarrier();
        return 0;
    } else {
        ok = words[0] && words[0] != pid && !words[1] && words[2] == 0x52445931 &&
             words[3] && words[3] != pid && words[4] == 1;
        if (ok) {
            words[1] = pid;
            words[2]++;
            MemoryBarrier();
            ok = SetEvent(event);
        }
    }
    printf("READY_WINE_NAMESPACE first=%d shared=%d pid=%lu\n", first, !!ok, (unsigned long)pid);
    fflush(stdout);
    UnmapViewOfFile((const void *)words);
    CloseHandle(memory);
    CloseHandle(event);
    return ok ? 0 : 6;
}
