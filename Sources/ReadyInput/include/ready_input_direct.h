// SPDX-License-Identifier: GPL-3.0-only
/* The pads of a Linux title, read straight from memory.
 *
 * ready_socket.c keeps one page beside the pad socket (`pads`, /run/obelisk/pads in the
 * guest) with the newest state of each pad in XInput's own terms. Ready's XInput for
 * that Wine (Engine/LinuxWine/xinput) maps the page into the game: XInputGetState is a
 * read of memory, with no socket, winebus, hidclass, wineserver or thread in between.
 * The guest sees /run/obelisk read-only: the game only reads the page. Rumble goes the
 * way it always went, through Wine's own XInput and the socket.
 *
 * Shared between macOS (clang) and Windows (llvm-mingw): only fixed-size fields, no
 * pointers, and the __atomic builtins both compilers have. */
#ifndef READY_INPUT_DIRECT_H
#define READY_INPUT_DIRECT_H

#include <stdint.h>

#define READY_DIRECT_MAGIC   0x50495852u /* "RXIP" */
#define READY_DIRECT_VERSION 1u
#define READY_DIRECT_PADS    4u
#define READY_DIRECT_BYTES   16384u /* one host page: the guest maps it whole */
#define READY_DIRECT_NAME    "pads" /* beside the socket */

/* Every field of a pad between two even values of `sequence` belongs to one state. */
struct ready_direct_pad {
    uint32_t sequence;       /* odd while the host writes */
    uint32_t connected;      /* 0 or 1 */
    uint32_t packet;         /* XINPUT_STATE.dwPacketNumber: grows with every change */
    uint16_t buttons;        /* XInput bits, the guide button (0x0400) included */
    uint8_t  left_trigger, right_trigger;
    int16_t  lx, ly, rx, ry; /* XInput: Y grows upwards */
    uint8_t  battery;        /* percent, 255 unknown */
    uint8_t  charging;
    uint16_t reserved;
    uint64_t publish_time;   /* mach_absolute_time of the state, for measurements */
    uint8_t  spare[24];
};
_Static_assert(sizeof(struct ready_direct_pad) == 64, "ready_direct_pad layout");

struct ready_direct_page {
    uint32_t magic, version, bytes, writer_pid;
    uint32_t reserved[12];
    struct ready_direct_pad pads[READY_DIRECT_PADS];
};
_Static_assert(sizeof(struct ready_direct_page) <= READY_DIRECT_BYTES, "ready_direct_page size");

static inline uint32_t ready_direct_load(const uint32_t *word)
{
    return __atomic_load_n(word, __ATOMIC_ACQUIRE);
}

/* A consistent copy of one pad, or 0 after too many tries. */
static inline int ready_direct_read(const struct ready_direct_pad *pad, struct ready_direct_pad *out)
{
    for (int attempt = 0; attempt < 64; attempt++) {
        const uint32_t before = __atomic_load_n(&pad->sequence, __ATOMIC_ACQUIRE);
        if (before & 1) continue;
        __builtin_memcpy(out, (const void *)pad, sizeof(*out));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&pad->sequence, __ATOMIC_RELAXED) == before) return 1;
    }
    return 0;
}

#endif
