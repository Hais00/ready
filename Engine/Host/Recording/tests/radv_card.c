// SPDX-License-Identifier: GPL-3.0-only
// Linux only, for test_recording.py --amd: Mesa's amdgpu_noop_drm_shim, whose cards have no
// video unit, with the one that each of them really has, and with dma-bufs between two users of
// the card in one process (RADV and the VA driver). AMDGPU_VCN_FIRMWARE is the minor
// version of its encoder's firmware: RADV offers less with an old one. The largest pictures are
// those of the kernel's tables (nv.c, soc21.c, soc24.c of Linux 7.3.8).
#define drm_shim_driver_init card_init
#include "amd/drm-shim/amdgpu_noop_drm_shim.c"
#undef drm_shim_driver_init
#include <sys/mman.h>
#include <sys/stat.h>

static const struct unit { const char *card; uint8_t major, minor, revision, firmware; bool vce; } units[] = {
    {"polaris10", 3, 4, 0, 52, true}, {"vega10", 4, 0, 0, 57, true},
    {"renoir", 2, 2, 0, 24},   {"navi10", 2, 0, 0, 24},   {"navi21", 3, 0, 0, 33}, {"rembrandt", 3, 1, 1, 33},
    {"navi31", 4, 0, 0, 22},   {"navi33", 4, 0, 4, 22},   {"phoenix", 4, 0, 2, 22}, {"strix1", 4, 0, 5, 22},
    {"gfx1201", 5, 0, 0, 9},
};

static int card_info(int fd, unsigned long request, void *arg)
{
    const struct drm_amdgpu_info *info = arg;
    const struct unit *unit = NULL;
    for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); ++i)
        if (!strcmp(units[i].card, amdgpu_dev->name)) unit = units + i;
    const uint32_t wanted = info->query_hw_ip.type;
    if (unit && info->query == AMDGPU_INFO_HW_IP_INFO &&
        (unit->vce ? wanted == AMDGPU_HW_IP_VCE : wanted == AMDGPU_HW_IP_VCN_ENC || (wanted == AMDGPU_HW_IP_VCN_DEC && unit->major < 4))) {
        const struct drm_amdgpu_info_hw_ip ip = {
            .hw_ip_version_major = unit->major, .hw_ip_version_minor = unit->minor, .ib_start_alignment = 256, .ib_size_alignment = 4,
            .available_rings = 1, .ip_discovery_version = unit->major << 16 | unit->minor << 8 | unit->revision,
        };
        memcpy((void *)(uintptr_t)info->return_pointer, &ip, MIN2(info->return_size, sizeof(ip)));
        return 0;
    }
    if (unit && info->query == AMDGPU_INFO_FW_VERSION && info->query_fw.fw_type == (unit->vce ? AMDGPU_INFO_FW_VCE : AMDGPU_INFO_FW_VCN)) {
        const char *asked = getenv("AMDGPU_VCN_FIRMWARE");
        const uint32_t version = asked ? (uint32_t)atoi(asked) : unit->firmware;
        const struct drm_amdgpu_info_firmware firmware = {.ver = unit->vce ? version << 24 : 1u << 20 | version << 12};
        memcpy((void *)(uintptr_t)info->return_pointer, &firmware, MIN2(info->return_size, sizeof(firmware)));
        return 0;
    }
    if (unit && info->query == AMDGPU_INFO_VIDEO_CAPS && info->video_cap.type == AMDGPU_INFO_VIDEO_CAPS_ENCODE) {
        struct drm_amdgpu_info_video_caps caps = {0};
        caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_MPEG4_AVC] =
            (struct drm_amdgpu_info_video_codec_info){.valid = 1, .max_width = 4096, .max_height = 4096, .max_pixels_per_frame = 4096 * 4096};
        const bool wide = !unit->vce && unit->major >= 3;
        const uint32_t width = wide ? 8192 : 4096, height = wide ? 4352 : 4096;
        caps.codec_info[AMDGPU_INFO_VIDEO_CAPS_CODEC_IDX_HEVC] =
            (struct drm_amdgpu_info_video_codec_info){.valid = 1, .max_width = width, .max_height = height, .max_pixels_per_frame = width * height};
        memcpy((void *)(uintptr_t)info->return_pointer, &caps, MIN2(info->return_size, sizeof(caps)));
        return 0;
    }
    return amdgpu_ioctl_info(fd, request, arg);
}

