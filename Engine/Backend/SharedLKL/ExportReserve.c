/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "ExportReserve.h"
#include <lkl_host.h>
#include <mach/mach_vm.h>
#include <stdio.h>

extern unsigned long lkl_export_start, lkl_export_end;
extern int (*lkl_export_renew)(unsigned long address, unsigned long size);
extern void *lkl_darwin_mmu_alias(void *address, const void *source, size_t length);
extern void (*lkl_client_revoke)(void *cookie, unsigned long address, unsigned int sequence);
extern void (*lkl_client_late)(void *cookie, unsigned int sequence);

/* Serialized by the LKL CPU. */
static struct {
    void *(*map)(void *, unsigned long, unsigned long, enum lkl_prot);
    int (*unmap)(void *, unsigned long);
    uint64_t ram;
    RKRetireDMA retire;
    void *context;
    RKRange chunks[RK_EXPORT_CHUNKS];
    uint64_t base[RK_EXPORT_CHUNKS]; /* offset of the chunk in its own object */
    /* The scope a chunk was last renewed for. The kernel gives a chunk to another scope
     * only through renew(), and only once all its pages are free. */
    _Atomic uint32_t owner[RK_EXPORT_CHUNKS];
} reserve;
static _Thread_local RKCapture *capturing;
static _Thread_local uint32_t renewing; /* rk_export_scope() */

void rk_export_scope(uint32_t scope)
{
    renewing = scope;
}

void rk_export_capture(RKCapture *capture)
{
    capturing = capture;
}

static int unmap_ram(void *address, unsigned long bytes)
{
    return capturing ? 0 : reserve.unmap(address, bytes);
}

static int renew(unsigned long address, unsigned long bytes)
{
    const uint64_t index = (address - lkl_export_start) / RK_EXPORT_CHUNK;
    if (bytes != RK_EXPORT_CHUNK || index >= RK_EXPORT_CHUNKS) return -1;
    if (reserve.retire && reserve.retire(reserve.context, address, bytes)) return -1;
    RKRange *chunk = &reserve.chunks[index];
    int rc = chunk->state == RK_RANGE_CLOSED ? rk_range_open(chunk, (void *)address, bytes) : 0;
    if (!rc) rc = rk_range_replace(chunk);
    uint64_t object;
    if (!rc && (!rk_object_at(chunk->address, chunk->bytes, &object, &reserve.base[index]) || object != chunk->object)) rc = -1;
    if (rc) fprintf(stderr, "RK_EXPORT_HELD chunk=%llu status=%d\n", index, rc);
    /* Renewed on the thread whose scope takes it: that scope, or none at all. */
    reserve.owner[index] = rc ? 0 : renewing;
    return rc;
}

/* Linux asks for RAM by its offset in one descriptor. A renewed chunk is no
 * longer in that descriptor: alias what is at its kernel address now. */
static void *map_ram(void *address, unsigned long offset, unsigned long bytes, enum lkl_prot protection)
{
    const uint64_t source = reserve.ram + offset;
    if (capturing) {
        RKCapture *c = capturing;
        if (c->scope) {
            const bool inside = lkl_export_end && source >= lkl_export_start && source + bytes <= lkl_export_end;
            for (uint64_t at = source; inside && at < source + bytes; at += RK_EXPORT_CHUNK - (at - lkl_export_start) % RK_EXPORT_CHUNK)
                if (reserve.owner[(at - lkl_export_start) / RK_EXPORT_CHUNK] != c->scope) c->foreign = true;
            if (!inside) c->foreign = true;
        }
        RKRun *last = c->count ? &c->runs[c->count - 1] : NULL;
        if (last && last->address + last->bytes == source) last->bytes += bytes;
        else if (c->count < c->most) c->runs[c->count++] = (RKRun){source, bytes};
        else c->failed = true;
        return address;
    }
    if (lkl_export_end && source < lkl_export_end && source + bytes > lkl_export_start) {
        if (!address || source < lkl_export_start || source + bytes > lkl_export_end) return NULL;
        return lkl_darwin_mmu_alias(address, (void *)(uintptr_t)source, bytes);
    }
    void *view = reserve.map(address, offset, bytes, protection);
    if (view && !offset && !lkl_export_end) reserve.ram = (uintptr_t)view;
    return view;
}

int rk_export_prepare(struct lkl_host_operations *ops, RKRetireDMA retire, void *context)
{
    if (!ops->shmem_mmap || (reserve.map && ops->shmem_mmap != map_ram)) return -1;
    if (!reserve.map) { reserve.map = ops->shmem_mmap; reserve.unmap = ops->munmap; }
    reserve.retire = retire;
    reserve.context = context;
    lkl_export_renew = renew;
    ops->shmem_mmap = map_ram;
    ops->munmap = unmap_ram;
    return 0;
}

bool rk_export_contains(uint64_t address, uint64_t bytes)
{
    return lkl_export_end && bytes && address >= lkl_export_start && address < lkl_export_end &&
           bytes <= RK_EXPORT_CHUNK - (address - lkl_export_start) % RK_EXPORT_CHUNK;
}

/* VM objects of renewed chunks are distinct, so the object names the chunk. */
bool rk_export_resolve(const void *view, uint64_t bytes, uint64_t *address)
{
    uint64_t object, offset;
    if (!rk_object_at((uintptr_t)view, bytes, &object, &offset)) return false;
    for (uint64_t i = 0; i < (lkl_export_end - lkl_export_start) / RK_EXPORT_CHUNK; ++i) {
        const RKRange *chunk = &reserve.chunks[i];
        if (chunk->state != RK_RANGE_READY || chunk->object != object || offset < reserve.base[i] ||
            offset - reserve.base[i] > chunk->bytes - bytes) continue;
        *address = chunk->address + (offset - reserve.base[i]);
        return true;
    }
    return false;
}

int rk_client_hooks(RKClientRevoke revoke, RKClientLate late)
{
    if (!revoke || !late || (lkl_client_revoke && lkl_client_revoke != revoke)) return -1;
    lkl_client_late = late;
    lkl_client_revoke = revoke;
    return 0;
}
