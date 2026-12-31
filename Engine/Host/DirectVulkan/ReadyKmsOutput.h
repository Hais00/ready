// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_KMS_OUTPUT_H
#define READY_KMS_OUTPUT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READY_KMS_OUTPUT_VERSION 1u
#define READY_KMS_MAX_PLANES 4u
#define READY_KMS_UNSUPPORTED (-95) /* Linux EOPNOTSUPP */
#define READY_KMS_BUSY (-16) /* Linux EBUSY */
#define READY_DRM_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* The descriptors in this interface belong to the Linux kernel inside Ready.
 * They must never be polled or closed through Darwin. */
typedef struct {
    uint32_t width, height, format, plane_count;
    int fd[READY_KMS_MAX_PLANES];
    uint32_t pitch[READY_KMS_MAX_PLANES], offset[READY_KMS_MAX_PLANES];
    uint64_t modifier;
} ReadyKmsImage;

typedef struct {
    uint32_t version, size;
    uint32_t width, height;
    void *context;
    /* Return the total number of compatible modifiers. Results are immutable
     * for the lifetime of the currently bound display mode. */
    size_t (*modifiers)(void *context, uint32_t format, uint64_t *out, size_t capacity);
    /* Import borrows image descriptors even when registration fails. */
    int (*import_image)(void *context, const ReadyKmsImage *, uint32_t *framebuffer);
    int (*close_framebuffer)(void *context, uint32_t framebuffer);
    /* Success means KMS accepted the update. The output fence signals when it
     * is in scanout and the previous framebuffer can be reused. */
    int (*submit)(void *context, uint32_t framebuffer, int render_fence, int *flip_fence);
    /* Return 1 when ready, 0 on timeout, or a negative Linux error. */
    int (*wait_fence)(int fence, uint64_t timeout_ns);
    void (*close_fd)(int fd);
    void (*close)(void *context);
} ReadyKmsOutput;

/* Optional backend entry point. Framebuffer zero probes atomic async
 * support. A successful flip has completed and borrows the render fence. */
typedef int (*ReadyKmsImmediate)(const ReadyKmsOutput *, uint32_t framebuffer, int render_fence);

#ifdef __cplusplus
}
#endif
#endif
