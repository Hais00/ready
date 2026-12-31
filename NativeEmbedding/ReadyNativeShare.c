// SPDX-License-Identifier: GPL-3.0-only
// Blocks arrive as Mach memory entries. Every message is untrusted input: it
// is mapped only when its whole shape, the nonce and the bounds are exact.
#include "ReadyNativeShare.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t entry;
    uint64_t nonce, id, length;
} BlockMessage;
_Static_assert(sizeof(BlockMessage) == 64, "shared block message");

enum { kBuckets = 4096, kBlockLimit = 1 << 16, kDrainLimit = 2048, kPeekMS = 10 };
#define kMaxBlock (UINT64_C(1) << 36)
#define kWaitNS UINT64_C(3000000000)

typedef struct Block {
    struct Block *next;
    uint64_t id, length;
    mach_vm_address_t base;
    bool adopted;       // Someone else's mapping.
} Block;

// Receiving and mapping happen under this lock and never block in it.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Block *buckets[kBuckets];
static size_t blocks;
static mach_port_t service;
static uint64_t expected;

static Block **slot(uint64_t id)
{
    Block **link = &buckets[(id * UINT64_C(0x9e3779b97f4a7c15)) >> 52];
    while (*link && (*link)->id != id) link = &(*link)->next;
    return link;
}

static void mapLocked(const BlockMessage *m)
{
    if (!(m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || m->header.msgh_size != sizeof(*m) ||
        m->header.msgh_id != 0 || m->body.msgh_descriptor_count != 1 ||
        m->entry.type != MACH_MSG_PORT_DESCRIPTOR || m->entry.disposition != MACH_MSG_TYPE_PORT_SEND ||
        !MACH_PORT_VALID(m->entry.name) || m->nonce != expected || !m->id || !m->length ||
        m->length > kMaxBlock || m->length % (uint64_t)getpagesize() || blocks >= kBlockLimit) return;
    Block **link = slot(m->id);
    if (*link) return;
    Block *block = calloc(1, sizeof(*block));
    if (!block) return;
    // The alignment matches the renderer's 64 KiB block granularity.
    if (mach_vm_map(mach_task_self(), &block->base, m->length, 0xffff, VM_FLAGS_ANYWHERE, m->entry.name, 0, FALSE,
                    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) != KERN_SUCCESS) {
        free(block);
        return;
    }
    block->id = m->id;
    block->length = m->length;
    *link = block;
    ++blocks;
}

// Takes what is queued now. Oversized messages are destroyed by the kernel.
static void drainLocked(void)
{
    for (unsigned i = 0; service && i < kDrainLimit; ++i) {
        struct { BlockMessage message; mach_msg_trailer_t trailer; } in;
        memset(&in, 0, sizeof(in));
        mach_msg_return_t got = mach_msg(&in.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(in),
                                         service, 0, MACH_PORT_NULL);
        if (got == MACH_RCV_TOO_LARGE) continue;
        if (got != MACH_MSG_SUCCESS) return;
        mapLocked(&in.message);
        // The mapping holds its own reference: every received right goes.
        mach_msg_destroy(&in.message.header);
    }
}

bool RNSAdopt(uint64_t id, void *base, uint64_t length)
{
    Block *block = id && base && length ? calloc(1, sizeof(*block)) : NULL;
    if (!block) return false;
    *block = (Block){.id = id, .length = length, .base = (mach_vm_address_t)base, .adopted = true};
    pthread_mutex_lock(&lock);
    Block **link = slot(id);
    const bool fresh = !*link;
    if (fresh) {
        *link = block;
        ++blocks;
    }
    pthread_mutex_unlock(&lock);
    if (!fresh) free(block);
    return fresh;
}

bool RNSPrepare(char name[128], uint64_t *nonce)
{
    if (!name || !nonce) return false;
    pthread_mutex_lock(&lock);
    bool ok = false;
    if (!service) {
        uint8_t random[16];
        arc4random_buf(random, sizeof(random));
        arc4random_buf(&expected, sizeof(expected));
        int used = snprintf(name, 128, "app.ready.native.%d.", getpid());
        for (unsigned i = 0; i < sizeof(random); ++i)
            used += snprintf(name + used, 128 - (size_t)used, "%02x", random[i]);
        mach_port_t port = MACH_PORT_NULL;
        if (bootstrap_check_in(bootstrap_port, name, &port) == KERN_SUCCESS) {
            // The renderer sends before it replies, so the short default queue
            // would stall it while several threads create at once.
            mach_port_limits_t limits = {.mpl_qlimit = MACH_PORT_QLIMIT_LARGE};
            mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO,
                (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
            service = port;
            *nonce = expected;
            ok = true;
        }
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void *RNSBlock(uint64_t id)
{
    if (!id) return NULL;
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + kWaitNS;
    for (;;) {
        pthread_mutex_lock(&lock);
        Block *block = *slot(id);
        if (!block) {
            drainLocked();
            block = *slot(id);
        }
        void *base = block ? (void *)block->base : NULL;
        mach_port_t port = service;
        pthread_mutex_unlock(&lock);
        if (base || !port || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) return base;
        // Sleep until something is queued, without taking it: only the drain
        // above receives. The bound covers a message another thread took.
        mach_msg_header_t peek;
        mach_msg(&peek, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT, 0, sizeof(peek), port, kPeekMS,
                 MACH_PORT_NULL);
    }
}

uint64_t RNSLength(uint64_t id)
{
    pthread_mutex_lock(&lock);
    Block *block = *slot(id);
    uint64_t length = block ? block->length : 0;
    pthread_mutex_unlock(&lock);
    return length;
}

static void unmapLocked(Block **link)
{
    Block *block = *link;
    *link = block->next;
    if (!block->adopted) mach_vm_deallocate(mach_task_self(), block->base, block->length);
    free(block);
    --blocks;
}

void RNSForget(uint64_t id)
{
    pthread_mutex_lock(&lock);
    // The block's message may still be queued. Left there, a later drain
    // would map memory that nobody will ever unmap.
    drainLocked();
    Block **link = slot(id);
    if (*link) unmapLocked(link);
    pthread_mutex_unlock(&lock);
}

void RNSClose(void)
{
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < kBuckets; ++i)
        while (buckets[i]) unmapLocked(&buckets[i]);
    if (service) mach_port_mod_refs(mach_task_self(), service, MACH_PORT_RIGHT_RECEIVE, -1);
    service = MACH_PORT_NULL;
    expected = 0;
    pthread_mutex_unlock(&lock);
}
