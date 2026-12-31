/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_HUD_MODEL_H
#define READY_HUD_MODEL_H
#include <stdint.h>

/* In-process Swift -> Qt input. Spans are borrowed only during update_v2.
 * Offsets and lengths refer to bytes in one UTF-8 pool. Positions are in
 * logical panel units and colors are straight-alpha sRGB AARRGGBB. */
typedef struct { double x, y, width, height; } ReadyHUDBox;

typedef struct {
    ReadyHUDBox box;
    double fontSize;
    uint32_t offset, length, color, digits, weight; /* 0 regular, 1 bold, 2 semibold */
} ReadyHUDLabel;

typedef struct { double position, height; } ReadyHUDPoint;

typedef struct {
    uint32_t size;
    uint32_t left, top;
    double width, height, margin, opacity;
    const ReadyHUDLabel *labels;
    uint32_t labelCount;
    const uint8_t *text;
    uint32_t textBytes;
    ReadyHUDBox graph;
    double lineWidth;
    uint32_t caption, captionBytes;
    /* At most two series, GAME and OUT, stored consecutively. */
    const ReadyHUDPoint *points;
    uint32_t firstCount, firstColor, secondCount, secondColor;
} ReadyHUDModel;
#endif
