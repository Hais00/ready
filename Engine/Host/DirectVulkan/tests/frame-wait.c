// SPDX-License-Identifier: GPL-3.0-only
// Compile with: xcrun clang -std=c11 -O2 -Wall -Wextra -Werror -I.. frame-wait.c -o frame-wait
#include "ReadyFrameWait.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t update = PTHREAD_COND_INITIALIZER;
static pthread_cond_t start = PTHREAD_COND_INITIALIZER;
static ReadyFrameWait slot;
static unsigned requested;
enum { attempts = 500 };

static uint64_t stamp(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void *notify_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (unsigned i = 1; i <= attempts; ++i) {
        while (requested < i) pthread_cond_wait(&start, &lock);
        ready_frame_notify(&slot);
        pthread_cond_broadcast(&update);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

static int file_count(void)
{
    int count = 0;
    for (int i = 0; i < 1024; ++i) count += fcntl(i, F_GETFD) != -1;
    return count;
}

int main(void)
{
    const uint64_t ms = 1000000;
    assert(ready_frame_deadline(12 * ms, 0, 16 * ms, 8 * ms, 0) == 12 * ms);
    assert(ready_frame_deadline(0, 8 * ms, 16 * ms, 12 * ms, 0) == 0);
    assert(ready_frame_deadline(12 * ms, 20 * ms, 16 * ms, 11 * ms, 0) == 12 * ms);
    assert(ready_frame_deadline(24 * ms, 10 * ms, 16 * ms, 17 * ms, 0) == 25 * ms);
    assert(ready_frame_deadline(27 * ms, 10 * ms, 16 * ms, 17 * ms, 0) == 27 * ms);
    assert(ready_frame_deadline(40 * ms, 10 * ms, 16 * ms, 17 * ms, 0) == 39 * ms);
    assert(ready_frame_deadline(14 * ms, 10 * ms, 8 * ms, 12 * ms, 0) == 14500000);
    assert(ready_frame_deadline(24 * ms, 10 * ms, 16 * ms, 17 * ms, ms / 2) == 25 * ms);
    assert(ready_frame_deadline(24 * ms, 10 * ms, 16 * ms, 17 * ms, 5 * ms) == 22600000);
    assert(ready_frame_deadline(36 * ms, 10 * ms, 30 * ms, 17 * ms, 9 * ms) == 33500000);
    assert(ready_frame_deadline(12 * ms, 0, 16 * ms, 8 * ms, 5 * ms) == 12 * ms);
    int before = file_count();
    pthread_mutex_lock(&lock);
    ready_frame_notify(&slot);
    assert(ready_frame_wait(&slot, &lock, &update, stamp()) == ETIMEDOUT);
    assert(!slot.queue_plus_one);
    // Fallback when another thread is using the private waiter.
    for (int busy = 0; busy <= 1; ++busy) {
        slot.queue_plus_one = busy;
        uint64_t deadline = stamp() + 1000000;
        int ret = ready_frame_wait(&slot, &lock, &update, deadline);
        assert(ret == ETIMEDOUT && stamp() >= deadline && slot.queue_plus_one == busy);
    }
    slot.queue_plus_one = 0;
    pthread_mutex_unlock(&lock);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, notify_thread, NULL) == 0);
    pthread_mutex_lock(&lock);
    for (unsigned i = 1; i <= attempts; ++i) {
        requested = i;
        pthread_cond_signal(&start);
        int ret = ready_frame_wait(&slot, &lock, &update, stamp() + 500000000);
        assert(ret == 0 && !slot.queue_plus_one);
    }
    pthread_mutex_unlock(&lock);
    assert(pthread_join(thread, NULL) == 0);
    assert(file_count() == before);
    puts("Deadline, fallback, notifications and cleanup passed.");
    return 0;
}
