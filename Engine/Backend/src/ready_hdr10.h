/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* EDID 1.4 and CTA-861. Require individual capabilities for link depth,
 * colorimetry and HDR, even if they often appear on the same monitors. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct ready_sink_color {
    unsigned depth, tmds_khz;
    bool hdmi, dc30, dc36, frl, bt2020, p3, pq;
};

static inline bool ready_color_edid(const uint8_t *edid, size_t bytes, struct ready_sink_color *sink)
{
    static const uint8_t header[8] = {0, 255, 255, 255, 255, 255, 255, 0};
    *sink = (struct ready_sink_color){0};
    if (!edid || bytes < 128 || memcmp(edid, header, sizeof header) ||
        bytes != 128u * (edid[126] + 1u) || !(edid[20] & 128)) return false;
    const unsigned depth = (edid[20] >> 4) & 7;
    struct ready_sink_color found = {0};
    if (edid[18] == 1 && edid[19] >= 4 && depth && depth <= 6) found.depth = 4 + 2 * depth;
    for (size_t block = 0; block < bytes; block += 128) {
        const uint8_t *b = edid + block;
        uint8_t checksum = 0;
        for (unsigned i = 0; i < 128; ++i) checksum += b[i];
        if (checksum) return false;
        if (!block || b[0] != 2 || b[1] < 3 || !b[2]) continue;
        const unsigned end = b[2];
        if (end < 4 || end > 127) return false;
        for (unsigned i = 4; i < end;) {
            const unsigned length = b[i] & 31, tag = b[i] >> 5;
            if (i + length >= end) return false;
            if (tag == 7 && length >= 3) {
                if (b[i+1] == 5) {
                    found.bt2020 |= (b[i+2] & 0x80) != 0;
                    found.p3 |= (b[i+3] & 0x80) != 0;
                }
                if (b[i+1] == 6 && (b[i+2] & 4) && (b[i+3] & 1)) found.pq = true;
            }
            if (tag == 3 && length >= 3) {
                /* HDMI and HDMI Forum vendor data blocks. Do not treat
                 * YCbCr 4:2:0 depth flags as evidence for RGB. */
                unsigned clock = 0;
                if (b[i+1] == 3 && b[i+2] == 12 && !b[i+3]) {
                    found.hdmi = true;
                    if (length >= 6) {
                        found.dc30 |= (b[i+6] & 0x10) != 0;
                        found.dc36 |= (b[i+6] & 0x20) != 0;
                    }
                    if (length >= 7) clock = b[i+7] * 5000u;
                } else if (b[i+1] == 0xd8 && b[i+2] == 0x5d && b[i+3] == 0xc4 && length >= 7) {
                    clock = b[i+5] * 5000u;
                    found.frl |= (b[i+7] >> 4) != 0;
                }
                if (clock > found.tmds_khz) found.tmds_khz = clock;
            }
            i += 1 + length;
        }
    }
    *sink = found;
    return true;
}

static inline bool ready_hdr10_edid(const uint8_t *edid, size_t bytes, bool *ten_bit)
{
    struct ready_sink_color sink;
    const bool valid = ready_color_edid(edid, bytes, &sink);
    *ten_bit = valid && sink.depth >= 10;
    return valid && sink.pq && sink.bt2020;
}
