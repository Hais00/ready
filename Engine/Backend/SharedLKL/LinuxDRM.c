/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Compile against the UAPI of the pinned Linux build. The host can only
 * request these typed operations, never an ioctl number from a client. */
#include <linux/fcntl.h>
#include <uapi/drm/drm.h>
#include <uapi/drm/vgem_drm.h>
#include <uapi/linux/dma-buf.h>
#include <uapi/linux/udmabuf.h>
#include <uapi/linux/sync_file.h>
#include <uapi/linux/memfd.h>
#include <linux/errno.h>
#include "LinuxDRM.h"
#include "Version.h"

int rk_get_version(int fd, struct rk_version *reply)
{
    struct drm_version ver = {
        .name_len = sizeof(reply->name), .name = reply->name,
        .date_len = sizeof(reply->date), .date = reply->date,
        .desc_len = sizeof(reply->desc), .desc = reply->desc,
    };
    int status = rk_kernel_ioctl(fd, DRM_IOCTL_VERSION, &ver);
    if (status) return status;
    if (ver.name_len >= sizeof(reply->name) || ver.date_len >= sizeof(reply->date) ||
        ver.desc_len >= sizeof(reply->desc)) return -EOVERFLOW;
    reply->major = ver.version_major;
    reply->minor = ver.version_minor;
    reply->patch = ver.version_patchlevel;
    reply->name_len = ver.name_len;
    reply->date_len = ver.date_len;
    reply->desc_len = ver.desc_len;
    return 0;
}

int rk_get_prime_cap(int fd, unsigned long long *bits)
{
    struct drm_get_cap caps = {.capability = DRM_CAP_PRIME};
    int status = rk_kernel_ioctl(fd, DRM_IOCTL_GET_CAP, &caps);
    if (!status) *bits = caps.value;
    return status;
}

int rk_is_vgem(int fd)
{
    struct rk_version ver = {0};
    int status = rk_get_version(fd, &ver);
    if (status) return status;
    if (ver.name_len != 4 || __builtin_memcmp(ver.name, "vgem", 4)) return -ENODEV;
    unsigned long long bits = 0;
    status = rk_get_prime_cap(fd, &bits);
    if (status) return status;
    return (bits & DRM_PRIME_CAP_IMPORT) ? 0 : -EOPNOTSUPP;
}

int rk_export_prime(int fd, unsigned int handle, unsigned int flags)
{
    if (flags & ~(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;
    struct drm_prime_handle op = {.handle = handle, .flags = flags, .fd = -1};
    int status = rk_kernel_ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &op);
    return status ? status : op.fd;
}

int rk_memfd_flags(void)
{
    return MFD_CLOEXEC | MFD_ALLOW_SEALING;
}

int rk_export_page(int fd, int backing, unsigned long long offset, unsigned long long length)
{
    struct udmabuf_create create = {
        .memfd = backing, .flags = UDMABUF_FLAGS_CLOEXEC, .offset = offset, .size = length,
    };
    return rk_kernel_ioctl(fd, UDMABUF_CREATE, &create);
}

int rk_import_prime(int render, int fd, unsigned int *handle)
{
    struct drm_prime_handle op = {.fd = fd};
    int status = rk_kernel_ioctl(render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &op);
    if (!status) *handle = op.handle;
    return status;
}

int rk_drop_gem(int render, unsigned int handle)
{
    struct drm_gem_close op = {.handle = handle};
    return rk_kernel_ioctl(render, DRM_IOCTL_GEM_CLOSE, &op);
}

int rk_reserve_write(int render, unsigned int handle, unsigned int *fence)
{
    struct drm_vgem_fence_attach op = {.handle = handle, .flags = VGEM_FENCE_WRITE};
    int status = rk_kernel_ioctl(render, DRM_IOCTL_VGEM_FENCE_ATTACH, &op);
    if (!status) *fence = op.out_fence;
    return status;
}

int rk_signal_write(int render, unsigned int fence)
{
    struct drm_vgem_fence_signal op = {.fence = fence};
    return rk_kernel_ioctl(render, DRM_IOCTL_VGEM_FENCE_SIGNAL, &op);
}

int rk_export_sync(int fd)
{
    struct dma_buf_export_sync_file op = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    int status = rk_kernel_ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &op);
    return status ? status : op.fd;
}

int rk_import_sync(int fd, int sync)
{
    struct dma_buf_import_sync_file op = {.flags = DMA_BUF_SYNC_WRITE, .fd = sync};
    return rk_kernel_ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &op);
}

int rk_sync_status(int sync)
{
    struct sync_file_info op = {0};
    int status = rk_kernel_ioctl(sync, SYNC_IOC_FILE_INFO, &op);
    return status ? status : op.status;
}

int rk_cpu_access(int fd, int write, int finish)
{
    struct dma_buf_sync op = {.flags = (write ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ) |
                                       (finish ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START)};
    return rk_kernel_ioctl(fd, DMA_BUF_IOCTL_SYNC, &op);
}
