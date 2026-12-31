// SPDX-License-Identifier: GPL-3.0-only
/* The shared memory between Ready's root helper, which holds a Sony pad's whole USB
 * device in the exclusive mode, and ReadyInput (READY_PATH_USB in ready_link.c).
 *
 * One mapping per captured pad: a header, the ring of input reports (helper -> Ready)
 * and the ring of output reports (Ready -> helper, for the interrupt OUT endpoint).
 * The helper creates it, sends the file descriptor once over XPC together with two
 * wake pipes, and never maps anything of Ready's. Each ring has one writer and one
 * reader; the writer publishes a slot with `sequence` (odd while written) and then
 * moves `head`; the reader keeps its own tail and takes slots up to head. A reader
 * that falls more than READY_PAD_RING_SLOTS behind skips to the newest slots.
 *
 * Wake-ups: after publishing, the writer writes one byte to the other side's pipe only
 * when that side's `waiting` flag is set (it sets it before it sleeps and looks at head
 * again). Feature reports (GET_REPORT/SET_REPORT on the control pipe) stay XPC calls:
 * they are rare.
 *
 * Plain C11 atomics, fixed sizes: the same header is compiled by the helper and by
 * ReadyInput. */
#ifndef READY_PAD_RING_H
#define READY_PAD_RING_H

#include <stdatomic.h>
#include <stdint.h>

#define READY_PAD_RING_MAGIC   0x47525052u /* "RPRG" */
#define READY_PAD_RING_VERSION 1u
#define READY_PAD_RING_SLOTS   256u        /* power of two */
#define READY_PAD_REPORT_MAX   64u         /* the interrupt endpoints' wMaxPacketSize */

/* Why the helper let go of the device, or 0 while it holds it. */
enum ready_pad_ring_state {
    READY_PAD_RING_HELD     = 0,
    READY_PAD_RING_RELEASED = 1, /* Ready asked, or its connection went away */
    READY_PAD_RING_GONE     = 2, /* unplugged */
    READY_PAD_RING_FAILED   = 3, /* see `error` (IOReturn) */
};

struct ready_pad_slot {
    _Atomic uint32_t sequence;   /* odd while the writer fills the slot */
    uint32_t length;             /* bytes of `data`; data[0] is the report ID, as IOHID gives it */
    uint64_t mach_time;          /* mach_absolute_time when the transfer completed */
    uint8_t  data[READY_PAD_REPORT_MAX];
};

struct ready_pad_ring {
    _Alignas(64) _Atomic uint64_t head;      /* slots published, ever */
    _Atomic uint32_t waiting;                /* the reader sleeps on its pipe */
    uint32_t reserved[13];
    struct ready_pad_slot slots[READY_PAD_RING_SLOTS];
};

struct ready_pad_shared {
    uint32_t magic, version, size;           /* size: sizeof(struct ready_pad_shared) */
    uint16_t vendor, product;
    uint8_t  interface_number;               /* the HID interface, from the descriptors */
    uint8_t  in_endpoint, out_endpoint;
    uint8_t  original_interval, interval;    /* bInterval before and after AdjustPipe */
    uint8_t  usb_speed;                      /* 1 full, 2 high */
    uint16_t reserved0;
    _Atomic uint32_t state;                  /* enum ready_pad_ring_state */
    int32_t  error;                          /* IOReturn with READY_PAD_RING_FAILED */
    uint32_t reserved[8];
    struct ready_pad_ring input;             /* helper -> Ready */
    struct ready_pad_ring output;            /* Ready -> helper: whole output reports, ID first */
};

/* Writer: fills the next slot and publishes it. Returns 1 when the reader waits and
 * needs a byte on its pipe. */
static inline int ready_pad_ring_put(struct ready_pad_ring *ring, const void *data, uint32_t length, uint64_t mach_time)
{
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    struct ready_pad_slot *slot = &ring->slots[head % READY_PAD_RING_SLOTS];
    uint32_t sequence = atomic_load_explicit(&slot->sequence, memory_order_relaxed);
    if (length > READY_PAD_REPORT_MAX) length = READY_PAD_REPORT_MAX;
    atomic_store_explicit(&slot->sequence, sequence | 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    slot->length = length;
    slot->mach_time = mach_time;
    for (uint32_t i = 0; i < length; i++) slot->data[i] = ((const uint8_t *)data)[i];
    atomic_store_explicit(&slot->sequence, (sequence | 1u) + 1u, memory_order_release);
    atomic_store_explicit(&ring->head, head + 1, memory_order_seq_cst);
    return atomic_load_explicit(&ring->waiting, memory_order_seq_cst) != 0;
}

/* Reader: copies slot `*tail` if it is published. Returns 1 with a report, 0 when the
 * ring is empty or the writer is busy with that slot (try again after the next wake).
 * Slot k of lap n holds sequence 2(n+1) once written, so a reader that the writer
 * lapped while it copied sees another sequence and jumps to the oldest slot still
 * there: reports never come out of order. The other side may be hostile: bounded. */
static inline int ready_pad_ring_get(struct ready_pad_ring *ring, uint64_t *tail, struct ready_pad_slot *out)
{
    for (unsigned attempt = 0; attempt < 64; attempt++) {
        uint64_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
        if (*tail >= head) return 0;
        if (head - *tail > READY_PAD_RING_SLOTS) *tail = head - READY_PAD_RING_SLOTS + 1;
        struct ready_pad_slot *slot = &ring->slots[*tail % READY_PAD_RING_SLOTS];
        const uint32_t expected = (uint32_t)(2u * (*tail / READY_PAD_RING_SLOTS + 1u));
        uint32_t before = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        if (before & 1u) continue;
        if (before != expected) {
            if ((int32_t)(before - expected) > 0) *tail = head > READY_PAD_RING_SLOTS ? head - READY_PAD_RING_SLOTS + 1 : head;
            continue;
        }
        out->length = slot->length;
        out->mach_time = slot->mach_time;
        for (uint32_t i = 0; i < READY_PAD_REPORT_MAX; i++) out->data[i] = slot->data[i];
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&slot->sequence, memory_order_relaxed) != before) continue;
        if (out->length > READY_PAD_REPORT_MAX) out->length = READY_PAD_REPORT_MAX;
        (*tail)++;
        return 1;
    }
    return 0;
}

/* shm_open is variadic, which Swift cannot call. */
#include <fcntl.h>
#include <sys/mman.h>
static inline int ready_pad_shm_open(const char *name, int flags, unsigned mode)
{
    return shm_open(name, flags, (mode_t)mode);
}

/* Only these may be captured: DualSense, DualSense Edge, DualShock 4 v1 and v2 (the
 * Sony families of ready_reports.c), and only on USB. */
static inline int ready_pad_capturable(uint16_t vendor, uint16_t product)
{
    return vendor == 0x054c && (product == 0x0ce6 || product == 0x0df2 || product == 0x05c4 || product == 0x09cc);
}

#endif
