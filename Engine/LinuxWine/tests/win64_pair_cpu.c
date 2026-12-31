// SPDX-License-Identifier: GPL-3.0-only
// Independent Win64 CPU rendezvous. No graphics, network or host API.
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <stdlib.h>
#include <stdint.h>

int main(int argc, char **argv)
{
    if (argc != 4) return 40;
    const DWORD parent = strtoul(argv[1], NULL, 10);
    const unsigned slot = (unsigned)strtoul(argv[2], NULL, 10);
    const unsigned parallel = (unsigned)strtoul(argv[3], NULL, 10);
    const DWORD pid = GetCurrentProcessId();
    if (!parent || pid == parent || slot > 1 || parallel > 1) return 41;
    if (parallel) {
        HANDLE events[2];
        for (unsigned i = 0; i < 2; ++i) {
            WCHAR name[96];
            swprintf(name, ARRAYSIZE(name), L"Local\\ReadySyntheticPair_%lu_%u", parent, i);
            events[i] = CreateEventW(NULL, TRUE, FALSE, name);
            if (!events[i]) return 42;
        }
        int ok = SetEvent(events[slot]) && WaitForSingleObject(events[1-slot], 15000) == WAIT_OBJECT_0;
        CloseHandle(events[0]);
        CloseHandle(events[1]);
        if (!ok) return 43;
    }
    uint32_t hash = 0x52445931u + slot;
    for (uint32_t i = 0; i < 120; ++i) hash = (hash ^ i) * 16777619u;
    WCHAR target[1024];
    DWORD n = GetModuleFileNameW(NULL, target, ARRAYSIZE(target));
    if (!n || n >= ARRAYSIZE(target)) return 44;
    WCHAR *tail = wcsrchr(target, '\\');
    if (!tail || tail - target > 980) return 45;
    swprintf(tail + 1, 39, L"proof-%lu-%u.txt", parent, slot);
    HANDLE file = CreateFileW(target, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 46;
    char data[160];
    int length = snprintf(data, sizeof(data), "%lu %lu %u %u %08x\n", parent, pid, slot, parallel, hash);
    DWORD written = 0;
    int ok = length > 0 && length < (int)sizeof(data) &&
        WriteFile(file, data, (DWORD)length, &written, NULL) && (int)written == length;
    CloseHandle(file);
    return ok ? 0 : 47;
}
