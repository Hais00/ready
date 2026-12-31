/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * What the owner tells a client about its pictures. Written by the owner, lent
 * to the client for reading. A flip wakes whoever waits. */
#pragma once
#include "ReadyScanoutPort.h"
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

enum { RK_SCANOUT_PAGE = 16384 };
typedef struct RKScanoutPage {
    _Atomic uint32_t sequence; /* odd while the rest changes */
    _Atomic uint32_t epoch, hidden, busy, queued;
    _Atomic uint64_t serial, flip_ns;
    _Atomic uint32_t direct, game, picture, images[READY_SCANOUT_BUFFERS], taken;
    ReadyScanoutOutputs outputs; /* changes with the epoch */
} RKScanoutPage;

static inline void rk_scanout_read(RKScanoutPage *page, ReadyScanoutState *out)
{
    for (;;) {
        const uint32_t before = atomic_load(&page->sequence);
        *out = (ReadyScanoutState){before, atomic_load(&page->epoch), atomic_load(&page->hidden), atomic_load(&page->busy),
                                   atomic_load(&page->queued), atomic_load(&page->direct), atomic_load(&page->serial),
                                   atomic_load(&page->flip_ns), atomic_load(&page->game), atomic_load(&page->picture), {0}, 0, 0};
        for (unsigned i = 0; i < READY_SCANOUT_BUFFERS; ++i) out->images[i] = atomic_load(&page->images[i]);
        out->taken = atomic_load(&page->taken);
        if (!(before & 1) && atomic_load(&page->sequence) == before) return;
    }
}
_Static_assert(sizeof(ReadyScanoutState) == 56 + 4 * READY_SCANOUT_BUFFERS, "a state without padding");
/* Only the owner writes here, one thread at a time. */
static inline bool rk_scanout_write(RKScanoutPage *page, const ReadyScanoutState *state, const ReadyScanoutOutputs *outputs)
{
    ReadyScanoutState now;
    rk_scanout_read(page, &now);
    if (!memcmp(&now.epoch, &state->epoch, sizeof(now) - offsetof(ReadyScanoutState, epoch))) return false;
    atomic_fetch_add(&page->sequence, 1);
    if (now.epoch != state->epoch) page->outputs = *outputs;
    page->epoch = state->epoch;
    page->hidden = state->hidden;
    page->busy = state->busy;
    page->queued = state->queued;
    page->serial = state->serial;
    page->flip_ns = state->flip_ns;
    page->direct = state->direct;
    page->game = state->game;
    page->picture = state->picture;
    for (unsigned i = 0; i < READY_SCANOUT_BUFFERS; ++i) page->images[i] = state->images[i];
    page->taken = state->taken;
    atomic_fetch_add(&page->sequence, 1);
    return true;
}
static inline void rk_scanout_read_outputs(RKScanoutPage *page, ReadyScanoutOutputs *out)
{
    for (;;) {
        const uint32_t before = atomic_load(&page->sequence);
        memcpy(out, &page->outputs, sizeof(*out));
        atomic_thread_fence(memory_order_acquire);
        if (!(before & 1) && atomic_load(&page->sequence) == before) return;
    }
}
static inline void rk_scanout_sleep(RKScanoutPage *page, uint32_t seen, uint64_t nanoseconds)
{
    (void)os_sync_wait_on_address_with_timeout(&page->sequence, seen, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                               OS_CLOCK_MACH_ABSOLUTE_TIME, nanoseconds);
}
static inline void rk_scanout_wake(RKScanoutPage *page)
{
    (void)os_sync_wake_by_address_all(&page->sequence, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}