// What the encoders' firmware answers through radeonsi: a picture of eight bytes. The answer
// is wherever the driver put its buffer, so it is all over the host's memory.
static int allocate(int fd, unsigned long request, void *arg)
{
    const uint64_t size = ((union drm_amdgpu_gem_create *)arg)->in.bo_size, domains = ((union drm_amdgpu_gem_create *)arg)->in.domains;
    const int status = amdgpu_ioctl_gem_create(fd, request, arg);
    if (status || !(domains & AMDGPU_GEM_DOMAIN_GTT)) return status;
    struct shim_bo *bo = drm_shim_bo_lookup(drm_shim_fd_lookup(fd), ((union drm_amdgpu_gem_create *)arg)->out.handle);
    uint32_t page[1024] = {0};
    for (unsigned i = 0; i < 1024; i += 64) { page[i + 1] = 1; page[i + 4] = 8 /* VCE */; page[i + 6] = 8 /* VCN */; }
    for (uint64_t at = 0; at + sizeof(page) <= size; at += sizeof(page))
        if (pwrite(shim_device.mem_fd, page, sizeof(page), (off_t)(bo->mem_addr + at)) != sizeof(page)) return -ENOMEM;
    drm_shim_bo_put(bo);
    return 0;
}

// A dma-buf here is an empty file as long as the memory it stands for.
static struct { ino_t file; struct shim_bo *bo; } shared[64];
static int share(int fd, unsigned long request, void *arg)
{
    struct drm_prime_handle *prime = arg;
    struct shim_bo *bo = drm_shim_bo_lookup(drm_shim_fd_lookup(fd), prime->handle);
    if (!bo) return -ENOENT;
    const int file = memfd_create("dma-buf", MFD_CLOEXEC);
    struct stat about;
    if (file < 0 || ftruncate(file, bo->size) || fstat(file, &about)) return -ENOMEM;
    for (size_t i = 0; i < ARRAY_SIZE(shared); ++i)
        if (!shared[i].bo) {
            shared[i].file = about.st_ino;
            shared[i].bo = bo; // for good
            prime->fd = file;
            return 0;
        }
    return -ENOSPC;
}
static int take(int fd, unsigned long request, void *arg)
{
    struct drm_prime_handle *prime = arg;
    struct shim_fd *user = drm_shim_fd_lookup(fd);
    struct stat about;
    if (fstat(prime->fd, &about)) return -EBADF;
    for (size_t i = 0; i < ARRAY_SIZE(shared); ++i) {
        if (!shared[i].bo || shared[i].file != about.st_ino) continue;
        hash_table_foreach(user->handles, entry) if (entry->data == shared[i].bo) { prime->handle = (uint32_t)(uintptr_t)entry->key; return 0; }
        prime->handle = drm_shim_bo_get_handle(user, shared[i].bo);
        return 0;
    }
    return -EINVAL;
}
static int describe(int fd, unsigned long request, void *arg)
{
    const struct drm_amdgpu_gem_op *op = arg;
    if (op->op != AMDGPU_GEM_OP_GET_GEM_CREATE_INFO) return 0;
    struct shim_bo *bo = drm_shim_bo_lookup(drm_shim_fd_lookup(fd), op->handle);
    if (!bo) return -ENOENT;
    const struct drm_amdgpu_gem_create_in in = {.bo_size = bo->size, .alignment = 4096, .domains = AMDGPU_GEM_DOMAIN_VRAM};
    memcpy((void *)(uintptr_t)op->value, &in, sizeof(in));
    drm_shim_bo_put(bo);
    return 0;
}

extern ioctl_fn_t core_ioctls[];
void drm_shim_driver_init(void)
{
    card_init();
    amdgpu_ioctls[DRM_AMDGPU_INFO] = card_info;
    amdgpu_ioctls[DRM_AMDGPU_GEM_CREATE] = allocate;
    amdgpu_ioctls[DRM_AMDGPU_GEM_OP] = describe;
    core_ioctls[_IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD)] = share;
    core_ioctls[_IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE)] = take;
}
