/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#ifndef READY_KMS_PATTERN_H
#define READY_KMS_PATTERN_H

#include <stdint.h>
#include <stddef.h>

static inline int ready_kms_pattern(volatile uint32_t *buffer, uint64_t size, uint32_t pitch)
{
    /* Aligned stores only. On Apple silicon this can be a Device mapping. */
    if (!buffer || (uintptr_t)buffer % 4 || pitch < 1920 * 4 || pitch % 4 ||
        size < (uint64_t)pitch * 1080) return -1;
    const uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
                             0xff00ff, 0xff0000, 0x0000ff, 0x000000};
    for (unsigned y = 0; y < 1080; ++y) {
        volatile uint32_t *row = buffer + (size_t)y * (pitch / 4);
        for (unsigned x = 0; x < 1920; ++x) {
            uint32_t rgb = bars[x / 240];
            if (y >= 810) rgb = (x / 120) * 0x111111;
            if (x < 6 || y < 6 || x >= 1914 || y >= 1074) rgb = 0xffffff;
            row[x] = 0xff000000u | rgb;
        }
    }
    return 0;
}
#endif
