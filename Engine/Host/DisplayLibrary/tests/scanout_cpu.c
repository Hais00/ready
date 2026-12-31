// SPDX-License-Identifier: GPL-3.0-only
// ReadyGPUClient.dylib without a card: the same three entry points, SwiftShader as
// the driver and shared memory as the images. The client runs unchanged.
// SwiftShader has no external memory on macOS, so an image of another program comes into
// the library's or the recorder's device the same way as the library's own go out: the shared pages take
// the place of the image's memory. Nothing is copied. The pages are mapped for
// reading only, so a write by the library's driver would end it.
#define VK_NO_PROTOTYPES
#include "scanout_cpu.h"
#include "ReadyDirectVulkanHandoff.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/un.h>

static int owner = -1;
static ReadyScanoutMode mode;
static RKScanoutPage *page;

static void done(void *context) {}

VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *out)
{
    void *driver = dlopen(getenv("READY_TEST_ICD"), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strlcpy(address.sun_path, getenv("READY_TEST_SCANOUT"), sizeof(address.sun_path));
    owner = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!driver || connect(owner, (struct sockaddr *)&address, sizeof(address))) return VK_ERROR_INITIALIZATION_FAILED;
    out->vendor_id = 0x1ae0; /* Google, software */
    out->device_id = 0xc0de;
    out->icd_resolver = (PFN_vk_icdGetInstanceProcAddr)dlsym(driver, "vk_icdGetInstanceProcAddr");
    out->release = done;
    return VK_SUCCESS;
}

static int ask(CPUAsk *question, int give, CPUAnswer *answer, int *take)
{
    int ignored;
    if (!cpu_send(owner, question, sizeof(*question), give) || !cpu_receive(owner, answer, sizeof(*answer), take ? take : &ignored))
        return -104;
    return answer->status;
}

static int port_open(void *context, ReadyScanoutMode *out)
{
    CPUAnswer answer;
    int fd;
    const char *rank = getenv("READY_TEST_RANK");
    const int rc = ask(&(CPUAsk){.op = CPU_OPEN, .value = rank ? (uint32_t)atoi(rank) : RK_SCANOUT_LIBRARY}, -1, &answer, &fd);
    if (fd >= 0) {
        if (!page) page = mmap(NULL, RK_SCANOUT_PAGE, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
    }
    if (!rc) *out = mode = answer.mode;
    return rc;
}

#define DEVICE(name) ((PFN_##name)d->device_proc(d->device, #name))
static size_t whole(size_t bytes) { return (bytes + 16383) & ~(size_t)16383; }

/* An image over `*fd`, or over new shared pages when that is -1. */
static int image_over(const ReadyScanoutDevice *d, uint32_t width, uint32_t height, VkImageUsageFlags usage, VkImageCreateFlags flags, int *fd, VkSubresourceLayout *layout, size_t *shared,
                      ReadyScanoutImage *out)
{
    static const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    const VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 2,
        .pViewFormats = formats};
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = flags ? &views : NULL, .flags = flags, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR, .usage = usage};
    if (DEVICE(vkCreateImage)(d->device, &info, NULL, &out->image)) return -95;
    VkMemoryRequirements needs;
    DEVICE(vkGetImageMemoryRequirements)(d->device, out->image, &needs);
    VkPhysicalDeviceMemoryProperties types;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)d->instance_proc(d->instance, "vkGetPhysicalDeviceMemoryProperties"))(d->physical, &types);
    uint32_t type = 0;
    while (!(needs.memoryTypeBits & 1u << type) || !(types.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ++type;
    /* This driver draws into ordinary memory of its process. Shared pages take the
     * place of that memory at the same address, as for the real card's client. */
    const size_t page_mask = 16383, bytes = *shared = whole(needs.size);
    const VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bytes + page_mask + 1, .memoryTypeIndex = type};
    /* Never given back: this process's allocator must not hand out pages that a
     * monitor or another program still looks at, or that cannot be written. */
    VkDeviceMemory memory;
    void *start;
    if (DEVICE(vkAllocateMemory)(d->device, &allocation, NULL, &memory) ||
        DEVICE(vkMapMemory)(d->device, memory, 0, VK_WHOLE_SIZE, 0, &start)) return -12;
    const size_t skip = -(uintptr_t)start & page_mask;
    if (DEVICE(vkBindImageMemory)(d->device, out->image, memory, skip)) return -12;
    const bool borrowed = *fd >= 0;
    if (!borrowed) {
        char name[32];
        snprintf(name, sizeof(name), "/rs%08x%08x", arc4random(), arc4random());
        *fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        shm_unlink(name);
        if (*fd < 0 || ftruncate(*fd, (off_t)bytes)) return -12;
    }
    if (mmap((char *)start + skip, bytes, borrowed ? PROT_READ : PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, *fd, 0) == MAP_FAILED)
        return -12;
    DEVICE(vkGetImageSubresourceLayout)(d->device, out->image, &(VkImageSubresource){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0}, layout);
    return 0;
}

