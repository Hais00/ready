/* SPDX-License-Identifier: GPL-3.0-only
 * ReadyScanoutPort and ReadyPagePort for a client of the shared owner. The image and its memory
 * belong to the client's VkDevice. The owner gets a name, never a descriptor.
 *
 * Every program also lets its own driver export the memory, as Linux programs do for a
 * compositor: vkGetMemoryFdKHR. The library (a game's) and the recorder (what was on
 * the monitor) import that file, or, when their driver does not take it, the one that
 * the owner made for the monitor. DMA-BUF would need
 * a DRM node in the client, and there is none. */
#define VK_NO_PROTOTYPES
#include "ScanoutClient.h"
#include "Pages.h"
#include <stdio.h>
#include <string.h>

extern bool rk_amd_client; /* AMDClient.inc: RADV, whose images the owner gets as dma-bufs */
enum { PLANES_ONE = 1, LIST = 128, NO_DEVICE = -19, STALE = -116, DENIED = -13, INVALID = -22, UNSUPPORTED = -95, NO_MEMORY = -12 };

static struct {
    ReadyScanoutMode mode;
    RKScanoutPage *page;
} monitor;

/* Where an image is for: the monitor, or a stream of pictures for the library. */
typedef struct {
    uint32_t width, height, fourcc, epoch;
    uint64_t stream; /* 0: the monitor */
} Target;

static int port_open(void *context, ReadyScanoutMode *mode)
{
    const int rc = rk_monitor_open(&monitor.mode, &monitor.page);
    if (!rc) *mode = monitor.mode;
    return rc;
}

#define INSTANCE(d, name) ((PFN_##name)(d)->instance_proc((d)->instance, #name))
#define DEVICE(d, name) ((PFN_##name)(d)->device_proc((d)->device, #name))

static bool offers(const ReadyScanoutDevice *d, const char *name)
{
    static VkExtensionProperties all[512];
    uint32_t count = 512;
    (void)INSTANCE(d, vkEnumerateDeviceExtensionProperties)(d->physical, NULL, &count, all);
    for (uint32_t i = 0; i < count; ++i) if (!strcmp(all[i].extensionName, name)) return true;
    return false;
}

/* A page is never on the plane: what the owner can check is enough. */
static bool readable(uint64_t modifier)
{
    const RKScanoutImage any = {.width = 1, .height = 1, .pitch = 64, .modifier = modifier};
    return rk_scanout_fits(&any, UINT64_MAX);
}
static bool shown_on_plane(uint64_t modifier)
{
    for (uint32_t i = 0; i < monitor.mode.modifier_count; ++i) if (monitor.mode.modifiers[i] == modifier) return true;
    return false;
}

/* What the plane, or the library, and the driver have in common, tiled before linear. */
static VkFormat pixel_format(uint32_t fourcc)
{
    /* AB30 has the same Vulkan layout for web textures and monitor images.
     * Only the stream token determines whether it is a page. */
    if (ready_display_red_low(fourcc)) return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    if (ready_display_is_10bit(fourcc)) return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    return VK_FORMAT_B8G8R8A8_UNORM;
}

static unsigned layouts(const ReadyScanoutDevice *d, bool page, uint32_t fourcc, uint64_t out[LIST])
{
    const VkFormatFeatureFlags use = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        (page ? VK_FORMAT_FEATURE_TRANSFER_DST_BIT : 0);
    VkDrmFormatModifierPropertiesEXT offered[LIST];
    VkDrmFormatModifierPropertiesListEXT list = {.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
        .drmFormatModifierCount = LIST, .pDrmFormatModifierProperties = offered};
    VkFormatProperties2 format = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    INSTANCE(d, vkGetPhysicalDeviceFormatProperties2)(d->physical, pixel_format(fourcc), &format);
    unsigned count = 0;
    for (unsigned linear = 0; linear < 2; ++linear)
        for (uint32_t i = 0; i < list.drmFormatModifierCount; ++i) {
            const VkDrmFormatModifierPropertiesEXT *m = &offered[i];
            if ((m->drmFormatModifier == 0) != linear || m->drmFormatModifierPlaneCount != PLANES_ONE ||
                (m->drmFormatModifierTilingFeatures & use) != use) continue;
            if (page ? readable(m->drmFormatModifier) : shown_on_plane(m->drmFormatModifier)) out[count++] = m->drmFormatModifier;
        }
    return count;
}

