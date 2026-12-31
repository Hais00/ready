/* SPDX-License-Identifier: MIT
 * Isolated host mappings for native AArch64 Linux module code and data.
 * Code is written while RW, then changed to RX before module init. No JIT,
 * CPU translation, VM, or Hypervisor API is involved.
 */
#include "ready_driver_memory.h"
#include "ready_module_placement.h"
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LKL_EXEC_MAGIC UINT64_C(0x4c4b4c455845434d)
enum exec_mapping { EXEC_ANONYMOUS, EXEC_ARENA, EXEC_MODULE_DATA };
struct exec_header { uint64_t magic; size_t mapping_size; enum exec_mapping kind; };
static mach_vm_address_t code_arena;
static size_t code_arena_size;
static size_t code_arena_used;
static struct ready_module_reserve module_data;
static pthread_mutex_t module_data_lock = PTHREAD_MUTEX_INITIALIZER;
struct large_mapping { void *address; size_t bytes; struct large_mapping *next; };
static struct large_mapping *large_mappings;
static pthread_mutex_t large_lock = PTHREAD_MUTEX_INITIALIZER;
extern int lkl_start_kernel(const char *command_line, ...);

void *lkl_host_large_alloc(unsigned long bytes)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page || bytes > SIZE_MAX - page) return NULL;
    size_t rounded = ((size_t)bytes + page - 1) & ~(page - 1);
    void *address = mmap(NULL, rounded, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
    if (address == MAP_FAILED) return NULL;
    struct large_mapping *record = malloc(sizeof(*record));
    if (!record) { munmap(address, rounded); return NULL; }
    *record = (struct large_mapping){address, rounded, NULL};
    pthread_mutex_lock(&large_lock);
    record->next = large_mappings;
    large_mappings = record;
    pthread_mutex_unlock(&large_lock);
    fprintf(stderr, "HOST_LARGE_ALLOC address=%p bytes=%lu\n", address, bytes);
    return address;
}

int lkl_host_large_free(const void *address)
{
    pthread_mutex_lock(&large_lock);
    struct large_mapping **cursor = &large_mappings;
    while (*cursor && (*cursor)->address != address) cursor = &(*cursor)->next;
    struct large_mapping *record = *cursor;
    if (record) *cursor = record->next;
    pthread_mutex_unlock(&large_lock);
    if (!record) return 0;
    if (munmap(record->address, record->bytes) != 0) perror("HOST_LARGE_FREE");
    free(record);
    return 1;
}
extern void lkl_linux_snprintf(void);
extern void lkl_linux_printk(void);
extern void lkl_linux_dev_info(void);
extern void lkl_linux_dev_printk_emit(void);
extern void lkl_linux_seq_printf(void);
extern void lkl_linux_trace_event_printf(void);
extern void lkl_linux_vsnprintf(void);
extern void lkl_linux_vprintk(void);
extern void lkl_linux_kvasprintf(void);
struct lkl_kernel_symbol { uintptr_t value; const char *name; const char *namespace; };
extern struct lkl_kernel_symbol __start___ksymtab[], __stop___ksymtab[];
extern struct lkl_kernel_symbol __start___ksymtab_gpl[], __stop___ksymtab_gpl[];
__attribute__((weak)) const char *const lkl_module_branch_symbols[] = {NULL};
__attribute__((weak)) const size_t lkl_module_branch_symbol_count = 0;

