/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include <errno.h>
#include <lkl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvkms-api.h"
#include "nvkms-ioctl.h"

#define READY_NVKMS_IOWR 0xc0106d00u

long ready_nvkms_modeset_ioctl(int fd, const void *argument)
{
    const struct NvKmsIoctlParams *call = argument;
    if (call->cmd != NVKMS_IOCTL_SET_MODE)
        return lkl_sys_ioctl((unsigned)fd, READY_NVKMS_IOWR, (unsigned long)argument);
    if (call->size != sizeof(struct NvKmsSetModeParams) || !call->address) {
        fprintf(stderr, "READY_NVKMS fixed refresh unavailable: modeset ABI size=%u\n", call->size);
        return -EINVAL;
    }

    struct NvKmsSetModeParams *original = (void *)(uintptr_t)call->address;
    struct NvKmsSetModeParams *fixed = malloc(sizeof(*fixed));
    if (!fixed) return -ENOMEM;
    memcpy(fixed, original, sizeof(*fixed));
    for (unsigned d = 0; d < NVKMS_MAX_SUBDEVICES; ++d) {
        if (!(fixed->request.requestedDispsBitMask & (1u << d))) continue;
        struct NvKmsSetModeOneDispRequest *disp = &fixed->request.disp[d];
        for (unsigned h = 0; h < NVKMS_MAX_HEADS_PER_DISP; ++h) {
            if (!(disp->requestedHeadsBitMask & (1u << h))) continue;
            disp->head[h].allowGsync = NV_FALSE;
            disp->head[h].allowAdaptiveSync = NVKMS_ALLOW_ADAPTIVE_SYNC_DISABLED;
            disp->head[h].flip.allowVrr = NV_FALSE;
        }
    }

    const struct NvKmsIoctlParams redirected = {
        .cmd = call->cmd, .size = call->size, .address = (uintptr_t)fixed,
    };
    const long result = lkl_sys_ioctl((unsigned)fd, READY_NVKMS_IOWR, (unsigned long)&redirected);
    memcpy(&original->reply, &fixed->reply, sizeof(original->reply));
    unsigned enabled = 0;
    if (!result && fixed->request.commit) {
        for (unsigned d = 0; d < NVKMS_MAX_SUBDEVICES; ++d) {
            if (!(fixed->request.requestedDispsBitMask & (1u << d))) continue;
            for (unsigned h = 0; h < NVKMS_MAX_HEADS_PER_DISP; ++h) {
                if (fixed->request.disp[d].requestedHeadsBitMask & (1u << h))
                    enabled += !!fixed->reply.disp[d].head[h].vrrEnabled;
            }
        }
        fprintf(stderr, "READY_NVKMS committed fixed refresh vrr_heads=%u\n", enabled);
    }
    free(fixed);
    return enabled ? -EIO : result;
}
