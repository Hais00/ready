/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * CUDA's managed memory (cuMemAllocManaged) in a client of the owner.
 *
 * libcuda maps its UVM file at its own address, with the address as offset. On
 * Linux the kernel then serves every CPU fault there and, before UVM moves a
 * page to the card, takes the page out of the process again. Here the process
 * is another Darwin task, so:
 *
 *  - The client's managed ranges live in a Linux address space of their own (a
 *    client mm, asm/client_mm.h of the kernel), held by a second Linux task of
 *    the client in the owner. The owner never maps those pages for itself.
 *  - A CPU fault of the client becomes RK_UVM_FAULT. The task resolves it with
 *    Linux's own fault path (UVM's CPU fault handler) and the owner lends that
 *    one page at that address, only if it lies in the client's own reserve.
 *  - When Linux clears such a PTE, the owner writes the address into a page
 *    shared with the client (RKRevokePage) and Linux waits, sleeping, until
 *    the client says it has dropped its view. Meanwhile the page stays in
 *    custody: it cannot go back to the allocator. A client that does not answer
 *    in time is ended; others are never touched by what it does.
 *  - Every CPU page of the client's managed memory comes from its reserve
 *    (nvidia-uvm patched: Engine/NVIDIA/patches/0002-nvidia-uvm-client-scope.patch),
 *    whoever needs it: the client's fault, the GPU's fault service, an eviction.
 *
 * The UVM calls that only make sense for managed memory are typed (RKManaged)
 * and run in the client's managed address space, on its own UVM file. */
#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* The kernel's numbers (arch/lkl/include/asm/client_mm.h, Engine/Kernel/client-mm.patch). */
enum {
    RK_SYSCALL_CLIENT_MM = -0x4c4b47,    /* scope, cookie, limit -> id */
    RK_SYSCALL_CLIENT_PAGE = -0x4c4b48,  /* address -> [1] kernel address, [2] writable, [3] sequence */
    RK_SYSCALL_CLIENT_ACK = -0x4c4b49,   /* id, sequence */
    RK_SYSCALL_CLIENT_STATE = -0x4c4b4a, /* id, detach -> [2] posted [3] acked [4] custody [5] late [6] longest us [7] slow us [8] bytes */
    RK_SYSCALL_USER_FAULT = -0x4c4b46,   /* address, write */
    RK_CLIENT_PARAMS = 10,               /* longs in the parameter array of the calls above */
    RK_CLIENT_ACK_MS = 250, RK_CLIENT_SLOW_MS = 5, RK_CLIENT_BUDGET_MS = 1000,
};

/* The kernel's page: what one fault lends and one revocation takes back. */
enum { RK_MANAGED_PAGE = 65536, RK_REVOKE_ENTRIES = 1022, RK_REVOKE_BYTES = 16384 };
#define RK_MANAGED_LIMIT (256ull << 20) /* default cap of one client's reserve once it uses managed memory */

/* Written by the owner, read by the client, except `acked`. Each word is only
 * ever a hint to the side that reads it: the kernel clamps an acknowledgement
 * to what it has asked, and the client checks every entry's sequence. */
typedef struct {
    _Atomic uint32_t posted; /* the last revocation written; the client waits on it */
    _Atomic uint32_t acked;  /* the client: every revocation up to here is done; the owner waits on it */
    uint32_t pad[2];
    struct { _Atomic uint64_t address; _Atomic uint32_t sequence, pad; } entry[RK_REVOKE_ENTRIES];
} RKRevokePage;
_Static_assert(sizeof(RKRevokePage) <= RK_REVOKE_BYTES, "revoke page");

/* RK_UVM_FAULT: the page, and the client's nonce for the view. Back in the stage:
 * the sequence of the last revocation when the page was read, and whether it is
 * writable. A revocation of that page with a later sequence makes the view stale. */
typedef struct { uint64_t address, nonce; uint32_t write, sequence, writable, pad; } RKManagedFault;

/* The UVM calls of managed memory. Each becomes the driver's own record, on the
 * client's own UVM file, in the client's managed address space. */
enum RKManagedCommand {
    RK_MANAGED_MIGRATE = 1, RK_MANAGED_PREFER, RK_MANAGED_UNPREFER, RK_MANAGED_ACCESSED_BY, RK_MANAGED_NOT_ACCESSED_BY,
    RK_MANAGED_DUPLICATE, RK_MANAGED_NOT_DUPLICATE, RK_MANAGED_POPULATE, RK_MANAGED_DISCARD, RK_MANAGED_COMMANDS
};
typedef struct {
    uint32_t command, payload;
    uint64_t base, length, flags;
    uint64_t semaphore;     /* MIGRATE: a GPU address of the client's own space, or 0 */
    uint8_t uuid[16];       /* the card, or the CPU */
    int32_t numa, pad;
    uint64_t start, extent; /* MIGRATE: what UVM answers for pageable memory */
} RKManaged;

/* UVM checks every value again, in the client's own VA space. Here only the shape. */
static inline bool rk_managed_plain(const RKManaged *p)
{
    if (p->command < RK_MANAGED_MIGRATE || p->command >= RK_MANAGED_COMMANDS || !p->length || p->pad || p->start || p->extent ||
        p->base > (1ull << 49) || p->length > (1ull << 49) - p->base)
        return false;
    const uint8_t none[16] = {0};
    const bool uuid = p->command == RK_MANAGED_MIGRATE || p->command == RK_MANAGED_PREFER ||
                      p->command == RK_MANAGED_ACCESSED_BY || p->command == RK_MANAGED_NOT_ACCESSED_BY;
    if (!uuid && memcmp(p->uuid, none, sizeof(none))) return false;
    if (p->command != RK_MANAGED_MIGRATE && (p->semaphore || p->payload)) return false;
    if (p->command != RK_MANAGED_MIGRATE && p->command != RK_MANAGED_PREFER && p->numa) return false;
    /* UVM_MIGRATE_FLAGS_ALL; UVM_POPULATE_PAGEABLE_FLAG_*; UVM_DISCARD's flags are UVM's to judge. */
    if (p->command == RK_MANAGED_MIGRATE && p->flags > 7) return false;
    if (p->command != RK_MANAGED_MIGRATE && p->command != RK_MANAGED_POPULATE && p->command != RK_MANAGED_DISCARD && p->flags)
        return false;
    return true;
}
