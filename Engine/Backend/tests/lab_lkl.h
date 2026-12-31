/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
/* Host-only lab kernel. No PCI device, module, firmware, network or mount. */
#include <lkl_host.h>
#include <lkl/linux/fcntl.h>
#include <lkl/linux/mman.h>
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#define LAB_USER UINT64_C(0x7000000000)
#define LAB_KERNEL UINT64_C(0x7080000000)
#define LAB_PAGE UINT64_C(65536)
#define LAB_MIB UINT64_C(1048576)
extern void ready_lkl_install_host_tls(struct lkl_host_operations *);
extern void ready_lkl_quiesce_host_tasks(void);
extern int lkl_darwin_mmu_reserve(void *, size_t);
extern void lkl_host_vmap_release_all(void);

static uint64_t ticks(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void *(*native_tls)(struct lkl_tls_key *);
static _Thread_local uint64_t call_start, admitted;
static _Thread_local bool watching;
static _Thread_local uint64_t sem_downs, sem_ups, sem_ns;
static void (*native_down)(struct lkl_sem *);
static void (*native_up)(struct lkl_sem *);
static void observed_down(struct lkl_sem *sem)
{
    uint64_t start = watching ? ticks() : 0;
    native_down(sem);
    if (start) { ++sem_downs; sem_ns += ticks() - start; }
}
static void observed_up(struct lkl_sem *sem)
{
    if (watching) ++sem_ups;
    native_up(sem);
}
static void *observed_tls(struct lkl_tls_key *key)
{
    /* Pinned arch/lkl/kernel/syscalls.c: tls_get is the first call after
     * lkl_cpu_get succeeds. No recursive acquisition or kernel patch. */
    if (watching && !admitted) admitted = ticks();
    return native_tls(key);
}

static int kernel_up(void)
{
    /* Match Ready's Mach-O SDK stamp and full kernel VA reserve. This is
     * virtual space only. Never replace or relocate a colliding mapping. */
    if (lkl_darwin_mmu_reserve((void *)LAB_USER, LAB_KERNEL - LAB_USER) ||
        lkl_darwin_mmu_reserve((void *)LAB_KERNEL, 256 * LAB_MIB + (UINT64_C(64) << 30))) return -1;
    lkl_host_ops.pci_ops = NULL;
    ready_lkl_install_host_tls(&lkl_host_ops);
    native_tls = lkl_host_ops.tls_get;
    lkl_host_ops.tls_get = observed_tls;
    native_down = lkl_host_ops.sem_down;
    native_up = lkl_host_ops.sem_up;
    lkl_host_ops.sem_down = observed_down;
    lkl_host_ops.sem_up = observed_up;
    if (lkl_init(&lkl_host_ops)) return -2;
    #ifndef LAB_CMDLINE
#define LAB_CMDLINE "mem=256M loglevel=0 noirqdebug"
#endif
    return lkl_start_kernel("%s", LAB_CMDLINE);
}

static void kernel_down(void)
{
    ready_lkl_quiesce_host_tasks();
    assert(!lkl_sys_halt());
    lkl_cleanup();
    lkl_host_vmap_release_all();
}
