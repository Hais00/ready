// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. clang -fobjc-arc -isystem "$VK/include" -framework Foundation darwin-queue.m
#import <Foundation/Foundation.h>
#include "../ReadyDarwinQueue.h"
#include <assert.h>

static void check_fifo(unsigned depth)
{
    ReadyDarwinQueue q = {.depth = depth};
    dispatch_semaphore_t permits = dispatch_semaphore_create(depth);
    q.permits = (__bridge void *)permits;
    for (unsigned i = 0; i < depth; ++i)
        assert(ready_arm_submit(&q, i, false, DISPATCH_TIME_NOW));
    assert(!ready_arm_submit(&q, depth, false, DISPATCH_TIME_NOW));
    assert(!q.pending && q.occupied == depth && q.peak == depth);
    for (unsigned i = 0; i < depth; ++i) ready_arm_release(&q);
    assert(q.occupied == 0 && !q.replaced);
}

static void check_mailbox(void)
{
    ReadyDarwinQueue q = {.depth = 2};
    dispatch_semaphore_t permits = dispatch_semaphore_create(2);
    q.permits = (__bridge void *)permits;
    assert(ready_arm_submit(&q, 0, true, DISPATCH_TIME_NOW));
    assert(ready_arm_claim(&q, 0));  // Active. The next frame may be replaced.
    assert(ready_arm_submit(&q, 1, true, DISPATCH_TIME_NOW));
    assert(ready_arm_submit(&q, 2, true, DISPATCH_TIME_NOW));
    assert(q.pending == 3 && q.accepted == 3 && q.peak == 2 && q.replaced == 1);
    ready_arm_release(&q); // Image 0 was processed.
    assert(!ready_arm_claim(&q, 1)); // Retire its waits, retain permit for 2.
    assert(ready_arm_claim(&q, 2));
    ready_arm_release(&q);
    assert(q.occupied == 0 && !q.pending);
}

static void stress(unsigned depth)
{
    ReadyDarwinQueue q = {.depth = depth};
    ReadyDarwinQueue *state = &q;
    dispatch_semaphore_t permits = dispatch_semaphore_create(depth);
    q.permits = (__bridge void *)permits;
    dispatch_queue_t worker = dispatch_queue_create("test.ready.darwin-queue", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t slots[3];
    for (unsigned i = 0; i < 3; ++i) slots[i] = dispatch_semaphore_create(1);
    __block unsigned completed = 0, last = 0;
    for (unsigned serial = 1; serial <= 12000; ++serial) {
        const unsigned image = serial % 3;
        dispatch_semaphore_t slot = slots[image];
        assert(!dispatch_semaphore_wait(slot, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
        assert(ready_arm_submit(&q, image, true, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)));
        dispatch_async(worker, ^{
            if (ready_arm_claim(state, image)) {
                ++completed;
                last = serial;
                ready_arm_release(state);
            }
            dispatch_semaphore_signal(slot);
        });
    }
    dispatch_sync(worker, ^{});
    assert(q.accepted == completed + q.replaced && last == q.accepted);
    assert(!q.pending && !q.occupied && q.peak <= depth);
}

int main(void)
{
    @autoreleasepool {
        ReadyPresentationPolicy p = {0};
        assert(ready_arm_mode(p, VK_PRESENT_MODE_MAILBOX_KHR) == VK_PRESENT_MODE_MAILBOX_KHR);
        p.mode = READY_MODE_IMMEDIATE;
        assert(ready_arm_mode(p, VK_PRESENT_MODE_FIFO_KHR) == VK_PRESENT_MODE_IMMEDIATE_KHR);
        p.mode = READY_MODE_FIFO;
        assert(ready_arm_mode(p, VK_PRESENT_MODE_IMMEDIATE_KHR) == VK_PRESENT_MODE_FIFO_KHR);
        p.mode = READY_MODE_MAILBOX;
        assert(ready_arm_mode(p, VK_PRESENT_MODE_FIFO_KHR) == VK_PRESENT_MODE_MAILBOX_KHR);
        p.flight = 3;
        assert(ready_arm_depth(p, 2) == 2 && ready_arm_depth(p, 8) == 3);
        check_mailbox();
        for (unsigned n = 1; n <= 3; ++n) {
            check_fifo(n);
            stress(n);
        }
        puts("Darwin queue FIFO, immediate, mailbox and depth 1..3 passed");
    }
}
