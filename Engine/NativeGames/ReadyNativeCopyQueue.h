/* SPDX-License-Identifier: GPL-3.0-only
 * The card's own copy engine for a native game's uploads, on AMD.
 *
 * The renderer brings the bytes that shaders read over the link on a queue beside the graphics one: a
 * copy-only queue when the driver offers one, else a compute queue (early.rs in metal2vulkan). On a compute
 * queue RADV copies with shaders: they take the card's units from the frame, and every barrier between two
 * copies empties the L2 that the frame is drawn through. The copy engine (SDMA) does neither.
 *
 * RADV has that queue but hides it, unless the application is known to upload this way: Mesa turns it on by
 * itself for such a game (radv_enable_transfer_queue in 01-radv-performance.conf). For any other the option
 * is RADV_EXPERIMENTAL=transfer_queue, which this asks for, before the driver reads it. The two words for
 * video are those of ready_radv_video.h, which leaves a value that is already there alone.
 *
 * By itself only on the cards listed here, where it was measured. READY_AMD_COPY_QUEUE, 1 or 0, chooses for any.
 * What the user set in RADV_EXPERIMENTAL stays. */
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Whether it was asked for. `card` is READY_SHARED_GPU, "1002:687f". */
static inline bool ready_native_copy_queue(const char *card)
{
    static const unsigned listed[] = {0x687f}; /* RX Vega 64 */
    unsigned vendor = 0, device = 0;
    if (!card || sscanf(card, "%x:%x", &vendor, &device) != 2 || vendor != 0x1002) return false;
    const char *choice = getenv("READY_AMD_COPY_QUEUE");
    bool on = false;
    if (choice && *choice) on = strcmp(choice, "0") != 0;
    else for (size_t i = 0; i < sizeof(listed) / sizeof(*listed); ++i) on = on || listed[i] == device;
    if (!on || getenv("RADV_EXPERIMENTAL")) return false;
    setenv("RADV_EXPERIMENTAL", "video_decode,video_encode,transfer_queue", 1);
    fprintf(stderr, "READY_AMD_COPY_QUEUE on device=%04x\n", device);
    return true;
}
