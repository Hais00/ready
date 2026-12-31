/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Monitor identification for Ready's monitor output (READY_VULKAN_PRESENT=display).
 *
 * ready_linux_gpu_display_edid_v1() returns the EDID of each connected
 * monitor, read from the GPU's own Linux driver inside LKL:
 *  - NVIDIA: NVKMS (/dev/nvidia-modeset), as a separate NVKMS client that only
 *    queries (ALLOC_DEVICE, QUERY_DISP, QUERY_CONNECTOR_STATIC_DATA,
 *    QUERY_DPY_DYNAMIC_DATA, FREE_DEVICE); the Vulkan driver's own NVKMS
 *    device is untouched.
 *  - AMD (amdgpu DC): /sys/class/drm/card*-<connector>/edid.
 * The present layer parses the EDID (HDR, panel primaries). Results are
 * cached: monitors are read once per process. */
#include <lkl.h>
#include <lkl/linux/fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvkms-api.h"
#include "nvkms-ioctl.h"
#include "ready_host_format.h"

#include "ctrl/ctrl0073/ctrl0073dp.h"
#include "ctrl/ctrl0073/ctrl0073specific.h"

/* Use the pinned RM headers for the source capabilities. The display ID
 * is a bit mask, not the serial output resource (SOR) index. */
void ready_nv_dp_source_caps(uint32_t display, uint32_t (*control)(uint32_t, void *, uint32_t));
void ready_nv_dp_source_caps(uint32_t display, uint32_t (*control)(uint32_t, void *, uint32_t))
{
    NV0073_CTRL_SPECIFIC_OR_GET_INFO_PARAMS output = {.displayId = display};
    uint32_t status = control(NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO, &output, sizeof(output));
    if (status || output.type != NV0073_CTRL_SPECIFIC_OR_TYPE_SOR) {
        fprintf(stderr, "READY_DISPLAY_LIBRARY DP source unknown status=0x%x type=%u\n", status, output.type);
        return;
    }
    NV0073_CTRL_CMD_DP_GET_CAPS_PARAMS caps = {.sorIndex = output.index};
    status = control(NV0073_CTRL_CMD_DP_GET_CAPS, &caps, sizeof(caps));
    if (status) {
        fprintf(stderr, "READY_DISPLAY_LIBRARY DP source unknown status=0x%x\n", status);
        return;
    }
    fprintf(stderr, "READY_DISPLAY_LIBRARY DP source sor=%u dsc=%u fec=%u rgb=%u max_slices=%u max_rate_enum=%u\n",
        output.index, caps.DSC.bDscSupported, caps.bFECSupported,
        !!(caps.DSC.encoderColorFormatMask & NV0073_CTRL_CMD_DP_GET_CAPS_DSC_ENCODER_COLOR_FORMAT_RGB),
        caps.DSC.maxNumHztSlices, caps.maxLinkRate);
}

#define READY_NVKMS_IOWR 0xc0106d00u /* _IOWR('m', 0, struct NvKmsIoctlParams) */
#define READY_DISPLAYS_MAX 8

typedef struct {
    char name[64];
    uint8_t edid[2048];
    uint32_t edid_size;
    uint32_t nv_display_id;
    int hdr; /* driver's own HDR verdict: 1 yes, 0 no, -1 unknown */
} ready_display_entry;

static pthread_once_t displays_once = PTHREAD_ONCE_INIT;
static ready_display_entry displays[READY_DISPLAYS_MAX];
static unsigned display_count;

static long nvkms_call(long fd, enum NvKmsIoctlCommand command, void *params, size_t size)
{
    struct NvKmsIoctlParams ioctl_params = {.cmd = command, .size = (NvU32)size, .address = (NvU64)(uintptr_t)params};
    return lkl_sys_ioctl((unsigned)fd, READY_NVKMS_IOWR, (unsigned long)&ioctl_params);
}

