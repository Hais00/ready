// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
// How a process that does not own the card puts its own images on the card's
// monitor. The mode, the DRM file and every flip stay in the owner. The port
// allocates images in the caller's VkDevice and names them to the owner, which
// reads them in place. No pixel is copied and no Vulkan call leaves the caller.
//
// The library is also the compositor. While its menu is open the game's pictures
// go to it instead of the monitor. It reads them in place too.
//
// A recorder (ReadyGPUOwner --join SOCKET recorder) has no images. It reads in place
// what is on the monitor, whoever drew it.
#ifndef READY_SCANOUT_PORT_H
#define READY_SCANOUT_PORT_H

#include <stdint.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READY_SCANOUT_PORT_SYMBOL "ready_scanout_port_v1"
enum { READY_SCANOUT_VERSION = 6, READY_SCANOUT_MODIFIERS = 64, READY_SCANOUT_BUFFERS = 8 };

typedef struct {
    uint32_t width, height, refresh_millihz, fourcc;
    uint32_t epoch; /* another one means that no buffer is left */
    uint32_t modifier_count;
    uint64_t modifiers[READY_SCANOUT_MODIFIERS];
    uint32_t compositor; /* this program is the library: it may use compose to configure */
} ReadyScanoutMode;

typedef struct {
    uint32_t sequence; /* changes with any other field */
    uint32_t epoch;
    uint32_t hidden;   /* another program has the monitor. Not set for a game behind the menu */
    uint32_t busy;     /* a bit for each buffer that must not be drawn to */
    uint32_t queued;   /* a bit for each buffer that waits for its flip */
    uint32_t direct;   /* a game's picture is on the monitor itself. For a game: its own */
    uint64_t serial;   /* of the last picture that reached the monitor */
    uint64_t flip_ns;  /* CLOCK_UPTIME_RAW, when the owner saw that flip end */
    /* For the library only, zero for a game. */
    uint32_t game;     /* a number of the game in front, 0 for none */
    uint32_t picture;  /* changes when that game has a newer picture, only while composing */
    uint32_t images[READY_SCANOUT_BUFFERS]; /* what lend() accepts, 0 for none */
    /* A bit for each buffer that is busy for the library or the recorder alone. A recorder
     * has epoch, serial and flip_ns only, of the monitor's last flip: serial counts them. */
    uint32_t taken, reserved;
} ReadyScanoutState;

/* What the monitor offers, for the settings. The owner chose `mode`. */
typedef struct {
    uint32_t mode[3]; /* width, height, millihertz */
    uint32_t mode_count, connector_count;
    uint32_t modes[128][3];
    char connector[32], connectors[8][32];
    uint32_t millimeters[2]; /* the monitor's width and height from its EDID, or zeros */
} ReadyScanoutOutputs;

/* A picture of the game, for the library. */
typedef struct {
    uint32_t image;  /* one of `images` */
    uint64_t serial; /* the game's number for it */
} ReadyScanoutPicture;

/* The picture on the monitor, for the recorder. */
typedef struct {
    uint32_t image;   /* what lend() accepts */
    uint32_t program; /* another number: another program, or the same one with new images */
    uint64_t serial, flip_ns; /* of its flip, as in the state */
    uint32_t width, height;
    uint32_t game;    /* a game's own picture, not the library's (which can have a game in it) */
    uint32_t reserved;
} ReadyScanoutShown;

typedef struct {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instance_proc;
    PFN_vkGetDeviceProcAddr device_proc;
    VkImageUsageFlags usage; /* besides a color attachment */
    VkImageCreateFlags flags; /* MUTABLE_FORMAT: for views in BGRA8 UNORM and sRGB */
} ReadyScanoutDevice;

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    uint32_t buffer;
} ReadyScanoutImage;

/* Status values are 0 or a negative Linux error. One thread calls everything
 * except state, wait, interrupt and outputs, which any thread may call. A game
 * uses everything up to close. The rest is refused to it (-13, EACCES). A recorder
 * uses open, state, wait, interrupt, close, lend, watch and release. */
typedef struct {
    uint32_t version, size;
    void *context;
    /* Device extensions the port uses where the driver has them. */
    const char *const *extensions;
    uint32_t extension_count;
    /* -19 (ENODEV) while there is no monitor. */
    int (*open)(void *, ReadyScanoutMode *);
    /* BGRA8, a color attachment, undefined layout. The caller destroys it.
     * -116 (ESTALE) after a new epoch: open again. */
    int (*add)(void *, const ReadyScanoutDevice *, ReadyScanoutImage *);
    /* The GPU has finished this buffer, and its last barrier released the image to
     * VK_QUEUE_FAMILY_EXTERNAL in VK_IMAGE_LAYOUT_GENERAL. It replaces an earlier
     * one that has not been flipped yet. Behind the menu nothing changes for a game: `queued`
     * ends and `serial` grows once per refresh, as with flips. */
    int (*show)(void *, uint32_t buffer, uint64_t serial);
    /* `buffer | READY_SCANOUT_SHOW_TEAR`: the program allows tearing. A game in front
     * without the menu is then flipped at once where the monitor can, not at the refresh. */
#define READY_SCANOUT_SHOW_TEAR 0x80000000u
    void (*state)(void *, ReadyScanoutState *);
    void (*wait)(void *, uint32_t seen, uint64_t nanoseconds);
    void (*interrupt)(void *);
    void (*outputs)(void *, ReadyScanoutOutputs *);
    /* Give the monitor up. The caller's images may be destroyed afterwards. */
    void (*close)(void *);

    /* 1: the next picture that the library shows takes the monitor from the game.
     * Until then the game's pictures stay on it. 0: the game's newest picture is
     * flipped at once, and whatever the library took goes back. */
    int (*compose)(void *, int on);
    /* One of the game's images as an image of the caller's device: BGRA8, to be
     * sampled or copied, never written, with the content in VK_IMAGE_LAYOUT_GENERAL and owned
     * by VK_QUEUE_FAMILY_EXTERNAL. The caller destroys it. -116 (ESTALE) when the
     * game has taken the image back. */
    int (*lend)(void *, const ReadyScanoutDevice *, uint32_t image, ReadyScanoutImage *);
    /* The game's newest picture. It stays unchanged until the next take() or
     * compose(0), which give it back: the caller's GPU must have finished with it.
     * -11 (EAGAIN) when no game has a picture. */
    int (*take)(void *, ReadyScanoutPicture *);
    /* Another output or mode, {width, height, millihertz}, or zeros for the output's
     * own resolution at its highest rate. A NULL connector keeps the present one. -22 (EINVAL) when the monitor does not have it: nothing
     * changes. Otherwise a new epoch, for every program. Returns after the mode is
     * set, or after the former one is back (-5, EIO). */
    int (*configure)(void *, const char *connector, const uint32_t mode[3]);
    /* The picture on the monitor now, complete and unchanged until release(), which
     * gives it back: the caller's GPU must have finished with it. The monitor does not
     * wait for the caller, nor does the program that drew it: when that has no other
     * buffer to draw into, or after a few milliseconds off the monitor, it gets this one
     * back and release() returns -116 (ESTALE): discard what was read. -11 (EAGAIN) when
     * nothing is on the monitor. */
    int (*watch)(void *, ReadyScanoutShown *);
    int (*release)(void *);
} ReadyScanoutPort;

typedef int (*ReadyOpenScanoutPort)(ReadyScanoutPort *);

#ifdef __cplusplus
}
#endif
#endif
