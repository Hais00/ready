/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
/* Public MIT UAPI of the pinned NVIDIA open kernel modules. The build
 * extracts the headers from the original verified source archive. */
#include <nv-ioctl.h>
#define RK_CHECK_VERSION (0xc0000000UL | (sizeof(nv_ioctl_rm_api_version_t) << 16) | \
                          (NV_IOCTL_MAGIC << 8) | NV_ESC_CHECK_VERSION_STR)
_Static_assert(sizeof(nv_ioctl_rm_api_version_t) == 72, "NVIDIA Linux API version request");
_Static_assert(sizeof(nv_ioctl_card_info_t) == 72, "NVIDIA Linux card information");

/* The public command has a variable-length array in the 14-bit size
 * field. NV_ESC_IOCTL_XFER_CMD is a different, pointer-bearing ABI. */
static inline unsigned long rk_nv_cards_request(unsigned long bytes)
{
    if (!bytes || bytes >= (1UL << 14) || bytes % sizeof(nv_ioctl_card_info_t)) return 0;
    return 0xc0000000UL | (bytes << 16) | (NV_IOCTL_MAGIC << 8) | NV_ESC_CARD_INFO;
}

/* Project the public identity fields explicitly, leaving both CPU
 * addresses unavailable. Do not copy padding or a kernel-produced
 * structure wholesale. A separate mapping is never granted here. */
static inline void rk_nv_card_identity(nv_ioctl_card_info_t *to, const nv_ioctl_card_info_t *from)
{
    __builtin_memset(to, 0, sizeof(*to));
    if (!from->valid) return;
    to->valid = from->valid;
    to->pci_info.domain = from->pci_info.domain;
    to->pci_info.bus = from->pci_info.bus;
    to->pci_info.slot = from->pci_info.slot;
    to->pci_info.function = from->pci_info.function;
    to->pci_info.vendor_id = from->pci_info.vendor_id;
    to->pci_info.device_id = from->pci_info.device_id;
    to->gpu_id = from->gpu_id;
    to->interrupt_line = from->interrupt_line;
    to->reg_size = from->reg_size;
    to->fb_size = from->fb_size;
    to->minor_number = from->minor_number;
    __builtin_memcpy(to->dev_name, from->dev_name, sizeof(to->dev_name));
}