/* Both programs make the image with these same words: Vulkan wants an imported one to
 * be identical. */
static int create(const ReadyScanoutDevice *d, uint32_t width, uint32_t height, uint32_t fourcc, uint64_t modifier, bool explicit_layout,
                  VkImageUsageFlags usage, VkImageCreateFlags flags, VkImage *out)
{
    if (pixel_format(fourcc) != VK_FORMAT_B8G8R8A8_UNORM && flags) return UNSUPPORTED;
    const VkImageDrmFormatModifierListCreateInfoEXT one = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = 1, .pDrmFormatModifiers = &modifier};
    static const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    const VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = explicit_layout ? &one : NULL, .viewFormatCount = 2, .pViewFormats = formats};
    const VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT ? (const void *)&views : views.pNext,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external, .flags = flags,
        .imageType = VK_IMAGE_TYPE_2D, .format = pixel_format(fourcc),
        .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .usage = usage,
        .tiling = explicit_layout ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR};
    return DEVICE(d, vkCreateImage)(d->device, &image, NULL, out) ? UNSUPPORTED : 0;
}

static VkSubresourceLayout plane_of(const ReadyScanoutDevice *d, VkImage image, bool explicit_layout)
{
    const VkImageSubresource plane = {explicit_layout ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    DEVICE(d, vkGetImageSubresourceLayout)(d->device, image, &plane, &layout);
    return layout;
}

static void discard(const ReadyScanoutDevice *d, ReadyScanoutImage *out)
{
    if (out->image) DEVICE(d, vkDestroyImage)(d->device, out->image, NULL);
    if (out->memory) DEVICE(d, vkFreeMemory)(d->device, out->memory, NULL);
    *out = (ReadyScanoutImage){0};
}

/* What a reader will import. Without it the picture still reaches the monitor. */
static int offer(const ReadyScanoutDevice *d, VkDeviceMemory memory)
{
    const VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = memory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    const PFN_vkGetMemoryFdKHR get = DEVICE(d, vkGetMemoryFdKHR);
    int fd = -1;
    rk_share_note("export");
    const VkResult result = get ? get(d->device, &info, &fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
    rk_share_note(NULL);
    fprintf(stderr, "READY_SCANOUT_PORT export=opaque-fd file=%d known=%d result=%d\n", fd, rk_file_name(fd) != 0, result);
    return result ? -1 : fd;
}

static int hand_over(const Target *to, const RKScanoutImage *image, uint32_t *buffer)
{
    return to->stream ? rk_stream_add(to->stream, image, buffer) : rk_monitor_add(to->epoch, image, buffer);
}

static int build(const ReadyScanoutDevice *d, const Target *to, uint64_t modifier, bool explicit_layout, bool contiguous, ReadyScanoutImage *out)
{
    *out = (ReadyScanoutImage){0};
    RKScanoutImage scanout = {.width = to->width, .height = to->height, .fourcc = to->fourcc,
        .modifier = modifier, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | d->usage, .flags = d->flags};
    if (d->flags & ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) return INVALID;
    /* By the library, and by a recorder that may come at any time: the images are the same with and without it. */
    scanout.usage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (to->stream) scanout.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (create(d, scanout.width, scanout.height, scanout.fourcc, modifier, explicit_layout, scanout.usage, scanout.flags, &out->image)) return UNSUPPORTED;
    VkMemoryRequirements needs;
    DEVICE(d, vkGetImageMemoryRequirements)(d->device, out->image, &needs);
    VkPhysicalDeviceMemoryProperties types;
    INSTANCE(d, vkGetPhysicalDeviceMemoryProperties)(d->physical, &types);
    uint32_t type = types.memoryTypeCount;
    for (uint32_t i = 0; i < types.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = types.memoryTypes[i].propertyFlags;
        if (!(needs.memoryTypeBits & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        type = i;
        if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
    }
    if (type == types.memoryTypeCount) return UNSUPPORTED;
    const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = out->image};
    const VkExportMemoryAllocateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &dedicated,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    const VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &export,
        .allocationSize = needs.size, .memoryTypeIndex = type};
    rk_memory_watch(contiguous ? needs.size : 0);
    const VkResult got = DEVICE(d, vkAllocateMemory)(d->device, &allocation, NULL, &out->memory);
    /* RADV's memory has no RM name: its dma-buf below is the image's only name. */
    const bool named = rk_memory_named(needs.size, &scanout.root, &scanout.memory) || rk_amd_client;
    if (rk_amd_client) scanout.root = scanout.memory = 0;
    if (got) return NO_MEMORY;
    if (DEVICE(d, vkBindImageMemory)(d->device, out->image, out->memory, 0)) return NO_MEMORY;
    const VkSubresourceLayout layout = plane_of(d, out->image, explicit_layout);
    scanout.offset = (uint32_t)layout.offset;
    scanout.pitch = (uint32_t)layout.rowPitch;
    if (!named || layout.offset > UINT32_MAX || layout.rowPitch > UINT32_MAX) return INVALID;
    scanout.bytes = needs.size;
    scanout.type = type;
    const int file = offer(d, out->memory);
    if (rk_amd_client && file < 0) return UNSUPPORTED;
    scanout.file = file < 0 ? 0 : rk_file_name(file);
    int rc = hand_over(to, &scanout, &out->buffer);
    if (rc == DENIED && scanout.file && !rk_amd_client) { /* not the same memory in the owner's eyes: show it all the same */
        fprintf(stderr, "READY_SCANOUT_PORT export=opaque-fd refused by the owner\n");
        scanout.file = 0;
        rc = hand_over(to, &scanout, &out->buffer);
    }
    if (file >= 0) rk_file_close(file); /* the owner has its own copy */
    return rc;
}

static int make(const ReadyScanoutDevice *d, const Target *to, ReadyScanoutImage *out)
{
    uint64_t known[LIST] = {0}; /* linear, without the extension */
    const bool explicit_layout = offers(d, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    const unsigned count = explicit_layout ? layouts(d, to->stream != 0, to->fourcc, known) : 1;
    if (!to->stream && ready_display_is_10bit(to->fourcc) && !explicit_layout && !shown_on_plane(0)) return UNSUPPORTED;
    int rc = UNSUPPORTED;
    /* The NVIDIA KMS import can succeed even for an allocation made of
     * disjoint pieces. Only the monitor needs a contiguous backing store.
     * Leave application textures, browser pages and RADV alone. */
    const bool contiguous = !to->stream && !rk_amd_client;
    for (unsigned i = 0; i < count; ++i) {
        rc = build(d, to, known[i], explicit_layout, contiguous, out);
        fprintf(stderr, "READY_SCANOUT_PORT page=%d image=%ux%u modifier=%#llx explicit=%d contiguous=%u status=%d\n",
                to->stream != 0, to->width, to->height, known[i], explicit_layout, (unsigned)contiguous, rc);
        if (!rc) return 0;
        discard(d, out);
        if (rc == NO_DEVICE || rc == STALE) return rc;
    }
    return rc;
}

static int port_add(void *context, const ReadyScanoutDevice *d, ReadyScanoutImage *out)
{
    return make(d, &(Target){monitor.mode.width, monitor.mode.height, monitor.mode.fourcc, monitor.mode.epoch, 0}, out);
}

static int import(const ReadyScanoutDevice *d, const RKScanoutImage *lent, int *file, VkResult *result, ReadyScanoutImage *out)
{
    const bool explicit_layout = offers(d, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    if (!lent->bytes || lent->type >= 32) return INVALID;
    if (create(d, lent->width, lent->height, lent->fourcc, lent->modifier, explicit_layout, lent->usage, lent->flags, &out->image)) return UNSUPPORTED;
    VkMemoryRequirements needs;
    DEVICE(d, vkGetImageMemoryRequirements)(d->device, out->image, &needs);
    const VkSubresourceLayout layout = plane_of(d, out->image, explicit_layout);
    if (needs.size > lent->bytes || !(needs.memoryTypeBits & 1u << lent->type) || layout.offset != lent->offset ||
        layout.rowPitch != lent->pitch) return INVALID; /* not the image the game described */
    const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = out->image};
    const VkImportMemoryFdInfoKHR from = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, .fd = *file};
    const VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &from,
        .allocationSize = lent->bytes, .memoryTypeIndex = lent->type};
    *result = DEVICE(d, vkAllocateMemory)(d->device, &allocation, NULL, &out->memory);
    if (*result) return NO_MEMORY;
    *file = -1; /* the driver has it now */
    *result = DEVICE(d, vkBindImageMemory)(d->device, out->image, out->memory, 0);
    return *result ? NO_MEMORY : 0;
}

static int borrow(const ReadyScanoutDevice *d, uint64_t stream, uint32_t image, ReadyScanoutImage *out)
{
    static const char *const names[RK_SCANOUT_FORMS] = {"driver", "owner"};
    int rc = UNSUPPORTED;
    for (unsigned form = 0; form < RK_SCANOUT_FORMS; ++form) {
        RKScanoutImage lent = {0};
        int file = -1;
        VkResult result = VK_SUCCESS;
        *out = (ReadyScanoutImage){0};
        rc = stream ? rk_stream_lend(stream, image, form, &lent, &file) : rk_monitor_lend(image, form, &lent, &file);
        const bool given = !rc;
        if (given) {
            rk_share_note("import");
            rc = import(d, &lent, &file, &result, out);
            rk_share_note(NULL);
            if (file >= 0) rk_file_close(file);
        }
        fprintf(stderr, "READY_SCANOUT_PORT page=%d lend=%u export=%s lent=%d image=%ux%u modifier=%#llx bytes=%llu type=%u usage=%#x "
                "flags=%#x result=%d status=%d\n", stream != 0, image, names[form], given, lent.width, lent.height, lent.modifier, lent.bytes, lent.type,
                lent.usage, lent.flags, result, rc);
        if (!rc) { out->buffer = image; return 0; }
        discard(d, out);
        if (rc == STALE || rc == NO_DEVICE) break;
    }
    return rc;
}

static int port_lend(void *context, const ReadyScanoutDevice *d, uint32_t image, ReadyScanoutImage *out) { return borrow(d, 0, image, out); }

static int port_compose(void *context, int on) { return rk_monitor_compose(on); }
static int port_take(void *context, ReadyScanoutPicture *picture) { return rk_monitor_take(picture); }
static int port_configure(void *context, const char *connector, const uint32_t mode[3]) { return rk_monitor_configure(connector, mode); }
static int port_watch(void *context, ReadyScanoutShown *shown) { return rk_monitor_watch(shown); }
static int port_release(void *context) { return rk_monitor_release(); }

static int port_show(void *context, uint32_t buffer, uint64_t serial)
{
    return rk_monitor_show(monitor.mode.epoch, buffer, serial);
}

static void port_state(void *context, ReadyScanoutState *state)
{
    if (monitor.page) rk_scanout_read(monitor.page, state);
    else *state = (ReadyScanoutState){0};
}

static void port_wait(void *context, uint32_t seen, uint64_t nanoseconds)
{
    if (monitor.page) rk_scanout_sleep(monitor.page, seen, nanoseconds);
}

static void port_interrupt(void *context)
{
    if (monitor.page) rk_scanout_wake(monitor.page);
}

static void port_outputs(void *context, ReadyScanoutOutputs *outputs)
{
    if (monitor.page) rk_scanout_read_outputs(monitor.page, outputs);
    else *outputs = (ReadyScanoutOutputs){0};
}

static void port_close(void *context)
{
    rk_monitor_end(monitor.page);
    monitor.page = NULL;
}

__attribute__((visibility("default"))) int ready_scanout_port_v1(ReadyScanoutPort *port)
{
    static const char *const extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
    if (port->version != READY_SCANOUT_VERSION || port->size != sizeof(*port)) return INVALID;
    *port = (ReadyScanoutPort){READY_SCANOUT_VERSION, sizeof(*port), &monitor, extensions, 2, port_open, port_add, port_show,
                               port_state, port_wait, port_interrupt, port_outputs, port_close,
                               port_compose, port_lend, port_take, port_configure, port_watch, port_release};
    return 0;
}

/* Optional entry point. The library requests PQ only after opening the
 * monitor and before adding buffers. An old owner rejects this request. */
__attribute__((visibility("default"))) int ready_scanout_hdr_v1(ReadyScanoutMode *mode, int enable)
{
    if (!mode || !monitor.page || !monitor.mode.compositor || mode->epoch != monitor.mode.epoch ||
        (enable != 0 && enable != 1)) return INVALID;
    ReadyScanoutMode selected = monitor.mode;
    const int rc = rk_monitor_hdr(&selected, enable);
    if (!rc) *mode = monitor.mode = selected;
    return rc;
}

__attribute__((visibility("default"))) int ready_scanout_color_v1(ReadyScanoutMode *mode, ReadyDisplayColor *color)
{
    if (!mode || !monitor.page || !monitor.mode.compositor || mode->epoch != monitor.mode.epoch ||
        !ready_display_color_valid(color)) return INVALID;
    ReadyScanoutMode selected = monitor.mode;
    const int rc = rk_monitor_color(&selected, color);
    if (!rc) *mode = monitor.mode = selected;
    return rc;
}

static int page_add(uint64_t stream, const ReadyScanoutDevice *d, uint32_t width, uint32_t height, ReadyScanoutImage *out)
{
    *out = (ReadyScanoutImage){0};
    if (!stream || !width || !height) return INVALID;
    return make(d, &(Target){width, height, RK_PAGE_FORMAT, 0, stream}, out);
}
static int page_lend(uint64_t stream, const ReadyScanoutDevice *d, uint32_t buffer, ReadyScanoutImage *out)
{
    *out = (ReadyScanoutImage){0};
    return stream ? borrow(d, stream, buffer, out) : INVALID;
}

__attribute__((visibility("default"))) int ready_page_port_v1(ReadyPagePort *port)
{
    if (port->version != READY_PAGE_VERSION || port->size != sizeof(*port)) return INVALID;
    *port = (ReadyPagePort){READY_PAGE_VERSION, sizeof(*port), rk_stream_open, page_add, rk_stream_show, rk_stream_close,
                            rk_stream_take, page_lend, rk_stream_leave};
    return 0;
}

static int page_add_hdr(uint64_t stream, const ReadyScanoutDevice *d, uint32_t width, uint32_t height, ReadyScanoutImage *out)
{
    *out = (ReadyScanoutImage){0};
    if (!stream || !width || !height || d->flags) return INVALID;
    return make(d, &(Target){width, height, RK_PAGE_HDR, 0, stream}, out);
}

/* Readers use the ordinary take/lend pair. The owner determines the actual
 * Vulkan format, never the description of a picture written by the page. */
__attribute__((visibility("default"))) int ready_page_port_hdr_v1(ReadyPagePort *port)
{
    const int rc = ready_page_port_v1(port);
    if (!rc) {
        port->open = rk_stream_open_hdr;
        port->add = page_add_hdr;
    }
    return rc;
}

__attribute__((visibility("default"))) int ready_page_port_sdr10_v1(ReadyPagePort *port)
{
    const int rc = ready_page_port_hdr_v1(port);
    if (!rc) port->open = rk_stream_open_sdr10;
    return rc;
}
