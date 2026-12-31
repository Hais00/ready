/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

/* /proc/self/maps for a client of the shared kernel: the Linux task that serves
 * it has no mapping of this process. CUDA reads the file to find a free place
 * for its address space. Only this task is described: where it is occupied and
 * how. Neighbours with one protection are one line. */
static void rk_write_maps(FILE *file)
{
    mach_vm_address_t at = 0, begin = 0, end = 0;
    vm_prot_t now = 0;
    for (;;) {
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const bool more = !mach_vm_region(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object);
        if (more && end == at && now == info.protection) { at = end += size; continue; }
        if (end) fprintf(file, "%llx-%llx %c%c%cp 00000000 00:00 0 \n", begin, end, now & VM_PROT_READ ? 'r' : '-',
                         now & VM_PROT_WRITE ? 'w' : '-', now & VM_PROT_EXECUTE ? 'x' : '-');
        if (!more) break;
        begin = at;
        at = end = at + size;
        now = info.protection;
    }
}

static FILE *rk_self_maps(void)
{
    char *text = NULL;
    size_t bytes = 0;
    FILE *file = open_memstream(&text, &bytes);
    if (!file) return NULL;
    rk_write_maps(file);
    const bool whole = !fclose(file) && bytes;
    file = whole ? fmemopen(NULL, bytes + 1, "w+") : NULL; /* it keeps a copy of its own */
    if (file && (fwrite(text, 1, bytes, file) != bytes || fseek(file, 0, SEEK_SET))) { fclose(file); file = NULL; }
    free(text);
    return file;
}