static void discard(const ReadyScanoutDevice *d, ReadyScanoutImage *out)
{
    if (out->image) DEVICE(vkDestroyImage)(d->device, out->image, NULL);
    *out = (ReadyScanoutImage){0};
}

/* A driver, or the disk below it, that does not answer for a while. Once for each file. */
static void slow(void)
{
    const char *path = getenv("READY_TEST_SLOW");
    if (path && !unlink(path)) sleep(5);
}

static int port_add(void *context, const ReadyScanoutDevice *d, ReadyScanoutImage *out)
{
    slow();
    *out = (ReadyScanoutImage){0};
    VkSubresourceLayout layout;
    size_t bytes;
    int fd = -1;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | d->usage;
    const int made = image_over(d, mode.width, mode.height, usage, d->flags, &fd, &layout, &bytes, out);
    if (made) return made;
    CPUAnswer answer;
    const int rc = ask(&(CPUAsk){.op = CPU_ADD, .epoch = mode.epoch, .bytes = bytes, .image = {.width = mode.width,
        .height = mode.height, .bytes = bytes, .usage = usage, .flags = d->flags, .fourcc = mode.fourcc, .offset = (uint32_t)layout.offset, .pitch = (uint32_t)layout.rowPitch}}, fd, &answer, NULL);
    close(fd);
    if (rc) discard(d, out);
    out->buffer = answer.buffer;
    return rc;
}

/* A scanout image, or one of a page. */
static int lend(const ReadyScanoutDevice *d, uint32_t op, uint64_t stream, uint32_t image, ReadyScanoutImage *out)
{
    *out = (ReadyScanoutImage){0};
    int rc = -95;
    for (uint32_t form = 0; form < RK_SCANOUT_FORMS && rc == -95; ++form) {
        CPUAnswer answer;
        int fd;
        rc = ask(&(CPUAsk){.op = op, .stream = stream, .buffer = image, .value = form}, -1, &answer, &fd);
        if (rc) continue;
        VkSubresourceLayout layout;
        size_t bytes;
        rc = image_over(d, answer.image.width, answer.image.height, answer.image.usage, answer.image.flags, &fd, &layout, &bytes, out);
        close(fd);
        if (!rc && (bytes != answer.image.bytes || layout.rowPitch != answer.image.pitch || layout.offset != answer.image.offset)) rc = -22;
        if (rc) discard(d, out);
        else out->buffer = image;
    }
    return rc;
}

static int port_lend(void *context, const ReadyScanoutDevice *d, uint32_t image, ReadyScanoutImage *out)
{
    return lend(d, CPU_LEND, 0, image, out);
}

