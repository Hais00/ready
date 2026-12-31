// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

/* This slot is protected by the latency mutex. Zero means no private waiter.
 * The queue belongs to the sleeping call, not to the swapchain. */
typedef struct {
    int queue_plus_one;
} ReadyFrameWait;

static inline void ready_frame_notify(ReadyFrameWait *slot)
{
    if (!slot->queue_plus_one) return;
    struct kevent trigger;
    EV_SET(&trigger, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    (void)kevent(slot->queue_plus_one - 1, &trigger, 1, NULL, 0, NULL);
}

/* Enter and leave with lock held. Notification must hold that same lock.
 * Either event, or a spurious wake, returns to the caller's prediction loop. */
static inline int ready_frame_wait(ReadyFrameWait *slot, pthread_mutex_t *lock, pthread_cond_t *cond, uint64_t deadline)
{
    int fd = slot->queue_plus_one ? -1 : kqueue();
    if (fd >= 0) {
        const int valid = fcntl(fd, F_SETFD, FD_CLOEXEC) != -1;
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (deadline <= now) {
            close(fd);
            return ETIMEDOUT;
        }
        const uint64_t wait = deadline - now;
        struct kevent arm[2];
        EV_SET(&arm[0], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
        EV_SET(&arm[1], 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, wait, NULL);
        if (valid && kevent(fd, arm, 2, NULL, 0, NULL) == 0) {
            /* Arm before unlocking so an early completion is never missed. */
            slot->queue_plus_one = fd + 1;
            pthread_mutex_unlock(lock);
            struct kevent event;
            const struct timespec backup = {(time_t)(wait / 1000000000), (long)(wait % 1000000000)};
            const int n = kevent(fd, NULL, 0, &event, 1, &backup);
            pthread_mutex_lock(lock);
            slot->queue_plus_one = 0;
            close(fd);
            return !n || (n > 0 && event.filter == EVFILT_TIMER) ? ETIMEDOUT : 0;
        }
        close(fd);
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (deadline <= now) return ETIMEDOUT;
    const uint64_t wait = deadline - now;
    const struct timespec ts = {(time_t)(wait / 1000000000), (long)(wait % 1000000000)};
    return pthread_cond_timedwait_relative_np(cond, lock, &ts);
}

/* Default Reflex pacing. Allow for the average lateness removed by the
 * precise timer (at most 1 ms). When a revised GPU prediction would make
 * this frame longer than the previous estimate, spread half the excess
 * over subsequent frames. Advance by at most one eighth of a frame.
 * If GPU work becomes irregular, leave a little more time for submission.
 * Missing submit markers and explicit margins use the original target. */
static inline uint64_t ready_frame_deadline(uint64_t target, uint64_t start, uint64_t work,
                                            uint64_t begin, double deviation)
{
    if (!target || !start || start > begin || !work || work >= 200000000) return target;
    const uint64_t bias = work / 16 < 1000000 ? work / 16 : 1000000;
    const uint64_t regular = start + work;
    uint64_t deadline = target + bias;
    if (deadline > regular) {
        const uint64_t excess = (deadline - regular) / 2;
        deadline -= excess < work / 8 ? excess : work / 8;
    }
    /* Ignore small fluctuations. Budget two deviations beyond that noise
     * floor, capped at 15% of a frame and 3.5 ms to bound extra queueing. */
    const double excess_deviation = deviation - (double)work / 24.0;
    if (excess_deviation > 0) {
        const uint64_t guard = (uint64_t)fmin(2 * excess_deviation, fmin(3500000., work * 0.15));
        if (deadline > guard) deadline -= guard;
    }
    return deadline;
}
