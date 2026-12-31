// SPDX-License-Identifier: GPL-3.0-only
// The game's wait for Ready against a fake host: late, silent, leaving or dead.
#include "ReadyHostedReplyWait.h"
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef enum { Answer, Silent, Drop, DiePlain, DieHoldingPort, AnswerAndLeave } Behaviour;
typedef struct { mach_port_t port; Behaviour what; unsigned afterMS; mach_msg_header_t held; } Host;
typedef struct { mach_msg_header_t h; char trailer[128]; } Buffer;

static void *serve(void *context) {
    Host *host = context;
    Buffer in = {0};
    CHECK(mach_msg(&in.h, MACH_RCV_MSG, 0, sizeof in, host->port, 0, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    host->held = in.h;
    usleep(host->afterMS * 1000);
    mach_msg_header_t reply = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                               .msgh_size = sizeof reply, .msgh_remote_port = in.h.msgh_remote_port};
    switch (host->what) {
    case Answer:
    case AnswerAndLeave:
        CHECK(mach_msg(&reply, MACH_SEND_MSG, sizeof reply, 0, 0, 0, 0) == MACH_MSG_SUCCESS);
        break;
    case Drop: mach_msg_destroy(&in.h); break;
    case DiePlain:       // As a dying task: the port goes, then the right it held.
        mach_port_mod_refs(mach_task_self(), host->port, MACH_PORT_RIGHT_RECEIVE, -1);
        mach_msg_destroy(&in.h);
        return NULL;
    case DieHoldingPort: // Only the port: no notice ever arrives.
    case Silent: break;
    }
    if (host->what == AnswerAndLeave || host->what == DieHoldingPort)
        mach_port_mod_refs(mach_task_self(), host->port, MACH_PORT_RIGHT_RECEIVE, -1);
    return NULL;
}

static mach_port_t newHost(Host *host) {
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &host->port) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(mach_task_self(), host->port, host->port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    return host->port;
}
static mach_msg_header_t request(mach_port_t to, mach_port_t reply) {
    return (mach_msg_header_t){.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                               .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = to,
                               .msgh_local_port = reply};
}
static uint64_t cpuNS(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

static void exchange(const char *name, Behaviour what, unsigned afterMS, unsigned totalMS,
                     RHGReplyResult expected, unsigned atLeast, unsigned atMost) {
    Host host = {.what = what, .afterMS = afterMS};
    const mach_port_t to = newHost(&host);
    mach_port_t reply;
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, serve, &host));
    const uint64_t begun = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), cpu = cpuNS();
    mach_msg_header_t message = request(to, reply);
    CHECK(RHGSendRequest(&message, to, begun, totalMS) == RHGReplyArrived);
    Buffer in = {0};
    const RHGReplyResult result = RHGAwaitReply(&in.h, sizeof in, reply, to, 4, begun, 100, totalMS);
    const unsigned ms = RHGReplyElapsedMS(begun);
    const double cpuMS = (cpuNS() - cpu) / 1e6;
    printf("%-34s result=%d ms=%u thread_cpu_ms=%.2f\n", name, result, ms, cpuMS);
    CHECK(result == expected && ms >= atLeast && ms <= atMost && cpuMS < 20);
    pthread_join(thread, NULL);
    mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
}

typedef struct { mach_port_t port; unsigned afterMS; } Death;
static void *dieLater(void *context) {
    const Death *death = context;
    usleep(death->afterMS * 1000);
    mach_port_mod_refs(mach_task_self(), death->port, MACH_PORT_RIGHT_RECEIVE, -1);
    return NULL;
}
// A host that stopped reading: the queue fills and the send itself waits.
static void fullQueue(const char *name, unsigned diesAfterMS, RHGReplyResult expected) {
    Host host = {0};
    const mach_port_t to = newHost(&host);
    mach_port_t reply;
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    mach_msg_header_t message;
    for (;;) {
        message = request(to, MACH_PORT_NULL);
        message.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
        if (mach_msg(&message, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof message, 0, 0, 0, 0)) break;
    }
    Death death = {to, diesAfterMS};
    pthread_t thread;
    if (diesAfterMS) CHECK(!pthread_create(&thread, NULL, dieLater, &death));
    const uint64_t begun = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    message = request(to, reply);
    RHGReplyResult result = RHGSendRequest(&message, to, begun, 600);
    // XNU may report a send to a port that died meanwhile as done.
    if (result == RHGReplyArrived) {
        Buffer in = {0};
        result = RHGAwaitReply(&in.h, sizeof in, reply, to, 4, begun, 100, 600);
    }
    printf("%-34s result=%d ms=%u\n", name, result, RHGReplyElapsedMS(begun));
    CHECK(result == expected && RHGReplyElapsedMS(begun) < 1000);
    if (diesAfterMS) pthread_join(thread, NULL);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    exchange("answers at once", Answer, 0, 3000, RHGReplyArrived, 0, 200);
    exchange("answers after 1.3 s (logged)", Answer, 1300, 3000, RHGReplyArrived, 1300, 1700);
    exchange("never answers", Silent, 0, 700, RHGReplyExpired, 700, 900);
    exchange("drops the request, alive", Drop, 150, 3000, RHGReplyDropped, 150, 400);
    exchange("dies, reply right destroyed", DiePlain, 250, 3000, RHGReplyHostDead, 250, 500);
    exchange("dies, no notice", DieHoldingPort, 250, 3000, RHGReplyHostDead, 250, 500);
    exchange("answers, then leaves", AnswerAndLeave, 250, 3000, RHGReplyArrived, 250, 500);
    fullQueue("queue full, host dies", 250, RHGReplyHostDead);
    fullQueue("queue full, never read", 0, RHGReplyExpired);
    puts("reply wait: OK");
    return 0;
}