static int port_compose(void *context, int on)
{
    CPUAnswer answer;
    return ask(&(CPUAsk){.op = CPU_COMPOSE, .value = on != 0}, -1, &answer, NULL);
}
static int port_take(void *context, ReadyScanoutPicture *picture)
{
    CPUAnswer answer;
    const int rc = ask(&(CPUAsk){.op = CPU_TAKE}, -1, &answer, NULL);
    if (!rc) *picture = answer.picture;
    return rc;
}
static int port_watch(void *context, ReadyScanoutShown *shown)
{
    CPUAnswer answer;
    const int rc = ask(&(CPUAsk){.op = CPU_WATCH}, -1, &answer, NULL);
    if (!rc) *shown = answer.shown;
    return rc;
}
static int port_release(void *context)
{
    CPUAnswer answer;
    return ask(&(CPUAsk){.op = CPU_RELEASE}, -1, &answer, NULL);
}
static int port_configure(void *context, const char *connector, const uint32_t wanted[3])
{
    CPUAnswer answer;
    if (connector && strcmp(connector, "DP-1")) return -22;
    return ask(&(CPUAsk){.op = CPU_CONFIGURE, .mode = {wanted[0], wanted[1], wanted[2]}}, -1, &answer, NULL);
}

static int port_show(void *context, uint32_t buffer, uint64_t serial)
{
    CPUAnswer answer;
    return ask(&(CPUAsk){.op = CPU_SHOW, .epoch = mode.epoch, .buffer = buffer, .serial = serial}, -1, &answer, NULL);
}

static void port_state(void *context, ReadyScanoutState *state)
{
    if (page) rk_scanout_read(page, state);
    else *state = (ReadyScanoutState){0};
}
static void port_wait(void *context, uint32_t seen, uint64_t ns) { if (page) rk_scanout_sleep(page, seen, ns); }
static void port_interrupt(void *context) { if (page) rk_scanout_wake(page); }
static void port_outputs(void *context, ReadyScanoutOutputs *outputs)
{
    if (page) rk_scanout_read_outputs(page, outputs);
    else *outputs = (ReadyScanoutOutputs){0};
}
static void port_close(void *context)
{
    CPUAnswer answer;
    (void)ask(&(CPUAsk){.op = CPU_END}, -1, &answer, NULL);
    page = NULL; /* the mapping stays: another thread may still look at it */
}

int ready_scanout_port_v1(ReadyScanoutPort *port)
{
    *port = (ReadyScanoutPort){READY_SCANOUT_VERSION, sizeof(*port), NULL, NULL, 0, port_open, port_add, port_show,
                               port_state, port_wait, port_interrupt, port_outputs, port_close,
                               port_compose, port_lend, port_take, port_configure, port_watch, port_release};
    return 0;
}

/* The library's side only: the pages of this test are drawn by the owner's stand-in. */
static int page_open(uint64_t *stream) { return -95; }
static int page_add(uint64_t stream, const ReadyScanoutDevice *d, uint32_t width, uint32_t height, ReadyScanoutImage *out) { return -95; }
static int page_show(uint64_t stream, uint32_t buffer, uint32_t *busy) { return -95; }
static int page_close(uint64_t stream) { return -95; }
static int page_take(uint64_t stream, ReadyPagePicture *picture)
{
    CPUAnswer answer;
    const int rc = ask(&(CPUAsk){.op = CPU_PAGE_TAKE, .stream = stream}, -1, &answer, NULL);
    if (!rc) *picture = answer.page;
    return rc;
}
static int page_lend(uint64_t stream, const ReadyScanoutDevice *d, uint32_t buffer, ReadyScanoutImage *out)
{
    return lend(d, CPU_PAGE_LEND, stream, buffer, out);
}
static int page_leave(uint64_t stream)
{
    CPUAnswer answer;
    return ask(&(CPUAsk){.op = CPU_PAGE_LEAVE, .stream = stream}, -1, &answer, NULL);
}

int ready_page_port_v1(ReadyPagePort *port)
{
    *port = (ReadyPagePort){READY_PAGE_VERSION, sizeof(*port), page_open, page_add, page_show, page_close, page_take, page_lend, page_leave};
    return 0;
}
