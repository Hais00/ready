/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One monitor, several isolated programs. The owner keeps the DRM file, the mode
 * and the only thread that talks to KMS. A client holds a lease: up to four
 * framebuffers of its own, which it can offer and take back. It never names a
 * framebuffer, a plane or a buffer of another client.
 *
 * The library may put itself between a game and the plane: it then takes the
 * game's pictures one at a time, reading, and the game keeps its pace.
 *
 * A recorder has a lease without buffers. It reads the picture that is on the plane,
 * whoever drew it, after the flip and beside it. No flip and no program waits for it. */
#pragma once
#include "ReadyKmsOutput.h"
#include "ReadyDisplayColor.h"
#include "ScanoutPage.h"
#include <stdbool.h>

/* An image of a client, in names of that client. */
typedef struct {
    uint32_t root, memory;
    uint32_t width, height, fourcc, offset, pitch, reserved;
    uint64_t modifier;
    /* How its VkImage and VkDeviceMemory were made. Vulkan wants the same for an import. */
    uint64_t bytes;
    uint32_t usage, type;
    uint32_t flags, spare; /* RK_SCANOUT_MUTABLE or nothing: with views in BGRA8 UNORM and sRGB */
    uint64_t file; /* the client's file that its own driver exported the memory to, or 0 */
} RKScanoutImage;
enum { RK_SCANOUT_MUTABLE = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
       RK_SCANOUT_SDR = READY_DRM_FOURCC('X', 'R', '2', '4'),
       RK_SCANOUT_HDR = READY_DRM_FOURCC('X', 'R', '3', '0') };
_Static_assert(sizeof(RKScanoutImage) == 72, "a record without padding");

/* The same memory, as open files of one Linux task. */
enum { RK_SCANOUT_OFFER, RK_SCANOUT_MEMORY, RK_SCANOUT_FORMS };
typedef struct {
    int task;
    int file[RK_SCANOUT_FORMS]; /* from the client's own driver (or -1), from the owner */
} RKScanoutFiles;

/* Inside `bytes` of memory, with the padding rows of a block linear image. Such a
 * modifier is NVIDIA's, uncompressed, or AMD's without DCC (one plane): anything else
 * is not for this monitor. */
static inline bool rk_scanout_fits(const RKScanoutImage *i, uint64_t bytes)
{
    const bool blocks = i->modifier >> 56 == 3 && (i->modifier & 16) && !(i->modifier >> 23 & 7) && (i->modifier & 15) <= 5;
    const bool amd = i->modifier >> 56 == 2 && !(i->modifier >> 13 & 1); /* AMD_FMT_MOD, DCC off */
    if ((i->modifier && !blocks && !amd) || !i->width || i->width > 16384 || !i->height || i->height > 16384 ||
        i->pitch < i->width * 4 || i->pitch > 1u << 20 || (i->pitch & 63) || i->reserved) return false;
    const uint64_t rows = blocks ? 8ull << (i->modifier & 15) : 1;
    return i->offset + (i->height + rows - 1) / rows * rows * i->pitch <= bytes;
}

/* The mode to use when the settings name none: the highest rate at the resolution of
 * the first one. DRM lists the mode that the monitor prefers first. */
static inline int rk_scanout_native_mode(const uint32_t (*modes)[3], int count)
{
    int best = 0;
    for (int i = 1; i < count; ++i)
        if (modes[i][0] == modes[0][0] && modes[i][1] == modes[0][1] && modes[i][2] > modes[best][2]) best = i;
    return best;
}

/* The highest rank with a picture has the monitor. */
/* Who is in front. The recorder never has a picture, so its number is not in that order. */
enum RKScanoutRank { RK_SCANOUT_LIBRARY = 1, RK_SCANOUT_GAME = 2, RK_SCANOUT_RECORDER = 16 };

typedef struct RKScanout RKScanout;
typedef struct RKScanoutLease RKScanoutLease;

/* Both run on the monitor's thread, without the broker's lock: a game that shows a picture
 * does not wait for them. Only a new mode closes the former buffers with it. Import returns a framebuffer of this output, or
 * a negative Linux error. With `kept` it also keeps files of its own for the readers,
 * until forget. Forget must not call the broker. */
typedef int (*RKScanoutImport)(void *context, const ReadyKmsOutput *output, const RKScanoutImage *image,
                               const RKScanoutFiles *files, uint32_t *framebuffer, RKScanoutFiles *kept);