static int prepare_branch_veneers(size_t page)
{
    /* 16 bytes per veneer, as many host pages as they need. */
    const size_t veneer_bytes = (lkl_module_branch_symbol_count * 16 + page - 1) / page * page;
    if (!veneer_bytes || veneer_bytes > code_arena_size / 4) {
        fprintf(stderr, "HOST_EXEC_VENEER count=%zu does not fit\n", lkl_module_branch_symbol_count);
        return -1;
    }
    for (size_t i = 0; i < lkl_module_branch_symbol_count; ++i) {
        const char *name = lkl_module_branch_symbols[i];
        struct lkl_kernel_symbol *symbol = NULL;
        struct lkl_kernel_symbol *starts[] = {__start___ksymtab, __start___ksymtab_gpl};
        struct lkl_kernel_symbol *stops[] = {__stop___ksymtab, __stop___ksymtab_gpl};
        for (unsigned group = 0; group < 2 && !symbol; ++group)
            for (struct lkl_kernel_symbol *entry = starts[group]; entry < stops[group]; ++entry)
                if (strcmp(entry->name, name) == 0) { symbol = entry; break; }
        if (!symbol) { fprintf(stderr, "HOST_EXEC_VENEER missing symbol %s\n", name); return -1; }
        if (strcmp(name, "snprintf") == 0) symbol->value = (uintptr_t)&lkl_linux_snprintf;
        else if (strcmp(name, "_printk") == 0) symbol->value = (uintptr_t)&lkl_linux_printk;
        else if (strcmp(name, "_dev_info") == 0) symbol->value = (uintptr_t)&lkl_linux_dev_info;
        else if (strcmp(name, "dev_printk_emit") == 0) symbol->value = (uintptr_t)&lkl_linux_dev_printk_emit;
        else if (strcmp(name, "seq_printf") == 0) symbol->value = (uintptr_t)&lkl_linux_seq_printf;
        else if (strcmp(name, "trace_event_printf") == 0) symbol->value = (uintptr_t)&lkl_linux_trace_event_printf;
        else if (strcmp(name, "vsnprintf") == 0) symbol->value = (uintptr_t)&lkl_linux_vsnprintf;
        else if (strcmp(name, "vprintk") == 0) symbol->value = (uintptr_t)&lkl_linux_vprintk;
        else if (strcmp(name, "kvasprintf") == 0) symbol->value = (uintptr_t)&lkl_linux_kvasprintf;
        unsigned char *stub = (unsigned char *)(uintptr_t)code_arena + i * 16;
        uint32_t ldr_literal_x16 = UINT32_C(0x58000050);
        uint32_t branch_x16 = UINT32_C(0xd61f0200);
        memcpy(stub, &ldr_literal_x16, 4);
        memcpy(stub + 4, &branch_x16, 4);
        memcpy(stub + 8, &symbol->value, 8);
        symbol->value = (uintptr_t)stub;
    }
    __builtin___clear_cache((char *)(uintptr_t)code_arena,
                            (char *)(uintptr_t)code_arena + veneer_bytes);
    if (mprotect((void *)(uintptr_t)code_arena, veneer_bytes, PROT_READ | PROT_EXEC) != 0) {
        perror("HOST_EXEC_VENEER mprotect");
        return -1;
    }
    code_arena_used = veneer_bytes;
    fprintf(stderr, "HOST_EXEC_VENEERS count=%zu bytes=%zu\n",
            lkl_module_branch_symbol_count, veneer_bytes);
    return 0;
}

void lkl_host_execmem_release_arena(void);

int lkl_host_execmem_reserve_near(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    uintptr_t anchor = (uintptr_t)&lkl_start_kernel;
    const size_t capacity = 16 * 1024 * 1024;
    if (code_arena) return 0;
    /* Module calls into the kernel go through the absolute veneers below;
     * module ADRP references to kernel data reach +-4 GiB. Search outward
     * from the kernel, after it first, then before it. */
    code_arena = ready_module_reserve_group(anchor, page, capacity, &module_data);
    if (!code_arena) {
        fprintf(stderr, "HOST_EXEC_ARENA unavailable near 0x%llx\n", (unsigned long long)anchor);
        return -1;
    }
    code_arena_size = capacity;
    fprintf(stderr, "HOST_EXEC_ARENA base=0x%llx bytes=%zu anchor=0x%llx data_reserve=%llu failed_before=%u\n",
            (unsigned long long)code_arena, capacity, (unsigned long long)anchor,
            (unsigned long long)module_data.remaining, module_data.failed);
    int status = prepare_branch_veneers(page);
    if (status) lkl_host_execmem_release_arena();
    return status;
}

/* True for addresses of Linux module code (the executable arena). */
int lkl_host_execmem_contains(unsigned long address)
{
    return code_arena && address >= code_arena && address - code_arena < code_arena_size;
}