static void read_nvkms(void)
{
    long fd = lkl_sys_open("/dev/nvidia-modeset", LKL_O_RDWR, 0);
    if (fd < 0) return;
    struct NvKmsAllocDeviceParams *alloc = calloc(1, sizeof(*alloc));
    struct NvKmsQueryDispParams *disp = calloc(1, sizeof(*disp));
    struct NvKmsQueryConnectorStaticDataParams *connector = calloc(1, sizeof(*connector));
    struct NvKmsQueryDpyDynamicDataParams *dpy = calloc(1, sizeof(*dpy));
    if (!alloc || !disp || !connector || !dpy) goto done;
    {
        /* NVKMS accepts only its own version: ask the loaded module. */
        char version[64] = {0};
        long version_fd = lkl_sys_open("/sys/module/nvidia_modeset/version", LKL_O_RDONLY, 0);
        if (version_fd < 0) version_fd = lkl_sys_open("/sys/module/nvidia/version", LKL_O_RDONLY, 0);
        if (version_fd >= 0) {
            long length = lkl_sys_read((unsigned int)version_fd, version, sizeof(version) - 1);
            (void)lkl_sys_close((unsigned int)version_fd);
            while (length > 0 && (version[length - 1] == '\n' || version[length - 1] == ' ')) version[--length] = 0;
        }
        ready_host_snprintf(alloc->request.versionString, sizeof(alloc->request.versionString), "%s", version);
    }
    alloc->request.deviceId.rmDeviceId = 0;
    alloc->request.no3d = NV_TRUE;
    long result = nvkms_call(fd, NVKMS_IOCTL_ALLOC_DEVICE, alloc, sizeof(*alloc));
    if (result < 0 || alloc->reply.status != NVKMS_ALLOC_DEVICE_STATUS_SUCCESS) {
        fprintf(stderr, "READY_DISPLAY nvkms alloc_device result=%ld status=%d\n", result, (int)alloc->reply.status);
        goto done;
    }
    const NvKmsDeviceHandle device = alloc->reply.deviceHandle;
    for (NvU32 d = 0; d < alloc->reply.numDisps && d < NVKMS_MAX_SUBDEVICES; ++d) {
        memset(disp, 0, sizeof(*disp));
        disp->request.deviceHandle = device;
        disp->request.dispHandle = alloc->reply.dispHandles[d];
        if (nvkms_call(fd, NVKMS_IOCTL_QUERY_DISP, disp, sizeof(*disp)) < 0) continue;
        for (NvU32 c = 0; c < disp->reply.numConnectors && c < NVKMS_MAX_CONNECTORS_PER_DISP; ++c) {
            memset(connector, 0, sizeof(*connector));
            connector->request.deviceHandle = device;
            connector->request.dispHandle = alloc->reply.dispHandles[d];
            connector->request.connectorHandle = disp->reply.connectorHandles[c];
            if (nvkms_call(fd, NVKMS_IOCTL_QUERY_CONNECTOR_STATIC_DATA, connector, sizeof(*connector)) < 0) continue;
            memset(dpy, 0, sizeof(*dpy));
            dpy->request.deviceHandle = device;
            dpy->request.dispHandle = alloc->reply.dispHandles[d];
            dpy->request.dpyId = connector->reply.dpyId;
            if (nvkms_call(fd, NVKMS_IOCTL_QUERY_DPY_DYNAMIC_DATA, dpy, sizeof(*dpy)) < 0) continue;
            if (!dpy->reply.connected || display_count >= READY_DISPLAYS_MAX) continue;
            ready_display_entry *entry = &displays[display_count++];
            ready_host_snprintf(entry->name, sizeof(entry->name), "%s", dpy->reply.name);
            entry->nv_display_id = nvDpyIdToNvU32(connector->reply.dpyId);
            entry->edid_size = dpy->reply.edid.valid ? dpy->reply.edid.bufferSize : 0;
            if (entry->edid_size > sizeof(entry->edid)) entry->edid_size = sizeof(entry->edid);
            memcpy(entry->edid, dpy->reply.edid.buffer, entry->edid_size);
            entry->hdr = dpy->reply.supportsHDR ? 1 : 0;
        }
    }
    struct NvKmsFreeDeviceParams free_params = {.request = {.deviceHandle = device}};
    (void)nvkms_call(fd, NVKMS_IOCTL_FREE_DEVICE, &free_params, sizeof(free_params));
done:
    free(alloc);
    free(disp);
    free(connector);
    free(dpy);
    (void)lkl_sys_close((unsigned)fd);
}

