/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifndef READY_DISPLAY_COLOR_NO_PORT
#include "ReadyScanoutPort.h"
#endif
#ifdef __cplusplus
extern "C" {
#endif

#define READY_SCANOUT_COLOR_SYMBOL "ready_scanout_color_v1"
enum {
    READY_DISPLAY_COLOR_VERSION = 1,
    READY_HDR_OFF = 0, READY_HDR_AUTO = 1, READY_HDR_10 = 2,
    READY_SPACE_AUTO = 0, READY_SPACE_SRGB = 1, READY_SPACE_P3 = 2, READY_SPACE_BT2020 = 3,
    READY_COLOR_MAX_BPC = 1,    /* AMD ceiling, not the measured link depth */
    READY_COLOR_EXPLICIT = 2,   /* Driver enum request */
    READY_COLOR_FALLBACK = 4,
    READY_COLOR_XR24 = 0x34325258, READY_COLOR_XR30 = 0x30335258,
    READY_COLOR_XB30 = 0x30334258, READY_COLOR_AR30 = 0x30335241, READY_COLOR_AB30 = 0x30334241
};

/* The top two bits of a monitor pixel are always 11, including on planes
 * that interpret them as alpha. The page protocol has its own encoding tag. */
static inline int ready_display_is_10bit(uint32_t fourcc)
{
    return fourcc == READY_COLOR_XR30 || fourcc == READY_COLOR_XB30 ||
           fourcc == READY_COLOR_AR30 || fourcc == READY_COLOR_AB30;
}

static inline int ready_display_red_low(uint32_t fourcc)
{
    return fourcc == READY_COLOR_XB30 || fourcc == READY_COLOR_AB30;
}

/* KMS and the broker see the same immutable primary-plane modifier table.
 * Prefer an X format. NVIDIA can offer only the red-low ordering. */
static inline uint32_t ready_display_choose_10bit(void *context,
    size_t (*modifiers)(void *, uint32_t, uint64_t *, size_t))
{
    static const uint32_t formats[] = {READY_COLOR_XR30, READY_COLOR_XB30, READY_COLOR_AR30, READY_COLOR_AB30};
    for (unsigned i = 0; i < sizeof(formats) / sizeof(*formats); ++i)
        if (modifiers(context, formats[i], NULL, 0)) return formats[i];
    return 0;
}

/* Request and reply. Initialize flags to zero. On return depth is the
 * property request (0 for driver control); inspect mode.fourcc for storage.
 * HDR10 implies BT.2020 PQ. SDR uses sRGB transfer for sRGB and Display
 * P3 D65, and the BT.2020 SDR OETF for BT.2020 RGB output. AB3S pages
 * always use BT.2020 primaries with sRGB transfer until final conversion.
 * No request is proof of link training or actual signal depth. */
typedef struct {
    uint32_t version, size, depth, hdr, space, flags;
} ReadyDisplayColor;
#ifndef READY_DISPLAY_COLOR_NO_PORT
typedef int (*ReadySelectDisplayColor)(ReadyScanoutMode *mode, ReadyDisplayColor *color);
#endif

static inline int ready_display_color_valid(const ReadyDisplayColor *color)
{
    return color && color->version == READY_DISPLAY_COLOR_VERSION && color->size == sizeof(*color) &&
        (!color->depth || color->depth == 8 || color->depth == 10 || color->depth == 12) &&
        color->hdr <= READY_HDR_10 && color->space <= READY_SPACE_BT2020 && !color->flags;
}

/* After add fails close the lease and open a fresh one. Pass the last
 * negotiated color here to try again. A zero return means use the original
 * port.open XR24 mode without calling the color selector. */
static inline int ready_display_color_retry(ReadyDisplayColor *color)
{
    color->flags = 0;
    if (color->depth == 12) color->depth = 10;
    else if (color->hdr != READY_HDR_OFF) {
        color->hdr = READY_HDR_OFF;
        color->space = READY_SPACE_SRGB;
        color->depth = 10;
    } else if (color->space > READY_SPACE_SRGB) {
        color->space = READY_SPACE_SRGB;
        /* Zero in a reply means driver control. Never retry a rejected
         * eight-bit wide-gamut choice by promoting the framebuffer. */
        if (!color->depth) color->depth = 8;
    } else if (color->depth == 10) color->depth = 8;
    else return 0;
    return 1;
}

#ifdef __cplusplus
}
#endif
