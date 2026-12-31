/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The request ring when one side is held up between its number and its look at the other's flag,
 * as on a Mac with every core busy. No GPU, no kernel. */
#include "Ring.h"
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#define NEED(x) do { if (!(x)) { fprintf(stderr, "ring_test:%d %s\n", __LINE__, #x); exit(1); } } while (0)
enum { ROUNDS = 200, HELD_US = 300, LIMIT_S = 5 };
static struct { _Alignas(128) _Atomic uint32_t number, sleeps, seen; } ring;
static int ends[2];

/* rk_ring_post(), with the time that the scheduler can take in the middle of it. */
static void post_late(uint32_t value, useconds_t held)
{
    const char bell = 1;
    atomic_store(&ring.number, value);
    if (held) usleep(held);
    NEED(!atomic_exchange(&ring.sleeps, 0) || send_all(ends[1], &bell, 1));
}

static void *poster(void *context)
{
    for (uint32_t n = 1; n <= ROUNDS; ++n) {
        /* The other side has seen number n and sleeps for n + 1 before this looks at its flag. */
        post_late(n, HELD_US);
        while (atomic_load(&ring.seen) != n) usleep(10); /* one at a time, as a request and its answer */
        usleep(n % 3 * HELD_US);
    }
    return context;
}

int main(void)
{
    struct timeval limit = {.tv_sec = LIMIT_S};
    NEED(!socketpair(AF_UNIX, SOCK_STREAM, 0, ends));
    NEED(!setsockopt(ends[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)));
    pthread_t other;
    NEED(!pthread_create(&other, NULL, poster, NULL));
    for (uint32_t n = 1; n <= ROUNDS; ++n) {
        const int rc = rk_ring_wait(ends[0], &ring.number, n, &ring.sleeps, 20000);
        if (rc) fprintf(stderr, "number=%u of %u rc=%d\n", n, ROUNDS, rc);
        NEED(!rc);
        atomic_store(&ring.seen, n);
    }
    NEED(!pthread_join(other, NULL));
    /* Every bell was heard: none is left for a later number. */
    char bell;
    NEED(recv(ends[0], &bell, 1, MSG_DONTWAIT) < 0 && !atomic_load(&ring.sleeps));
    /* Nobody posts: the time limit. Then the other side leaves. */
    limit = (struct timeval){.tv_usec = 20000};
    NEED(!setsockopt(ends[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)));
    NEED(rk_ring_wait(ends[0], &ring.number, ROUNDS + 1, &ring.sleeps, 20000) == 1 && !atomic_load(&ring.sleeps));
    close(ends[1]);
    NEED(rk_ring_wait(ends[0], &ring.number, ROUNDS + 1, &ring.sleeps, 20000) == -1);
    printf("ring numbers=%d late=%dus\n", ROUNDS, HELD_US);
    return 0;
}
