/* SPDX-License-Identifier: GPL-3.0-only
 * Every request for executable memory made by a program and the libraries it loads. Inserted with DYLD_INSERT_LIBRARIES,
 * which the hardened runtime of a game allows too. With SIP off the kernel grants what it would refuse on another Mac:
 * the requests are counted, not their errors. dyld's own mappings of signed files do not pass here. */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>

static atomic_ulong requests, executable;
static void seen(const char *name, int protection, unsigned long length)
{
    atomic_fetch_add_explicit(&requests, 1, memory_order_relaxed);
    if (!(protection & PROT_EXEC)) return;
    atomic_fetch_add(&executable, 1);
    fprintf(stderr, "EXECUTABLE %s protection=%d bytes=%lu\n", name, protection, length);
}
static void *traced_mmap(void *at, size_t length, int protection, int flags, int fd, off_t offset)
{
    seen("mmap", flags & MAP_JIT ? PROT_EXEC : protection, length);
    return mmap(at, length, protection, flags, fd, offset);
}
static int traced_mprotect(void *at, size_t length, int protection) { seen("mprotect", protection, length); return mprotect(at, length, protection); }
static kern_return_t traced_mach_vm_protect(vm_map_t task, mach_vm_address_t at, mach_vm_size_t length, boolean_t most, vm_prot_t protection)
{
    seen("mach_vm_protect", most ? 0 : protection, (unsigned long)length);
    return mach_vm_protect(task, at, length, most, protection);
}
static kern_return_t traced_vm_protect(vm_map_t task, vm_address_t at, vm_size_t length, boolean_t most, vm_prot_t protection)
{
    seen("vm_protect", most ? 0 : protection, length);
    return vm_protect(task, at, length, most, protection);
}
static kern_return_t traced_mach_vm_map(vm_map_t task, mach_vm_address_t *at, mach_vm_size_t length, mach_vm_offset_t mask, int flags, mem_entry_name_port_t object,
                                        memory_object_offset_t offset, boolean_t copy, vm_prot_t protection, vm_prot_t most, vm_inherit_t inheritance)
{
    seen("mach_vm_map", protection, (unsigned long)length);
    return mach_vm_map(task, at, length, mask, flags, object, offset, copy, protection, most, inheritance);
}
static kern_return_t traced_mach_vm_remap(vm_map_t task, mach_vm_address_t *at, mach_vm_size_t length, mach_vm_offset_t mask, int flags, vm_map_t from, mach_vm_address_t source,
                                          boolean_t copy, vm_prot_t *protection, vm_prot_t *most, vm_inherit_t inheritance)
{
    const kern_return_t status = mach_vm_remap(task, at, length, mask, flags, from, source, copy, protection, most, inheritance);
    seen("mach_vm_remap", status ? 0 : *protection, (unsigned long)length); /* the new mapping has the old one's */
    return status;
}
static void traced_jit(int enabled) { seen("pthread_jit_write_protect_np", PROT_EXEC, 0); pthread_jit_write_protect_np(enabled); }

#define REPLACE(name, with) __attribute__((used, section("__DATA,__interpose"))) static const struct { const void *to, *from; } with##_entry = {(const void *)with, (const void *)name}
REPLACE(mmap, traced_mmap);
REPLACE(mprotect, traced_mprotect);
REPLACE(mach_vm_protect, traced_mach_vm_protect);
REPLACE(vm_protect, traced_vm_protect);
REPLACE(mach_vm_map, traced_mach_vm_map);
REPLACE(mach_vm_remap, traced_mach_vm_remap);
REPLACE(pthread_jit_write_protect_np, traced_jit);

__attribute__((destructor)) static void report(void)
{
    fprintf(stderr, "EXECUTABLE_MEMORY requests=%lu executable=%lu\n", atomic_load(&requests), atomic_load(&executable));
}
