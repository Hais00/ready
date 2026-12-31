/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Ready controller bus: the shared memory between the process that owns the
 * physical controllers (the Ready launcher) and the processes that consume the
 * virtual ones (Wine's winebus and xinput).
 *
 * Plain C11 with no macOS header, because Engine/Wine carries a verbatim copy.
 * One writer per pad publishes complete states; any number of readers copy them
 * without a lock or a system call. Nothing here blocks the writer.
 */
#ifndef READY_INPUT_PROTOCOL_H
#define READY_INPUT_PROTOCOL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define READY_INPUT_MAGIC   0x504e4952u /* "RINP" */
#define READY_INPUT_VERSION 1u
#define READY_INPUT_PADS    4u
#define READY_INPUT_RING    64u          /* reports per pad, power of two */

#define READY_INPUT_OTHERS  16u          /* devices left to Windows, see ready_input_bus.others */

/* Environment of a consumer: "shm:/name" (POSIX shared memory) or "file:/path". */
#define READY_INPUT_BUS_ENV "READY_INPUT_BUS"

enum ready_input_button {
    READY_BUTTON_UP       = 1u << 0,
    READY_BUTTON_DOWN     = 1u << 1,
    READY_BUTTON_LEFT     = 1u << 2,
    READY_BUTTON_RIGHT    = 1u << 3,
    READY_BUTTON_START    = 1u << 4,  /* Options, Menu */
    READY_BUTTON_BACK     = 1u << 5,  /* Create, Share, View */
    READY_BUTTON_L3       = 1u << 6,
    READY_BUTTON_R3       = 1u << 7,
    READY_BUTTON_L1       = 1u << 8,
    READY_BUTTON_R1       = 1u << 9,
    READY_BUTTON_GUIDE    = 1u << 10, /* PS, Xbox */
    READY_BUTTON_TOUCHPAD = 1u << 11,
    READY_BUTTON_SOUTH    = 1u << 12, /* Cross, A: bits 0-9 and 12-15 match XInput */
    READY_BUTTON_EAST     = 1u << 13, /* Circle, B */
    READY_BUTTON_WEST     = 1u << 14, /* Square, X */
    READY_BUTTON_NORTH    = 1u << 15, /* Triangle, Y */
    READY_BUTTON_MUTE     = 1u << 16,
    READY_BUTTON_SHARE    = 1u << 17, /* Xbox Series Share */
    READY_BUTTON_PADDLE1  = 1u << 18, /* DualSense Edge: right back; Elite: P1 */
    READY_BUTTON_PADDLE2  = 1u << 19, /* left back; P2 */
    READY_BUTTON_PADDLE3  = 1u << 20, /* right Fn; P3 */
    READY_BUTTON_PADDLE4  = 1u << 21, /* left Fn; P4 */
};

enum ready_input_identity { /* what Windows sees */
    READY_IDENTITY_XBOX360   = 0, /* 045e:028e, XInput */
    READY_IDENTITY_DUALSHOCK4 = 1, /* 054c:09cc, HID */
    READY_IDENTITY_DUALSENSE = 2, /* 054c:0ce6, HID */
};

enum ready_input_capability {
    READY_CAP_RUMBLE           = 1u << 0,
    READY_CAP_TRIGGER_RUMBLE   = 1u << 1, /* Xbox impulse triggers */
    READY_CAP_ADAPTIVE_TRIGGER = 1u << 2,
    READY_CAP_LIGHTBAR         = 1u << 3,
    READY_CAP_PLAYER_LEDS      = 1u << 4,
    READY_CAP_TOUCHPAD         = 1u << 5,
    READY_CAP_MOTION           = 1u << 6,
    READY_CAP_BATTERY          = 1u << 7,
};

#define READY_TOUCH_ACTIVE 0x80000000u
/* bit 31 active, 24-30 contact id, 12-23 y (0-1079), 0-11 x (0-1919) */
#define READY_TOUCH(active, id, x, y) \
    (((active) ? READY_TOUCH_ACTIVE : 0u) | (((uint32_t)(id) & 0x7fu) << 24) | \
     (((uint32_t)(y) & 0xfffu) << 12) | ((uint32_t)(x) & 0xfffu))

/* One processed report. Sticks: right and up are positive, full scale 32767. */
struct ready_input_state {
    uint64_t arrival_time;  /* mach_absolute_time when the physical report arrived */
    uint64_t publish_time;  /* mach_absolute_time when it was published */
    uint32_t report;        /* sequence number of this state, equals ring position + 1 */
    uint32_t buttons;       /* enum ready_input_button */
    int16_t  lx, ly, rx, ry;
    uint16_t lt, rt;        /* 0 - 65535 */
    int16_t  gyro[3];       /* pitch, yaw, roll: calibrated, 1/16 degree per second */
    int16_t  accel[3];      /* calibrated, 1/8192 g */
    uint32_t sensor_time;   /* microseconds, wraps */
    uint32_t touch[2];      /* READY_TOUCH */
    uint8_t  battery;       /* percent, 255 unknown */
    uint8_t  charging;
    uint8_t  reserved[2];
};
_Static_assert(sizeof(struct ready_input_state) == 64, "ready_input_state layout");

struct ready_input_entry {
    _Atomic uint32_t sequence; /* 0 while written, else state.report */
    uint32_t reserved[15];
    struct ready_input_state state;
};
_Static_assert(sizeof(struct ready_input_entry) == 128, "ready_input_entry layout");

enum ready_feedback_field {
    READY_FEEDBACK_RUMBLE         = 1u << 0,
    READY_FEEDBACK_TRIGGER_RUMBLE = 1u << 1,
    READY_FEEDBACK_LEFT_TRIGGER   = 1u << 2,
    READY_FEEDBACK_RIGHT_TRIGGER  = 1u << 3,
    READY_FEEDBACK_LIGHTBAR       = 1u << 4,
    READY_FEEDBACK_PLAYER_LEDS    = 1u << 5,
    READY_FEEDBACK_MUTE_LED       = 1u << 6,
};

/* What the game asks of the controller. `valid` accumulates the fields ever set. */
struct ready_input_feedback {
    uint32_t valid;
    uint16_t low_motor, high_motor;         /* left heavy, right light */
    uint16_t left_trigger_motor, right_trigger_motor;
    uint8_t  left_trigger[11], right_trigger[11]; /* DualSense effect: mode + 10 parameters */
    uint8_t  red, green, blue;
    uint8_t  player_leds;
    uint8_t  mute_led;
    uint8_t  reserved[21];
};
_Static_assert(sizeof(struct ready_input_feedback) == 60, "ready_input_feedback layout");

/* Every mutable group sits on its own 128-byte cache line. */
struct ready_input_pad {
    /* Identity. `generation` changes on every connect, disconnect or identity
     * change: a consumer removes its device and creates it again. */
    _Alignas(128) _Atomic uint32_t generation; /* 0 never connected */
    _Atomic uint32_t connected;
    _Atomic uint32_t identity;                 /* enum ready_input_identity */
    _Atomic uint32_t capabilities;             /* enum ready_input_capability */
    uint32_t reserved[28];

    _Alignas(128) _Atomic uint32_t head;       /* last published report, 0 none */

    /* Written by consumers with the odd/even protocol of ready_input_feedback_*. */
    _Alignas(128) _Atomic uint32_t feedback_sequence;
    struct ready_input_feedback feedback;

    /* Latency probe: the last report handed to the game and when. */
    _Alignas(128) _Atomic uint32_t consumed_report;
    _Atomic uint64_t consumed_time;

    struct ready_input_entry ring[READY_INPUT_RING];
};

struct ready_input_bus {
    _Atomic uint32_t magic;     /* stored last, with release */
    uint32_t version;
    uint32_t size;              /* sizeof(struct ready_input_bus) */
    _Atomic uint32_t owner_pid; /* 0 when the owner has closed the bus */
    /* Wait words for os_sync_wait_on_address(..., SHARED). */
    _Alignas(128) _Atomic uint32_t activity;          /* any report or topology change */
    _Alignas(128) _Atomic uint32_t activity_waiters;
    _Alignas(128) _Atomic uint32_t feedback_activity; /* any feedback change */
    _Alignas(128) _Atomic uint32_t feedback_waiters;
    /* Game devices that are not pads (wheels, flight sticks) and that the owner has
     * looked at and left alone: IORegistry entry IDs, 0 for an empty place. A
     * consumer must not open any other physical game device. The generation changes
     * after the list did, together with `activity`. */
    _Alignas(128) _Atomic uint32_t others_generation;
    _Atomic uint64_t others[READY_INPUT_OTHERS];
    _Alignas(128) struct ready_input_pad pads[READY_INPUT_PADS];
};

/* Writer side, one thread per bus. Returns 1 when a waiter needs a wake. */
static inline int ready_input_publish(struct ready_input_bus *bus, unsigned index,
                                      struct ready_input_state *state)
{
    struct ready_input_pad *pad = &bus->pads[index];
    uint32_t report = atomic_load_explicit(&pad->head, memory_order_relaxed) + 1;
    if (!report) report = 1;
    struct ready_input_entry *entry = &pad->ring[(report - 1) & (READY_INPUT_RING - 1)];
    state->report = report;
    atomic_store_explicit(&entry->sequence, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy((void *)&entry->state, state, sizeof(*state));
    atomic_store_explicit(&entry->sequence, report, memory_order_release);
    atomic_store_explicit(&pad->head, report, memory_order_release);
    atomic_fetch_add_explicit(&bus->activity, 1, memory_order_seq_cst);
    return atomic_load_explicit(&bus->activity_waiters, memory_order_seq_cst) != 0;
}

/* Copies one report. 0: not published yet or already overwritten. */
static inline int ready_input_read(const struct ready_input_pad *pad, uint32_t report,
                                   struct ready_input_state *state)
{
    const struct ready_input_entry *entry = &pad->ring[(report - 1) & (READY_INPUT_RING - 1)];
    if (!report || atomic_load_explicit(&entry->sequence, memory_order_acquire) != report) return 0;
    memcpy(state, (const void *)&entry->state, sizeof(*state));
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&entry->sequence, memory_order_relaxed) == report;
}

static inline int ready_input_latest(const struct ready_input_pad *pad, struct ready_input_state *state)
{
    for (unsigned attempt = 0; attempt < 8; attempt++) {
        uint32_t head = atomic_load_explicit(&pad->head, memory_order_acquire);
        if (!head) return 0;
        if (ready_input_read(pad, head, state)) return 1;
    }
    return 0;
}

/* Consumers may be several (winebus and xinput in different processes): the odd
 * sequence is a short lock. A holder that died is overridden after `spins`. */
static inline uint32_t ready_input_feedback_begin(struct ready_input_pad *pad, unsigned spins)
{
    for (;;) {
        uint32_t sequence = atomic_load_explicit(&pad->feedback_sequence, memory_order_relaxed);
        if (sequence & 1) {
            if (spins) { spins--; continue; }
            if (atomic_compare_exchange_strong_explicit(&pad->feedback_sequence, &sequence, sequence + 2,
                                                        memory_order_acquire, memory_order_relaxed))
                { atomic_thread_fence(memory_order_release); return sequence + 2; }
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(&pad->feedback_sequence, &sequence, sequence + 1,
                                                  memory_order_acquire, memory_order_relaxed))
            { atomic_thread_fence(memory_order_release); return sequence + 1; }
    }
}

/* Returns 1 when the owner waits and needs a wake on bus->feedback_activity. */
static inline int ready_input_feedback_end(struct ready_input_bus *bus, struct ready_input_pad *pad,
                                           uint32_t locked)
{
    atomic_compare_exchange_strong_explicit(&pad->feedback_sequence, &locked, locked + 1,
                                            memory_order_release, memory_order_relaxed);
    atomic_fetch_add_explicit(&bus->feedback_activity, 1, memory_order_seq_cst);
    return atomic_load_explicit(&bus->feedback_waiters, memory_order_seq_cst) != 0;
}

static inline int ready_input_feedback_read(const struct ready_input_pad *pad, struct ready_input_feedback *out,
                                            uint32_t *sequence)
{
    for (unsigned attempt = 0; attempt < 64; attempt++) {
        uint32_t before = atomic_load_explicit(&pad->feedback_sequence, memory_order_acquire);
        if (before & 1) continue;
        memcpy(out, (const void *)&pad->feedback, sizeof(*out));
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&pad->feedback_sequence, memory_order_relaxed) == before) {
            *sequence = before;
            return 1;
        }
    }
    return 0;
}

static inline int ready_input_bus_valid(const struct ready_input_bus *bus)
{
    return atomic_load_explicit(&bus->magic, memory_order_acquire) == READY_INPUT_MAGIC &&
           bus->version == READY_INPUT_VERSION && bus->size == sizeof(*bus);
}

#endif
