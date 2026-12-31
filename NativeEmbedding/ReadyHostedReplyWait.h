// SPDX-License-Identifier: GPL-3.0-only
// The game's requests to Ready. A slow host must not cost the user the game,
// and a dead one must not leave it hanging.
#ifndef READY_HOSTED_REPLY_WAIT_H
#define READY_HOSTED_REPLY_WAIT_H
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define RHG_REPLY_TOTAL_MS 30000u  // For one request, sending and answer.
#define RHG_REPLY_STEP_MS 1000u    // How often a waiting thread asks whether the host still exists.
#define RHG_REPLY_SLOW_MS 1000u

typedef enum {
    RHGReplyArrived,   // A message is in the buffer (or, after a send, it was queued).
    RHGReplyHostDead,  // The host process or its port is gone.
    RHGReplyDropped,   // A living host destroyed the request without answering.
    RHGReplyExpired,
    RHGReplyBroken,    // Any other Mach error.
} RHGReplyResult;

static inline uint32_t RHGReplyElapsedMS(uint64_t begun) {
    return (uint32_t)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - begun) / 1000000);
}
static inline int RHGReplyHostGone(mach_port_t host) {
    mach_port_type_t type = 0;
    return mach_port_type(mach_task_self(), host, &type) != KERN_SUCCESS || (type & MACH_PORT_TYPE_DEAD_NAME);
}
// One blocking send: the kernel wakes a sender of a full queue when the port dies.
static inline RHGReplyResult RHGSendRequest(mach_msg_header_t *message, mach_port_t host, uint64_t begun,
                                            uint32_t totalMS) {
    uint32_t spent = RHGReplyElapsedMS(begun);
    mach_msg_return_t result = mach_msg(message, MACH_SEND_MSG | MACH_SEND_TIMEOUT, message->msgh_size, 0,
                                        MACH_PORT_NULL, spent < totalMS ? totalMS - spent : 0, MACH_PORT_NULL);
    if (result == MACH_MSG_SUCCESS) return RHGReplyArrived;
    if (result == MACH_SEND_INVALID_DEST || RHGReplyHostGone(host)) return RHGReplyHostDead;
    return result == MACH_SEND_TIMED_OUT ? RHGReplyExpired : RHGReplyBroken;
}
// begun: before the request was sent. The thread sleeps in the kernel throughout.
static inline RHGReplyResult RHGAwaitReply(mach_msg_header_t *message, mach_msg_size_t size, mach_port_t receive,
                                           mach_port_t host, uint32_t operation, uint64_t begun,
                                           uint32_t stepMS, uint32_t totalMS) {
    RHGReplyResult outcome;
    for (;;) {
        // Asked before receiving: an answer queued by a host that then left still counts.
        const int gone = RHGReplyHostGone(host);
        const uint32_t spent = RHGReplyElapsedMS(begun);
        const uint32_t left = spent < totalMS ? totalMS - spent : 0;
        const mach_msg_return_t result = mach_msg(message, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, size, receive,
                                                  gone ? 0 : left < stepMS ? left : stepMS, MACH_PORT_NULL);
        if (result == MACH_MSG_SUCCESS) {
            // The kernel's notice that the reply right was destroyed unused.
            outcome = message->msgh_id != MACH_NOTIFY_SEND_ONCE ? RHGReplyArrived
                      : RHGReplyHostGone(host)                  ? RHGReplyHostDead
                                                                : RHGReplyDropped;
            break;
        }
        if (result != MACH_RCV_TIMED_OUT) { outcome = RHGReplyBroken; break; }
        if (gone) { outcome = RHGReplyHostDead; break; }
        if (!left) { outcome = RHGReplyExpired; break; }
    }
    const uint32_t spent = RHGReplyElapsedMS(begun);
    if (spent >= RHG_REPLY_SLOW_MS) {
        static const char *const ends[] = {"answered", "host-dead", "dropped", "expired", "failed"};
        fprintf(stderr, "READY_HOSTED_GAME slow host reply: op=%u ms=%u %s\n", operation, spent, ends[outcome]);
    }
    return outcome;
}
#endif