static long read_all(const char *path, void *buffer, size_t size)
{
    long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) return fd;
    long total = 0;
    for (;;) {
        long bytes = lkl_sys_read((unsigned)fd, (char *)buffer + total, size - (size_t)total);
        if (bytes <= 0) break;
        total += bytes;
        if ((size_t)total >= size) break;
    }
    (void)lkl_sys_close((unsigned)fd);
    return total;
}

static void read_drm(void)
{
    long dir = lkl_sys_open("/sys/class/drm", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (dir < 0) return;
    char buffer[4096];
    long count;
    while ((count = lkl_sys_getdents64((unsigned)dir, (void *)buffer, sizeof(buffer))) > 0) {
        for (long offset = 0; offset < count;) {
            uint16_t length;
            memcpy(&length, buffer + offset + 16, 2);
            const char *name = buffer + offset + 19;
            offset += length;
            const char *dash = strchr(name, '-');
            if (strncmp(name, "card", 4) || !dash || display_count >= READY_DISPLAYS_MAX) continue;
            char path[160], status[32] = {0};
            ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/status", name);
            if (read_all(path, status, sizeof(status) - 1) <= 0 || strncmp(status, "connected", 9)) continue;
            ready_display_entry *entry = &displays[display_count];
            ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/edid", name);
            const long bytes = read_all(path, entry->edid, sizeof(entry->edid));
            if (bytes <= 0) continue;
            ready_host_snprintf(entry->name, sizeof(entry->name), "%s", dash + 1); /* "DP-1" */
            entry->edid_size = (uint32_t)bytes;
            entry->hdr = -1;
            ++display_count;
        }
    }
    (void)lkl_sys_close((unsigned)dir);
}

static void read_displays(void)
{
    read_nvkms();
    if (!display_count) read_drm();
    for (unsigned i = 0; i < display_count; ++i)
        fprintf(stderr, "READY_DISPLAY monitor=%u name=%s edid_bytes=%u driver_hdr=%d\n", i, displays[i].name,
                displays[i].edid_size, displays[i].hdr);
    if (!display_count) fprintf(stderr, "READY_DISPLAY no connected monitor found\n");
}

/* Returns the EDID size of connected monitor `index`, or -1 past the last.
 * `name` gets the connector ("HDMI-0", "DP-1"), `hdr` the driver's HDR
 * verdict when it has one (NVIDIA), else -1. */
__attribute__((visibility("default"))) int ready_linux_gpu_display_edid_v1(unsigned index, char *name, size_t name_size,
                                                                           uint8_t *edid, size_t edid_size, int *hdr);
int ready_linux_gpu_display_edid_v1(unsigned index, char *name, size_t name_size, uint8_t *edid, size_t edid_size,
                                    int *hdr)
{
    pthread_once(&displays_once, read_displays);
    if (index >= display_count) return -1;
    const ready_display_entry *entry = &displays[index];
    if (name && name_size) ready_host_snprintf(name, name_size, "%s", entry->name);
    const size_t copy = entry->edid_size < edid_size ? entry->edid_size : edid_size;
    if (edid && copy) memcpy(edid, entry->edid, copy);
    if (hdr) *hdr = entry->hdr;
    return (int)entry->edid_size;
}

/* NVKMS uses the same display IDs as the RM receiver status probe. */
uint32_t ready_display_nvidia_connector_id(const char *name);
uint32_t ready_display_nvidia_connector_id(const char *name)
{
    if (!name || !*name) return 0;
    pthread_once(&displays_once, read_displays);
    for (unsigned index = 0; index < display_count; ++index) {
        const ready_display_entry *entry = &displays[index];
        if (!strcmp(entry->name, name)) return entry->nv_display_id;
    }
    return 0;
}
