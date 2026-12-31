// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
#ifndef READY_VA_API_H
#define READY_VA_API_H

/* VA-API on an AMD card for macOS-native programs of a Ready GPU.
 *
 * libva 2.24.1 (libva.so.2, libva-drm.so.2) and Mesa 26.3.1's radeonsi VA
 * driver (libgallium_drv_video.so, which libva opens as radeonsi_drv_video.so)
 * are Linux AArch64 libraries. Ready's ELF loader loads them beside RADV, from
 * va/ next to libvulkan_radeon.so, when the driver profile has them. They run in
 * the calling process; their render node calls take the same typed requests to
 * the card's owner as RADV's. This is the way to the VCE encoder of Polaris and
 * Vega (RADV has no VCE), and to UVD/VCN decode and encode through VA-API.
 *
 * The functions come from the GPU backend dylib (ReadyGPUClient.dylib in a
 * process started by the owner, ReadyGPU.dylib in process): dlsym these names.
 * Declarations, types and constants of VA-API are not here: take them from
 * libva's own headers (va/va.h, va/va_drmcommon.h) of 2.24.x (VA-API 1.24),
 * MIT licensed. The functions are libva's: vaInitialize, vaQueryConfigProfiles,
 * vaCreateConfig, vaCreateSurfaces, vaExportSurfaceHandle, ..., found through
 * ready_linux_va_symbol_v1.
 *
 * The program is linked as for macOS 11 (-platform_version macos 11.0), as
 * every client of the Linux driver: the driver's code uses x18. The entry points
 * are called directly. vaGetDisplayDRM needs a Linux render node descriptor,
 * which macOS code cannot open: ready_linux_va_display_v1 opens one and returns
 * the display. Frames move to and from Vulkan (RADV in the same process) as
 * dma-buf descriptors: vaExportSurfaceHandle with
 * VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, or vaCreateSurfaces with a DRM PRIME
 * attribute; these are Linux descriptors of this process, passed as they are.
 * Do not hand libva native callbacks (vaSetErrorCallback, vaSetInfoCallback):
 * the default ones write to stderr. */

#ifdef __cplusplus
extern "C" {
#endif

#define READY_VA_SYMBOL "ready_linux_va_symbol_v1"
#define READY_VA_OPEN "ready_linux_va_open_v1"
#define READY_VA_DISPLAY "ready_linux_va_display_v1"
#define READY_VA_DISPLAY_CLOSE "ready_linux_va_display_close_v1"

/* The function `name` of libva-drm (vaGetDisplayDRM), libva (va*) or the
 * driver's entry (__vaDriverInit_1_24). NULL when the libraries are not loaded:
 * an NVIDIA card, a driver profile without them, or a driver not opened yet. */
typedef void *(*ReadyVaSymbolV1)(const char *name);
void *ready_linux_va_symbol_v1(const char *name);

/* ReadyGPUClient.dylib only. For a process that decodes or encodes before it
 * uses Vulkan, or without Vulkan: the process's admission and driver (RADV and
 * the VA libraries) now, the same ones a later Vulkan acquisition gets.
 * 0 when the VA libraries are loaded; -1 on an NVIDIA card, without a driver,
 * or without the libraries. In process, the driver is up once the Vulkan
 * backend is acquired. */
typedef int (*ReadyVaOpenV1)(void);
int ready_linux_va_open_v1(void);

/* A VADisplay (libva's, an opaque pointer) on a render node file of its own:
 * a second open of the card's render node, separate from RADV's, so a GPU
 * virtual memory of its own (RADV and the VA driver keep separate GPU address
 * allocators). *linux_fd receives that file's Linux descriptor, -1 on failure.
 * Call vaInitialize on the display; when done, vaTerminate, then
 * ready_linux_va_display_close_v1(*linux_fd). NULL when the libraries are not
 * loaded or the node cannot be opened. */
typedef void *(*ReadyVaDisplayV1)(int *linux_fd);
void *ready_linux_va_display_v1(int *linux_fd);

/* Closes the descriptor ready_linux_va_display_v1 gave, after vaTerminate.
 * 0 on success, -1 otherwise. */
typedef int (*ReadyVaDisplayCloseV1)(int linux_fd);
int ready_linux_va_display_close_v1(int linux_fd);

#ifdef __cplusplus
}
#endif

#endif
