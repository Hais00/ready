/* SPDX-License-Identifier: GPL-3.0-only */
/* Deterministic callback tests. No audio devices or permissions. */
#include "ReadyLinuxAudioRing.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    const unsigned widths[] = {0, 2, 3, 4, 4, 1};
    for (unsigned format = pcmS16; format <= pcmU8; ++format) {
        ReadyAudioOpen o = {.format = format, .channels = 2, .frameBytes = 2 * widths[format], .frames = 7};
        ReadyAudioRing *ring = calloc(1, sizeof(*ring) + o.frames * o.frameBytes);
        assert(ring);
        uint8_t input[9 * 8], output[9 * 8];
        for (size_t i = 0; i < sizeof(input); ++i) input[i] = (uint8_t)(i + 1);
        const uint64_t base = (UINT64_C(1) << 34) * o.frames + 5;
        ring->written = ring->read = base;
        // A microphone overrun cannot overwrite frames Wine has not read.
        readyAudioCapture(&o, ring, input, 9);
        assert(ring->written == base + 7 && ring->underrun == 2);
        readyAudioCapture(&o, ring, input + o.frameBytes, 1);
        assert(ring->written == base + 7 && ring->underrun == 3);
        assert(!memcmp(ring->pcm + 5 * o.frameBytes, input, 2 * o.frameBytes));
        assert(!memcmp(ring->pcm, input + 2 * o.frameBytes, 5 * o.frameBytes));
        memset(output, 0x55, sizeof(output));
        assert(readyAudioRender(&o, ring, output, 9) == 7);
        assert(!memcmp(input, output, 7 * o.frameBytes));
        for (size_t i = 7 * o.frameBytes; i < 9 * o.frameBytes; ++i)
            assert(output[i] == (format == pcmU8 ? 128 : 0));
        assert(ring->read == base + 7 && ring->underrun == 5);
        // Bad counters after open must never index outside the mapping.
        ring->written = ring->read + 8;
        assert(!readyAudioRender(&o, ring, output, 9));
        ring->written = 0;
        assert(!readyAudioRender(&o, ring, output, 9));
        readyAudioCapture(&o, ring, input, 9);
        assert(!ring->written && ring->read == base + 7 && ring->underrun == 32);
        free(ring);
    }
    puts("PCM ring: five formats, 64-bit wrap, silence, capture and invalid counters passed");
}
