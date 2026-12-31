/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Wakes a client that waits for the files of its driver. The owner sleeps in
 * Linux, adds one to the file's counter and wakes the other process. The page
 * holds nothing else, so a client that writes to it only misleads itself. */
#pragma once
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#include <stdatomic.h>
#include <stdint.h>

enum { RK_EVENT_FILES = 1024, RK_EVENT_BYTES = 16384 };
typedef struct {
    _Atomic uint32_t sequence;
    _Atomic uint32_t pending[RK_EVENT_FILES]; /* slot 0 is not used */
} RKEventPage;
_Static_assert(sizeof(RKEventPage) <= RK_EVENT_BYTES, "event page");

static inline void rk_events_wake(RKEventPage *page)
{
    atomic_fetch_add(&page->sequence, 1);
    (void)os_sync_wake_by_address_all(&page->sequence, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}
/* UINT64_MAX waits for ever. A change since the caller read it returns now. */
static inline void rk_events_wait(RKEventPage *page, uint32_t seen, uint64_t nanoseconds)
{
    if (nanoseconds == UINT64_MAX)
        (void)os_sync_wait_on_address(&page->sequence, seen, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED);
    else if (nanoseconds)
        (void)os_sync_wait_on_address_with_timeout(&page->sequence, seen, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                   OS_CLOCK_MACH_ABSOLUTE_TIME, nanoseconds);
}
