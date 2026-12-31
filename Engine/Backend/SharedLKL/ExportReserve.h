/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's half of arch/lkl/mm/export.c.
 *
 * Linux keeps a page alive while any process still maps it. Here the mapping
 * lives in another Darwin task, so the kernel cannot see it. A chunk is safe to
 * reuse because it is never the same memory: before it serves another scope its
 * DMA is retired and the address gets a new VM object. A view that a client
 * kept, forked or passed on still refers to the old object only. */
#pragma once
#include "RangeGrant.h"

struct lkl_host_operations;
/* Retire every idle DMA registration that touches the range. 0 when none is
 * left. Runs on a Linux task with the LKL CPU held, like a DMA unmap. */
typedef int (*RKRetireDMA)(void *context, uint64_t address, uint64_t bytes);

enum { RK_EXPORT_CHUNK = 2 << 20, RK_EXPORT_CHUNKS = 1024 };

/* Before lkl_init(). The kernel command line then needs lkl_export=SIZE. */
int rk_export_prepare(struct lkl_host_operations *ops, RKRetireDMA retire, void *context);
/* The range is wholly inside one exportable chunk of the owner's RAM. */
bool rk_export_contains(uint64_t address, uint64_t bytes);
/* While it is on, Linux mappings of RAM made by this thread are only noted: the
 * owner addresses, in order, and nothing is mapped in the host. The same thread
 * ends it after it has unmapped them in Linux again. Nothing may touch them. */
typedef struct {
    RKRun *runs;
    unsigned count, most;
    bool failed;
    /* With a scope: foreign tells that a page lies in a chunk that the host gave to
     * another scope, or to none (a chunk that was never renewed for a scope). */
    uint32_t scope;
    bool foreign;
} RKCapture;
void rk_export_capture(RKCapture *capture); /* NULL ends it */
/* Around a request of this thread that may take a new chunk for its scope: the host
 * notes which scope each chunk was renewed for. 0 ends it. */
void rk_export_scope(uint32_t scope);
/* The owner address behind a temporary view of one exportable page run. */
bool rk_export_resolve(const void *view, uint64_t bytes, uint64_t *address);
/* The kernel's calls for the address spaces of clients (asm/client_mm.h): a PTE of a
 * client's page went away, and a client did not drop its view in time. Both come with
 * the kernel's locks held: no lock, no allocation, no Linux. 0 when installed. */
typedef void (*RKClientRevoke)(void *cookie, unsigned long address, unsigned int sequence);
typedef void (*RKClientLate)(void *cookie, unsigned int sequence);
int rk_client_hooks(RKClientRevoke revoke, RKClientLate late);
