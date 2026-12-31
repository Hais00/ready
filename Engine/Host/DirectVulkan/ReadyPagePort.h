// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
// How a program shows pictures to the library instead of the monitor: a web page
// that the library draws into its own picture. The images are the program's, in its
// own VkDevice. The library reads them in place, in its own. No pixel leaves the card.
#ifndef READY_PAGE_PORT_H
#define READY_PAGE_PORT_H

#include "ReadyScanoutPort.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READY_PAGE_PORT_SYMBOL "ready_page_port_v1"
enum { READY_PAGE_VERSION = 1, READY_PAGE_IMAGES = 3 };

typedef struct {
    uint32_t buffer; // 1 to READY_PAGE_IMAGES
    uint32_t width, height, reserved;
    uint64_t serial; // grows with every picture of the stream
} ReadyPagePicture;

// Status values are 0 or a negative Linux error. One thread at a time.
typedef struct {
    uint32_t version, size;
    // The program. A stream is a random number, which it gives to Ready. All its
    // images have one size: for another size open another stream.
    int (*open)(uint64_t *stream);
    // BGRA8, a color attachment that can also be sampled and copied, undefined layout. The
    // caller destroys it. `buffer` counts from 1.
    int (*add)(uint64_t stream, const ReadyScanoutDevice *, uint32_t width, uint32_t height, ReadyScanoutImage *);
    // The GPU has finished this image, and its last barrier released it to
    // VK_QUEUE_FAMILY_EXTERNAL in VK_IMAGE_LAYOUT_GENERAL. `busy` is a bit for each
    // image, 1 for the first, that must not be drawn to before the next show: at
    // most two of them. -16 (EBUSY): this one is in use.
    int (*show)(uint64_t stream, uint32_t buffer, uint32_t *busy);
    int (*close)(uint64_t stream);
    // The library. The newest picture. It stays unchanged until the next take() or
    // leave(), which give it back: the caller's GPU must have finished with it.
    // -11 (EAGAIN): none yet. -116 (ESTALE): the stream has ended.
    int (*take)(uint64_t stream, ReadyPagePicture *);
    // The image that was taken last, as with ReadyScanoutPort.lend: to be sampled, never
    // written, in VK_IMAGE_LAYOUT_GENERAL and owned by VK_QUEUE_FAMILY_EXTERNAL.
    int (*lend)(uint64_t stream, const ReadyScanoutDevice *, uint32_t buffer, ReadyScanoutImage *);
    int (*leave)(uint64_t stream);
} ReadyPagePort;

typedef int (*ReadyOpenPagePort)(ReadyPagePort *);

#ifdef __cplusplus
}
#endif
#endif
