/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Owner-only prototype. Run from a serial resource executor (not Qt or
 * the LKL CPU). Only this executor can operate on leases. Ordinary kernel
 * registrations may race it: opci_dma_register remains the final arbiter.
 * No table of physical byte totals or guest-supplied host addresses. */
#ifndef READY_DMA_LAB
#error Only for the offline multiprocess lab
#endif

typedef struct ready_dma_share {
    struct ready_dma_share *next;
    uint64_t client, refs, fence;
} ready_dma_share;

typedef struct {
    opci_device *device;
    uint64_t serial, timeline, clients;
} ready_dma_owner;

typedef struct { uint64_t generation, key, serial; } ready_dma_ticket;
typedef struct { uint64_t exclusive, shared, logical, quota, slots, slot_quota; } ready_dma_usage;

static ready_dma_share *dma_share(opci_buffer *b, uint64_t client)
{
    for (ready_dma_share *s = b->shares; s; s = s->next)
        if (s->client == client) return s;
    return NULL;
}

static opci_buffer *dma_lookup(ready_dma_owner *o, ready_dma_ticket t)
{
    opci_device *d = o->device;
    if (!t.serial || t.generation != d->generation) return NULL;
    for (opci_buffer *b = d->buffers; b; b = b->next)
        if (b->lease_serial == t.serial && b->coverage.requested_iova == t.key) return b;
    return NULL;
}

static ready_dma_usage dma_usage_locked(ready_dma_owner *o, uint64_t client)
{
    opci_device *d = o->device;
    ready_dma_usage u = {0};
    uint64_t pool = d->max_dma_bytes - ready_dma_reserve(d->max_dma_bytes);
    uint64_t slots = d->max_dma_regions;
    for (opci_buffer *b = d->buffers; b; b = b->next) {
        if (!b->lease_serial) { pool -= b->charge; --slots; }
        else if (dma_share(b, client)) {
            ++u.slots;
            if (b->shares->next) u.shared += b->charge;
            else u.exclusive += b->charge;
            u.logical += b->coverage.requested_bytes;
        }
    }
    /* Leave 1/8 for progress, then allow half the other shares to be
     * borrowed. Never reclaim a live lease when membership changes. */
    pool -= pool / 8;
    const uint64_t fair = o->clients ? pool / o->clients : 0;
    u.quota = fair + (pool - fair) / 2;
    if (slots) --slots;
    const uint64_t fair_slots = o->clients ? slots / o->clients : 0;
    u.slot_quota = fair_slots + (slots - fair_slots) / 2;
    if (slots && !u.slot_quota) u.slot_quota = 1;
    return u;
}

static bool dma_can_grow(ready_dma_owner *o, uint64_t client, uint64_t bytes)
{
    if (!client || !o->clients) return false;
    ready_dma_usage u = dma_usage_locked(o, client);
    return u.logical <= u.quota && bytes <= u.quota - u.logical;
}

static opci_status dma_lease_new(ready_dma_owner *o, uint64_t client, uint64_t key,
    void *backing, uint64_t bytes, ready_dma_ticket *out)
{
    *out = (ready_dma_ticket){0};
    opci_device *d = o->device;
    uint64_t cost;
    if (o->serial == UINT64_MAX || !ready_dma_charge((uintptr_t)backing, bytes, &cost))
        return OPCI_E_BOUNDS;
    pthread_mutex_lock(&d->lock);
    const uint64_t available = d->max_dma_bytes - ready_dma_reserve(d->max_dma_bytes);
    const ready_dma_usage u = dma_usage_locked(o, client);
    const bool allowed = dma_can_grow(o, client, bytes) && u.slots < u.slot_quota &&
        u.exclusive <= u.quota && cost <= u.quota - u.exclusive &&
        d->max_dma_regions > d->buffer_count + 1 &&
        available >= d->dma_charged && cost <= available - d->dma_charged &&
        available - d->dma_charged - cost >= available / 8;
    pthread_mutex_unlock(&d->lock);
    if (!allowed) return OPCI_E_CAPACITY;
    ready_dma_share *s = calloc(1, sizeof(*s));
    if (!s) return OPCI_E_MEMORY;
    opci_buffer *b = NULL;
    opci_dma_coverage span;
    opci_status status = opci_dma_register(d, key, backing, bytes, &b, &span);
    if (!b) { free(s); return status; }
    /* Also retain a ticket on an uncertain registration. Only the owner
     * can retire it. It must not be submitted, duplicated or shared. */
    pthread_mutex_lock(&d->lock);
    s->client = client;
    s->refs = 1;
    b->shares = s;
    b->lease_serial = ++o->serial;
    *out = (ready_dma_ticket){span.generation, key, b->lease_serial};
    pthread_mutex_unlock(&d->lock);
    return status;
}

enum dma_action { DMA_DUP, DMA_SUBMIT, DMA_COMPLETE, DMA_CLOSE, DMA_DISCONNECT };

/* For DUP, arg is the authenticated recipient (same client for dup).
 * For COMPLETE, arg is a trusted fence notification from the owner.
 * One outstanding submission per share; the pool can rotate buffers. */
static bool dma_change(ready_dma_owner *o, ready_dma_ticket t, uint64_t client,
                       enum dma_action op, uint64_t arg, uint64_t *fence)
{
    opci_device *d = o->device;
    pthread_mutex_lock(&d->lock);
    opci_buffer *b = dma_lookup(o, t);
    ready_dma_share *s = b ? dma_share(b, client) : NULL;
    bool ok = false;
    if (!s || (!s->refs && op != DMA_COMPLETE)) goto end;
    switch (op) {
    case DMA_DUP: {
        if (b->unsafe || d->dma_uncertain || d->dma_fault) goto end;
        ready_dma_share *target = dma_share(b, arg);
        if (!target) {
            if (!dma_can_grow(o, arg, b->coverage.requested_bytes)) goto end;
            target = calloc(1, sizeof(*target));
            if (!target) goto end;
            target->client = arg;
            target->next = b->shares;
            b->shares = target;
        } else if (!target->refs || target->refs == UINT64_MAX) goto end;
        ++target->refs;
        break;
    }
    case DMA_SUBMIT:
        if (!fence || s->fence || o->timeline == UINT64_MAX || b->unsafe ||
            d->dma_uncertain || d->dma_fault || !d->claimed) goto end;
        *fence = s->fence = ++o->timeline;
        break;
    case DMA_COMPLETE:
        if (!arg || arg != s->fence) goto end;
        s->fence = 0;
        break;
    case DMA_CLOSE: --s->refs; break;
    case DMA_DISCONNECT: s->refs = 0; break;
    default: goto end;
    }
    if (!s->refs && !s->fence) {
        if (b->shares == s && !s->next) {
            /* Keep attribution, charge and backing if the DEXT is silent. */
            if (retire_buffer(b) != OPCI_OK) { s->refs = 1; goto end; }
            free(b);
        } else {
            ready_dma_share **p = &b->shares;
            while (*p != s) p = &(*p)->next;
            *p = s->next;
        }
        free(s);
    }
    ok = true;
end:
    pthread_mutex_unlock(&d->lock);
    return ok;
}