void lkl_host_execmem_release_arena(void)
{
    if (!code_arena) return;
    pthread_mutex_lock(&module_data_lock);
    if (ready_module_release_unused(&module_data) != KERN_SUCCESS)
        fprintf(stderr, "HOST_EXEC_ARENA data reserve deallocation failed\n");
    pthread_mutex_unlock(&module_data_lock);
    if (mach_vm_deallocate(mach_task_self(), code_arena, code_arena_size) != KERN_SUCCESS)
        fprintf(stderr, "HOST_EXEC_ARENA deallocate failed\n");
    code_arena = 0;
    code_arena_size = code_arena_used = 0;
}

void *lkl_host_execmem_alloc(size_t bytes, int text)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page || bytes > SIZE_MAX - 2 * page) return NULL;
    size_t data_size = (bytes + page - 1) & ~(page - 1);
    size_t total = page + data_size;
    int from_arena = text && code_arena && total <= code_arena_size - code_arena_used;
    int reserved = 0;
    enum exec_mapping kind = EXEC_ANONYMOUS;
    void *base;
    if (from_arena) {
        base = (void *)(uintptr_t)(code_arena + code_arena_used);
        code_arena_used += total;
        kind = EXEC_ARENA;
    } else if (!text && code_arena) {
        pthread_mutex_lock(&module_data_lock);
        mach_vm_address_t data = ready_module_take(&module_data, total);
        pthread_mutex_unlock(&module_data_lock);
        reserved = data != 0;
        if (!data) data = ready_module_data_near(code_arena, code_arena_size, total);
        base = (void *)(uintptr_t)data;
        if (!base) {
            fprintf(stderr, "HOST_EXEC_ALLOC no nearby module data range bytes=%zu\n", total);
            return NULL;
        }
        kind = EXEC_MODULE_DATA;
    } else {
        base = mmap(NULL, total, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
    }
    if (base == MAP_FAILED) { perror("lkl_host_execmem_alloc"); return NULL; }
    struct exec_header *header = base;
    header->magic = LKL_EXEC_MAGIC;
    header->mapping_size = total;
    header->kind = kind;
    void *result = (char *)base + page;
    fprintf(stderr, "HOST_EXEC_ALLOC address=%p bytes=%zu mapped=%zu text=%d arena=%d reserved=%d\n",
            result, bytes, total, text, from_arena, reserved);
    return result;
}

void lkl_host_execmem_free(void *address)
{
    if (!address) return;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    struct exec_header *header = (void *)((char *)address - page);
    if (header->magic != LKL_EXEC_MAGIC) {
        fprintf(stderr, "HOST_EXEC_FREE invalid header at %p\n", address);
        return;
    }
    size_t total = header->mapping_size;
    enum exec_mapping kind = header->kind;
    ready_driver_unpin(address);
    header->magic = 0;
    if (kind == EXEC_MODULE_DATA) {
        if (mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)header, total) != KERN_SUCCESS)
            fprintf(stderr, "HOST_EXEC_FREE module data deallocation failed\n");
    } else if (kind == EXEC_ANONYMOUS && munmap(header, total) != 0) {
        perror("lkl_host_execmem_free");
    }
}

int lkl_host_execmem_seal(void *address, unsigned long bytes)
{
    if (!address || !bytes) return -1;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t rounded = ((size_t)bytes + page - 1) & ~(page - 1);
    __builtin___clear_cache(address, (char *)address + bytes);
    ready_driver_pin_image(address, rounded, "module-text");
    int result = mprotect(address, rounded, PROT_READ | PROT_EXEC);
    if (result != 0 && ready_driver_unpin(address))
        result = mprotect(address, rounded, PROT_READ | PROT_EXEC);
    if (result != 0) fprintf(stderr, "HOST_EXEC_SEAL address=%p bytes=%zu errno=%d\n",
                             address, rounded, errno);
    else fprintf(stderr, "HOST_EXEC_SEAL address=%p bytes=%zu result=RX\n", address, rounded);
    return result;
}
