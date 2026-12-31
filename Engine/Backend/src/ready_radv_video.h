/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Vulkan Video on AMD cards.
 *
 * RADV (Mesa 26.3.1) turns video on by itself only for a queue that can write
 * memory, that is VCN 2 and later with recent firmware (ac_video.c,
 * write_memory_supported). UVD (Polaris, Vega) and older VCN firmware decode
 * the same way, but their queue cannot signal a VkEvent, so Mesa keeps them
 * behind RADV_EXPERIMENTAL=video_decode and video_encode (radv_video.c,
 * radv_video_enc.c). Encoding needs VCN in any case: RADV has no VCE encoder.
 *
 * Ready asks for both, before the driver reads its options. A value the user set
 * for RADV_EXPERIMENTAL is left alone. READY_GPU_VIDEO=off hides every video
 * queue and extension instead (RADV_DEBUG=novideo). */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void ready_radv_video_defaults(void)
{
    const char *choice = getenv("READY_GPU_VIDEO");
    if (choice && !strcmp(choice, "off")) {
        const char *debug = getenv("RADV_DEBUG");
        char value[256];
        if (debug && *debug && strlen(debug) + sizeof(",novideo") <= sizeof(value)) {
            memcpy(value, debug, strlen(debug));
            memcpy(value + strlen(debug), ",novideo", sizeof(",novideo"));
            setenv("RADV_DEBUG", value, 1);
        } else if (!debug || !*debug) {
            setenv("RADV_DEBUG", "novideo", 1);
        }
        fprintf(stderr, "READY_GPU_VIDEO off\n");
        return;
    }
    if (!getenv("RADV_EXPERIMENTAL")) setenv("RADV_EXPERIMENTAL", "video_decode,video_encode", 1);
}