typedef void (*RKScanoutForget)(void *context, const RKScanoutFiles *kept);
/* Another output or mode, see ReadyScanoutPort. Runs on the asking client's thread. */
typedef int (*RKScanoutConfigure)(void *context, const char *connector, const uint32_t mode[3]);

RKScanout *rk_scanout_create(RKScanoutImport import, RKScanoutForget forget, void *context);
/* The pictures that programs show to the library beside the monitor, Pages.h. `forget`
 * runs for them on the program's own thread, in its own Linux task. */
struct RKPages *rk_scanout_pages(RKScanout *scanout);
void rk_scanout_configurable(RKScanout *scanout, RKScanoutConfigure configure, void *context);
/* How to flip without waiting for the refresh, for games that allow tearing
 * (READY_SCANOUT_SHOW_TEAR). NULL: never. */
void rk_scanout_tearing(RKScanout *scanout, ReadyKmsImmediate immediate);
/* Capability probe on the monitor's thread. Never enables output by itself. */
typedef int (*RKScanoutHDRProbe)(const ReadyKmsOutput *);
void rk_scanout_hdr_probe(RKScanout *, RKScanoutHDRProbe);
enum { RK_SCANOUT_COLOR = READY_DRM_FOURCC('C', 'O', 'L', '1') };
struct RKColorReply { ReadyScanoutMode mode; ReadyDisplayColor color; };
typedef int (*RKScanoutColorProbe)(const ReadyKmsOutput *, ReadyDisplayColor *, bool *deep, uint32_t *key);
void rk_scanout_color_probe(RKScanout *, RKScanoutColorProbe);
int rk_scanout_color(RKScanoutLease *, uint32_t epoch, struct RKColorReply *);
bool rk_scanout_hdr_ready(RKScanout *);
bool rk_scanout_sdr10_ready(RKScanout *);
int rk_scanout_hdr(RKScanoutLease *, uint32_t epoch, bool enable, ReadyScanoutMode *);
/* A new monitor or mode, or NULL when it is lost. The caller closes the former
 * output after this returns. Every client starts over with new images. */
void rk_scanout_output(RKScanout *scanout, const ReadyKmsOutput *output, uint32_t refresh_millihz);
/* What the clients may tell the user about the next output. */
void rk_scanout_describe(RKScanout *scanout, const ReadyScanoutOutputs *outputs);
/* A flip failed and no output is set since. */
bool rk_scanout_lost(RKScanout *scanout);
void rk_scanout_destroy(RKScanout *scanout); /* every lease has ended */

/* The page has RK_SCANOUT_PAGE bytes and outlives the lease. */
RKScanoutLease *rk_scanout_join(RKScanout *scanout, unsigned rank, RKScanoutPage *page);
int rk_scanout_mode(RKScanoutLease *lease, ReadyScanoutMode *mode);
/* -116 when `epoch`, that of the mode the image was made for, has passed. */
int rk_scanout_add(RKScanoutLease *lease, uint32_t epoch, const RKScanoutImage *image, const RKScanoutFiles *files, uint32_t *buffer);
int rk_scanout_show(RKScanoutLease *lease, uint32_t epoch, uint32_t buffer, uint64_t serial);
/* Drops the client's buffers. The next program in rank gets the monitor back
 * with the picture it offered last. With none, the last picture stays. */
void rk_scanout_leave(RKScanoutLease *lease);

/* The recorder only, one per monitor. watch() is the picture on the plane, -11 for none.
 * Until release() its program does not draw into it, unless it needs the buffer: then
 * it gets it back at once and release() is -116: what was read may be another picture. */
int rk_scanout_watch(RKScanoutLease *recorder, ReadyScanoutShown *shown);
int rk_scanout_release(RKScanoutLease *recorder);

/* The library only. Any other rank gets -13. */
int rk_scanout_compose(RKScanoutLease *library, bool on);
int rk_scanout_take(RKScanoutLease *library, ReadyScanoutPicture *picture);
/* Calls `fetch` with a kept file of one image: for the library of the game in front,
 * for the recorder of any program whose picture it was on the plane. The file cannot
 * be closed meanwhile, and no other program waits. `fetch` must not call the broker. */
typedef int (*RKScanoutFetch)(void *context, int task, int file);
int rk_scanout_lend(RKScanoutLease *reader, uint32_t image, unsigned form, RKScanoutFetch fetch, void *context,
                    RKScanoutImage *description);
int rk_scanout_configure(RKScanoutLease *library, const char *connector, const uint32_t mode[3]);
