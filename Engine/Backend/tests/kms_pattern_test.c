/* SPDX-License-Identifier: GPL-3.0-only */
#include "ready_kms_pattern.h"
#include "ready_linux_drm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    _Static_assert(sizeof(struct drm_mode_create_dumb) == 32, "DRM dumb ABI");
    _Static_assert(sizeof(struct drm_mode_map_dumb) == 16, "DRM mmap ABI");
    _Static_assert(sizeof(struct drm_crtc_get_sequence) == 24, "DRM CRTC sequence ABI");
    const unsigned stride = 2048;
    const size_t size = stride * 1080 * sizeof(uint32_t);
    uint32_t *buffer = calloc(1, size);
    assert(buffer);
    assert(ready_kms_pattern(NULL, size, stride * 4) < 0);
    assert(ready_kms_pattern(buffer, size - 1, stride * 4) < 0);
    assert(ready_kms_pattern(buffer, size, 7676) < 0);
    assert(ready_kms_pattern(buffer, size, 7681) < 0);
    assert(ready_kms_pattern(buffer, size, stride * 4) == 0);
    assert(buffer[0] == 0xffffffffu);
    assert(buffer[100 * stride + 242] == 0xffffff00u);
    assert(buffer[900 * stride + 125] == 0xff111111u);
    for (unsigned y = 0; y < 1080; ++y)
        for (unsigned x = 1920; x < stride; ++x) assert(buffer[y * stride + x] == 0);
    free(buffer);
    puts("Passed 1080p scanout, row padding and DRM ABI checks");
}
