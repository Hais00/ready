/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One request at a time through memory that only this client and the owner map.
 * During a burst neither side enters the kernel: the owner looks for the next
 * request a moment longer, the client looks for its answer. Then they sleep on
 * the authenticated socket, where one byte wakes them and a closed peer shows
 * at once. The owner copies every request before it reads it. */
#pragma once
#include "Channel.h"
#include <stdatomic.h>

enum { RK_LINGER_NS = 50000, RK_ANSWER_NS = 30000 };
typedef struct {
    _Alignas(128) _Atomic uint32_t asked;
    _Atomic uint32_t owner_sleeps;
    _Alignas(128) _Atomic uint32_t answered;
    _Atomic uint32_t client_sleeps;
    _Alignas(128) Request request;
    _Alignas(128) Reply reply;
} RKRing;
_Static_assert(sizeof(RKRing) <= 16384, "ring page");

static inline RKRing *rk_ring(unsigned char *stage)
{
    return (RKRing *)(stage + RK_LENGTH);
}

/* One read of memory that the client can change at any time. After the barrier
 * the compiler may not go back to it, so what was checked is what is used. */
static inline void rk_ring_take(Request *out, const RKRing *ring)
{
    memcpy(out, &ring->request, sizeof(*out));
    __asm__ volatile("" ::: "memory");
}

/* Tell the other side that the counter moved. */
static inline bool rk_ring_post(int socket, _Atomic uint32_t *counter, uint32_t value, _Atomic uint32_t *sleeps)
{
    const char bell = 1;
    atomic_store(counter, value);
    return !atomic_exchange(sleeps, 0) || send_all(socket, &bell, 1);
}

/* 0 when the counter has the value, 1 after the socket's time limit, -1 when
 * the peer is gone. */
static inline int rk_ring_wait(int socket, _Atomic uint32_t *counter, uint32_t value, _Atomic uint32_t *sleeps,
                               uint64_t look)
{
    const uint64_t began = rk_now();
    do {
        for (unsigned i = 0; i < 32; ++i) {
            if (atomic_load_explicit(counter, memory_order_acquire) == value) return 0;
            __asm__ volatile("isb");
        }
    } while (rk_now() - began < look);
    for (;;) {
        atomic_store(sleeps, 1);
        if (atomic_load(counter) == value && atomic_exchange(sleeps, 0)) return 0;
        for (;;) {
            char bell;
            const ssize_t n = recv(socket, &bell, 1, 0);
            if (n == 1) break;
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                /* Nobody rang. Take the flag back, unless a bell is on its way. */
                if (atomic_exchange(sleeps, 0)) return 1;
                continue;
            }
            return -1;
        }
        if (atomic_load(counter) == value) return 0;
        /* The bell of the number before. The other side was held up between that number and its
         * look at the flag, long enough for this one to have seen the number, done its part and
         * gone back to sleep. It took the flag, so put it up again. Not an error: with every
         * core of the Mac busy it happens, and closing here would cost the program its card. */
    }
}
