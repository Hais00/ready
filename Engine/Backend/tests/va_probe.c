/* SPDX-License-Identifier: GPL-3.0-only
 * VA-API beside RADV through Ready's ELF loader, without a card and without an
 * owner (offline). Linked with the sources of ReadyGPUClient.dylib (the client
 * arguments of SharedLKL/build.py, as an executable) so it reaches the loader
 * directly:
 *
 *   va-probe AMD_PROFILE/libvulkan_radeon.so [absent]
 *
 * It loads RADV the way a client does (linux_elf_vulkan_icd_open), which brings
 * libva, libva-drm and the radeonsi VA driver from va/ beside it, and runs all
 * initializers. Then, through ready_linux_va_symbol_v1: the driver's entry,
 * libva's and libva-drm's functions. With libva's headers (READY_VA_HEADERS) it
 * also runs vaInitialize on a display made with libva's own constructors that
 * names the radeonsi driver and has no DRM file: libva dlopens the driver
 * (admitted by the loader), finds __vaDriverInit_1_24 and calls it, and the
 * driver answers VA_STATUS_ERROR_INVALID_PARAMETER before it would touch a
 * device. Every Linux system call the libraries make is refused here (no owner).
 * One line per fact (VA_PROBE); the caller decides. With `absent`, a profile
 * without va/: the resolver must answer nothing. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef READY_VA_HEADERS
#include <va/va.h>
#include <va/va_backend.h>
#endif

extern int linux_elf_vulkan_icd_open(const char *, void **, void **, void **);
extern bool rk_amd_client;
void *ready_linux_va_symbol_v1(const char *name);
void *ready_linux_va_display_v1(int *linux_fd);
int ready_linux_va_display_close_v1(int linux_fd);

static const char *const names[] = {
    "__vaDriverInit_1_24", "vaGetDisplayDRM", "vaInitialize", "vaTerminate", "vaQueryConfigProfiles",
    "vaQueryConfigEntrypoints", "vaCreateConfig", "vaCreateSurfaces", "vaCreateContext", "vaCreateBuffer",
    "vaBeginPicture", "vaRenderPicture", "vaEndPicture", "vaSyncSurface", "vaMapBuffer", "vaUnmapBuffer",
    "vaExportSurfaceHandle", "vaDestroyContext", "vaDestroySurfaces", "vaDestroyConfig", "vaErrorStr"};

#ifdef READY_VA_HEADERS
/* The radeonsi driver by name, as libva-drm would after DRM_IOCTL_VERSION said "amdgpu". */
static VAStatus driver_names(VADisplayContextP display, char **drivers, unsigned *count)
{
    (void)display;
    drivers[0] = strdup("radeonsi");
    *count = 1;
    return VA_STATUS_SUCCESS;
}

static int initialize(void)
{
    VADisplayContextP (*new_display)(void) = (VADisplayContextP (*)(void))ready_linux_va_symbol_v1("va_newDisplayContext");
    VADriverContextP (*new_driver)(VADisplayContextP) = (VADriverContextP (*)(VADisplayContextP))ready_linux_va_symbol_v1("va_newDriverContext");
    VAStatus (*init)(VADisplay, int *, int *) = (VAStatus (*)(VADisplay, int *, int *))ready_linux_va_symbol_v1("vaInitialize");
    const char *(*text)(VAStatus) = (const char *(*)(VAStatus))ready_linux_va_symbol_v1("vaErrorStr");
    if (!new_display || !new_driver || !init || !text) return 31;
    VADisplayContextP display = new_display();
    VADriverContextP driver = display ? new_driver(display) : NULL;
    if (!driver) return 32;
    display->vaGetDriverNames = driver_names;
    driver->display_type = VA_DISPLAY_DRM_RENDERNODES; /* and no drm_state: no file to use */
    int major = 0, minor = 0;
    const VAStatus status = init(display, &major, &minor);
    printf("VA_PROBE initialize=%d invalid_parameter=%d api=%d.%d text=%s\n", status,
           status == VA_STATUS_ERROR_INVALID_PARAMETER, major, minor, text(status));
    return status == VA_STATUS_ERROR_INVALID_PARAMETER ? 0 : 33;
}
#endif

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "absent"))) {
        fprintf(stderr, "usage: va-probe LIBVULKAN_RADEON.so [absent]\n");
        return 2;
    }
    const bool absent = argc == 3;
    rk_amd_client = true; /* what ClientBackend.c sets for a card with PCI vendor 0x1002 */
    void *negotiate = NULL, *instance = NULL, *device = NULL;
    const int loaded = linux_elf_vulkan_icd_open(argv[1], &negotiate, &instance, &device);
    printf("VA_PROBE icd=%d negotiate=%d\n", loaded, negotiate != NULL);
    if (loaded || !negotiate) return 10;
    unsigned found = 0;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (ready_linux_va_symbol_v1(names[i])) ++found;
        else if (!absent) printf("VA_PROBE missing=%s\n", names[i]);
    }
    /* Not RADV's: the resolver gives only the VA libraries' functions. */
    const bool foreign = ready_linux_va_symbol_v1("vk_icdGetInstanceProcAddr") != NULL;
    printf("VA_PROBE symbols=%u/%zu foreign=%d\n", found, sizeof(names) / sizeof(names[0]), foreign);
    if (absent) {
        int fd = 7;
        const void *display = ready_linux_va_display_v1(&fd);
        printf("VA_PROBE absent display=%d fd=%d\n", display != NULL, fd);
        return found || foreign || display || fd != -1 ? 11 : 0;
    }
    if (found != sizeof(names) / sizeof(names[0]) || foreign) return 12;
    /* No owner: the render node cannot be opened, and nothing is left behind. */
    int fd = 7;
    const void *display = ready_linux_va_display_v1(&fd);
    printf("VA_PROBE display=%d fd=%d\n", display != NULL, fd);
    if (display || fd != -1) return 13;
#ifdef READY_VA_HEADERS
    const int rc = initialize();
    if (rc) return rc;
#endif
    printf("VA_PROBE done=0\n");
    return 0;
}
