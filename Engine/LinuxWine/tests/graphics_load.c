/* SPDX-License-Identifier: GPL-3.0-only */
/* Inspect the PE headers of this fixture's own modules. No device creation. */
#include <windows.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        HMODULE module = LoadLibraryA(argv[i]);
        if (!module) {
            fprintf(stderr, "READY_GRAPHICS_LOAD failed=%s error=%lu\n", argv[i], GetLastError());
            return 1;
        }
        const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)module;
        const IMAGE_NT_HEADERS *image = (const IMAGE_NT_HEADERS *)((const BYTE *)dos + dos->e_lfanew);
        printf("READY_GRAPHICS_LOAD arch=%d dll=%s image=%lu code=%lu timestamp=%lu\n",
               (int)(8 * sizeof(void *)), argv[i], image->OptionalHeader.SizeOfImage,
               image->OptionalHeader.SizeOfCode, image->FileHeader.TimeDateStamp);
    }
    return 0;
}
