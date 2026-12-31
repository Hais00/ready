// SPDX-License-Identifier: GPL-3.0-only
/* The shared rings of ready_pad_ring.h (helper <-> ReadyInput) without a device: layout
 * as the helper's Swift side addresses it, the VID/PID filter, wrap-around, a reader
 * left behind, torn-read protection, and the waiting flag deciding the wake-ups. */
#include "ready_pad_ring.h"

#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition, ...) do { checks++; if (!(condition)) { failures++; \
    printf("FAIL %s:%d %s  ", __func__, __LINE__, #condition); printf("" __VA_ARGS__); printf("\n"); } } while (0)

/* PadSharedLayout in Sources/ReadySensorsHelper/PadShared.swift. */
_Static_assert(sizeof(struct ready_pad_shared) == 41152, "size");
_Static_assert(sizeof(struct ready_pad_ring) == 20544, "ring size");
_Static_assert(sizeof(struct ready_pad_slot) == 80, "slot size");
_Static_assert(offsetof(struct ready_pad_shared, magic) == 0, "magic");
_Static_assert(offsetof(struct ready_pad_shared, version) == 4, "version");
_Static_assert(offsetof(struct ready_pad_shared, size) == 8, "size field");
_Static_assert(offsetof(struct ready_pad_shared, vendor) == 12, "vendor");
_Static_assert(offsetof(struct ready_pad_shared, product) == 14, "product");
_Static_assert(offsetof(struct ready_pad_shared, interface_number) == 16, "interface_number");
_Static_assert(offsetof(struct ready_pad_shared, in_endpoint) == 17, "in_endpoint");
_Static_assert(offsetof(struct ready_pad_shared, out_endpoint) == 18, "out_endpoint");
_Static_assert(offsetof(struct ready_pad_shared, original_interval) == 19, "original_interval");
_Static_assert(offsetof(struct ready_pad_shared, interval) == 20, "interval");
_Static_assert(offsetof(struct ready_pad_shared, usb_speed) == 21, "usb_speed");
_Static_assert(offsetof(struct ready_pad_shared, state) == 24, "state");
_Static_assert(offsetof(struct ready_pad_shared, error) == 28, "error");
_Static_assert(offsetof(struct ready_pad_shared, input) == 64, "input");
_Static_assert(offsetof(struct ready_pad_shared, output) == 64 + 20544, "output");
_Static_assert(offsetof(struct ready_pad_ring, head) == 0, "head");
_Static_assert(offsetof(struct ready_pad_ring, waiting) == 8, "waiting");
_Static_assert(offsetof(struct ready_pad_ring, slots) == 64, "slots");
_Static_assert(offsetof(struct ready_pad_slot, sequence) == 0, "sequence");
_Static_assert(offsetof(struct ready_pad_slot, length) == 4, "length");
_Static_assert(offsetof(struct ready_pad_slot, mach_time) == 8, "mach_time");
_Static_assert(offsetof(struct ready_pad_slot, data) == 16, "data");

static struct ready_pad_ring *new_ring(void)
{
    struct ready_pad_ring *ring = aligned_alloc(64, sizeof(*ring));
    memset(ring, 0, sizeof(*ring));
    return ring;
}

/* Report n: length 1 + n % 64, every byte (uint8_t)n, mach_time n. */
static void put_report(struct ready_pad_ring *ring, uint64_t n)
{
    uint8_t data[READY_PAD_REPORT_MAX];
    memset(data, (uint8_t)n, sizeof(data));
    ready_pad_ring_put(ring, data, 1 + (uint32_t)(n % READY_PAD_REPORT_MAX), n);
}

static int report_intact(const struct ready_pad_slot *slot)
{
    if (slot->length != 1 + slot->mach_time % READY_PAD_REPORT_MAX) return 0;
    for (uint32_t i = 0; i < slot->length; i++) if (slot->data[i] != (uint8_t)slot->mach_time) return 0;
    return 1;
}

static void test_capturable(void)
{
    const uint16_t sony[] = { 0x0ce6, 0x0df2, 0x05c4, 0x09cc };
    for (unsigned i = 0; i < 4; i++) CHECK(ready_pad_capturable(0x054c, sony[i]), "%04x", sony[i]);
    CHECK(!ready_pad_capturable(0x054c, 0x0ba0));  /* DualShock 4 USB wireless adaptor */
    CHECK(!ready_pad_capturable(0x045e, 0x028e));  /* Xbox 360 pad */
    CHECK(!ready_pad_capturable(0x045e, 0x0ce6));  /* a Sony PID on another vendor */
    CHECK(!ready_pad_capturable(0x054c, 0x0000));
    CHECK(!ready_pad_capturable(0x054c, 0x0268));  /* DualShock 3 */
    int accepted = 0;
    for (uint32_t product = 0; product <= 0xffff; product++) accepted += ready_pad_capturable(0x054c, (uint16_t)product);
    CHECK(accepted == 4, "%d products of 054C accepted", accepted);
}

static void test_wrap_around(void)
{
    struct ready_pad_ring *ring = new_ring();
    struct ready_pad_slot slot;
    uint64_t tail = 0, expected = 0;
    CHECK(!ready_pad_ring_get(ring, &tail, &slot), "empty ring");
    for (int batch = 0; batch < 12; batch++) {
        for (int i = 0; i < 100; i++) put_report(ring, expected + (uint64_t)i);
        for (int i = 0; i < 100; i++) {
            CHECK(ready_pad_ring_get(ring, &tail, &slot));
            CHECK(slot.mach_time == expected && report_intact(&slot), "got %llu, wanted %llu",
                  (unsigned long long)slot.mach_time, (unsigned long long)expected);
            expected++;
        }
        CHECK(!ready_pad_ring_get(ring, &tail, &slot));
    }
    CHECK(atomic_load(&ring->head) == 1200 && tail == 1200);
    CHECK(atomic_load(&ring->slots[0].sequence) == 2 * 5, "slot 0 written 5 times: %u", atomic_load(&ring->slots[0].sequence));
    free(ring);
}

static void test_left_behind(void)
{
    struct ready_pad_ring *ring = new_ring();
    struct ready_pad_slot slot;
    uint64_t tail = 0;
    for (uint64_t n = 0; n < 1000; n++) put_report(ring, n);
    uint64_t first = UINT64_MAX, last = 0, count = 0;
    while (ready_pad_ring_get(ring, &tail, &slot)) {
        if (first == UINT64_MAX) first = slot.mach_time;
        CHECK(report_intact(&slot));
        CHECK(count == 0 || slot.mach_time == last + 1);
        last = slot.mach_time;
        count++;
    }
    /* It jumps to the newest SLOTS - 1 (the slot after head may be being rewritten). */
    CHECK(first == 1000 - READY_PAD_RING_SLOTS + 1 && last == 999 && count == READY_PAD_RING_SLOTS - 1,
          "first %llu last %llu count %llu", (unsigned long long)first, (unsigned long long)last, (unsigned long long)count);
    free(ring);
}

/* A slot whose sequence is odd is being written: the reader must not return it. */
/* Fills slot `index` as a writer would, without touching its sequence. */
static void put_report_at(struct ready_pad_ring *ring, unsigned index, uint64_t n)
{
    struct ready_pad_slot *slot = &ring->slots[index];
    slot->mach_time = n;
    slot->length = 1 + (uint32_t)(n % READY_PAD_REPORT_MAX);
    memset(slot->data, (uint8_t)n, sizeof(slot->data));
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void test_odd_sequence(void)
{
    struct ready_pad_ring *ring = new_ring();
    struct ready_pad_slot slot;
    uint64_t tail = 0;
    put_report(ring, 5);
    /* The writer is half way through slot 0 (garbage so far): the reader neither waits
     * forever nor takes it, and gets nothing until the slot is whole. */
    const uint32_t whole = atomic_load(&ring->slots[0].sequence);
    atomic_store(&ring->slots[0].sequence, whole + 1);
    memset(ring->slots[0].data, 0xee, 10);
    double start = now();
    CHECK(!ready_pad_ring_get(ring, &tail, &slot) && tail == 0, "took a slot being written");
    CHECK(now() - start < 0.01, "a busy slot held the reader %.3f s", now() - start);
    /* The writer finishes the same lap's slot: now it comes out whole. */
    put_report_at(ring, 0, 77);
    atomic_store(&ring->slots[0].sequence, whole);
    CHECK(ready_pad_ring_get(ring, &tail, &slot) && tail == 1, "the finished slot");
    CHECK(slot.mach_time == 77 && report_intact(&slot), "got the finished report");
    free(ring);
}

/* Writer as fast as it goes, reader behind it: every report read is whole. */
static struct ready_pad_ring *race_ring;
static _Atomic int race_done;
static const uint64_t race_reports = 3000000;

static void *race_writer(void *argument)
{
    (void)argument;
    for (uint64_t n = 0; n < race_reports; n++) put_report(race_ring, n);
    atomic_store(&race_done, 1);
    return NULL;
}

static void test_torn_reads(void)
{
    race_ring = new_ring();
    pthread_t thread;
    pthread_create(&thread, NULL, race_writer, NULL);
    struct ready_pad_slot slot;
    uint64_t tail = 0, read = 0, torn = 0, backwards = 0, last = 0;
    for (;;) {
        int done = atomic_load(&race_done);
        while (ready_pad_ring_get(race_ring, &tail, &slot)) {
            if (!report_intact(&slot)) torn++;
            if (read && slot.mach_time <= last) backwards++;
            last = slot.mach_time;
            read++;
        }
        if (done) break;
    }
    pthread_join(thread, NULL);
    CHECK(torn == 0, "%llu torn reports of %llu", (unsigned long long)torn, (unsigned long long)read);
    CHECK(last == race_reports - 1, "last %llu", (unsigned long long)last);
    printf("  torn-read race: %llu reports read of %llu written, %llu out of order (reader lapped)\n",
           (unsigned long long)read, (unsigned long long)race_reports, (unsigned long long)backwards);
    free(race_ring);
}

static void test_waiting_flag(void)
{
    struct ready_pad_ring *ring = new_ring();
    uint8_t byte = 1;
    CHECK(ready_pad_ring_put(ring, &byte, 1, 0) == 0, "nobody waits: no wake");
    atomic_store(&ring->waiting, 1);
    CHECK(ready_pad_ring_put(ring, &byte, 1, 0) == 1, "reader waits: wake");
    atomic_store(&ring->waiting, 0);
    CHECK(ready_pad_ring_put(ring, &byte, 1, 0) == 0);
    free(ring);
}

/* The sleep/wake protocol across threads: the reader sets waiting, looks at head again,
 * then sleeps on its pipe; the writer writes a byte when put says the reader waits. No
 * wake-up may be lost (poll would time out). */
static int wake_pipe[2];
static struct ready_pad_ring *wake_ring;
static const uint64_t wake_reports = 20000;
static _Atomic uint64_t wakes_sent;

static void *wake_writer(void *argument)
{
    (void)argument;
    for (uint64_t n = 0; n < wake_reports; n++) {
        put_report(wake_ring, n);
        /* put_report hides the result: redo the decision as put does it. */
        if (atomic_load_explicit(&wake_ring->waiting, memory_order_seq_cst)) {
            uint8_t byte = 1;
            if (write(wake_pipe[1], &byte, 1) == 1) atomic_fetch_add(&wakes_sent, 1);
        }
        if (n % 64 == 0) usleep(50);
    }
    return NULL;
}

static void test_wake_protocol(void)
{
    wake_ring = new_ring();
    CHECK(pipe(wake_pipe) == 0);
    pthread_t thread;
    pthread_create(&thread, NULL, wake_writer, NULL);
    struct ready_pad_slot slot;
    uint64_t tail = 0, read_count = 0, sleeps = 0, timeouts = 0;
    while (read_count < wake_reports) {
        if (ready_pad_ring_get(wake_ring, &tail, &slot)) {
            CHECK(slot.mach_time == read_count && report_intact(&slot));
            read_count++;
            continue;
        }
        atomic_store_explicit(&wake_ring->waiting, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&wake_ring->head, memory_order_seq_cst) == tail) {
            struct pollfd pfd = { wake_pipe[0], POLLIN, 0 };
            sleeps++;
            if (poll(&pfd, 1, 2000) == 0) { timeouts++; break; }
            uint8_t bytes[256];
            (void)read(wake_pipe[0], bytes, sizeof(bytes));
        }
        atomic_store_explicit(&wake_ring->waiting, 0, memory_order_seq_cst);
    }
    pthread_join(thread, NULL);
    CHECK(timeouts == 0, "lost wake-up after %llu reports", (unsigned long long)read_count);
    CHECK(read_count == wake_reports);
    printf("  wake protocol: %llu reports, %llu sleeps, %llu bytes written\n", (unsigned long long)read_count,
           (unsigned long long)sleeps, (unsigned long long)atomic_load(&wakes_sent));
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    free(wake_ring);
}

int main(void)
{
    test_capturable();
    test_wrap_around();
    test_left_behind();
    test_odd_sequence();
    test_torn_reads();
    test_waiting_flag();
    test_wake_protocol();
    printf("ring_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
