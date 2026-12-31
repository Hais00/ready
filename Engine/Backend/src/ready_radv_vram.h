/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * How RADV works around the link, for a client of the owner on an AMD card.
 *
 * A client sees no video memory (AMDSession.inc). What RADV wants to reach with the CPU ends
 * up in the Mac's memory, and the card reads it over the link. Two of those things need no
 * CPU at all, and the third is about what has to stay there. RADV has an option for each, off
 * in Mesa or only in Ready's patches (Engine/RADV):
 *
 *   dmashaders  the shader arenas become NO_CPU_ACCESS video memory and the card's own copy
 *               engine brings the code there. Otherwise every instruction that is not in the
 *               card's caches crosses the link. Stock RADV.
 *   eopvram     the signal of the end of the work before a barrier: the command processor
 *               writes it, then waits for it, with the pipeline idle, at every flush of the
 *               colour or depth caches on Vega, RDNA 1 and RDNA 2 (the RX 580 flushes them
 *               without a signal, RDNA 3 and later count on the chip). In the upload buffer
 *               that wait crosses the link after every barrier that empties the card's L2:
 *               1.2 us each (radv-eop-fence-in-vram.patch).
 *   ncl2        the command buffers stay in the Mac's memory, and the command processor fetches
 *               them through the L2. A barrier that empties all of it waits for the part that is
 *               on its way, 1.8 us with the pipeline idle. Emptying only the lines of ordinary
 *               memory does the same for the data and leaves the commands alone. Graphics queue
 *               of Vega only (radv-gfx9-nc-l2.patch).
 *
 * A RADV without the patches ignores their words.
 *
 * Ready turns them on for games, on the cards listed below. The variable of each one, 1 or 0,
 * chooses for any program and any card. What the user set in RADV_PERFTEST stays. */
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct ready_radv_option {
    const char *option, *variable;
    unsigned devices[4]; /* of vendor 1002, up to the first zero */
} ready_radv_options[] = {
    /* RX Vega 64, Cyberpunk 2077, 2560x1440 High: 33.8 -> 35.6 fps, 31 of 32 windows of 2 s
     * faster (2026-12-24). */
    {"dmashaders", "READY_AMD_SHADER_VRAM", {0x687f}},
    /* Same game and settings, 2026-12-25, one after the other: 34.2 -> 34.6 -> 34.7 fps, or 0.3
     * and 0.4 ms less for each frame, 26 and 29 of 32 windows faster than without. */
    {"eopvram", "READY_AMD_SIGNAL_VRAM", {0x687f}},
    {"ncl2", "READY_AMD_NC_L2", {0x687f}},
};

/* Whether a comma-separated list has this word. */
static inline bool ready_radv_listed(const char *list, const char *word)
{
    const size_t length = strlen(word);
    for (const char *at = list; at; at = strchr(at, ','), at += at != NULL)
        if (!strncmp(at, word, length) && (!at[length] || at[length] == ',')) return true;
    return false;
}

static inline void ready_radv_vram_defaults(unsigned device, bool game)
{
    for (size_t i = 0; i < sizeof(ready_radv_options) / sizeof(ready_radv_options[0]); ++i) {
        const struct ready_radv_option *o = &ready_radv_options[i];
        const char *choice = getenv(o->variable), *set = getenv("RADV_PERFTEST");
        bool on = false;
        if (choice && *choice) on = strcmp(choice, "0") != 0;
        else for (size_t j = 0; game && j < 4 && o->devices[j]; ++j) on = on || o->devices[j] == device;
        if (!on || (set && ready_radv_listed(set, o->option))) continue;
        char value[256];
        const int length = snprintf(value, sizeof(value), "%s%s%s", set ? set : "", set && *set ? "," : "", o->option);
        if (length < 0 || (size_t)length >= sizeof(value)) continue;
        setenv("RADV_PERFTEST", value, 1);
        fprintf(stderr, "%s on device=%04x\n", o->variable, device);
    }
}
