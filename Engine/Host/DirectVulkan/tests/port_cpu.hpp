// SPDX-License-Identifier: GPL-3.0-only
// The scanout port of a game without a card, in one process: the real broker, a
// monitor made of a clock, SwiftShader as the driver and shared memory as the images.
#pragma once
#include <atomic> // these two before <stdatomic.h>, whose macros have the same names
#include <functional>
#include <memory>
#include "../../DisplayLibrary/tests/scanout_monitor.hpp"
#include "../ReadyPortPresent.h"
#include <dlfcn.h>

inline void good(VkResult result, const char *what) { ensure(result == VK_SUCCESS, std::string(what) + " " + std::to_string(result)); }
inline void pause(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// One lease of the broker. Other programs of the test use it without Vulkan.
struct Lease {
    RKScanout *const broker;
    const unsigned rank;
    RKScanoutPage *page = nullptr;
    RKScanoutLease *lease = nullptr;
    ReadyScanoutMode mode{};

    Lease(RKScanout *s, unsigned r) : broker(s), rank(r) {}
    ~Lease() { leave(); }
    int open()
    {
        if (!lease) {
            if (!page) page = static_cast<RKScanoutPage *>(mmap(nullptr, RK_SCANOUT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0));
            std::memset(static_cast<void *>(page), 0, RK_SCANOUT_PAGE);
            lease = rk_scanout_join(broker, rank, page);
        }
        return rk_scanout_mode(lease, &mode);
    }
    void leave() { rk_scanout_leave(lease); lease = nullptr; }
    int add(int fd, size_t bytes, uint32_t offset, uint32_t pitch, uint32_t *buffer)
    {
        RKScanoutImage image{};
        image.width = mode.width;
        image.height = mode.height;
        image.fourcc = mode.fourcc;
        image.offset = offset;
        image.pitch = pitch;
        image.reserved = uint32_t(bytes / 16384); // see Panel::import
        const RKScanoutFiles files{0, {-1, fd}};
        return rk_scanout_add(lease, mode.epoch, &image, &files, buffer);
    }
    static int memory(size_t bytes)
    {
        // SwiftShader imports a seekable file. Darwin's shm_open descriptors aren't seekable.
        auto name = (std::filesystem::temp_directory_path() / "ready-port-XXXXXX").string();
        const int fd = mkstemp(name.data());
        ensure(fd >= 0 && !unlink(name.c_str()) && !ftruncate(fd, off_t(bytes)), "shared memory");
        return fd;
    }
    // One picture of one color.
    void fill(uint32_t color)
    {
        ensure(!open(), "open a lease");
        const size_t bytes = (size_t(mode.width) * 4 * mode.height + 16383) / 16384 * 16384;
        const int fd = memory(bytes);
        auto *pixels = static_cast<uint32_t *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        std::fill(pixels, pixels + size_t(mode.width) * mode.height, color);
        munmap(pixels, bytes);
        uint32_t buffer;
        ensure(!add(fd, bytes, 0, mode.width * 4, &buffer) && !rk_scanout_show(lease, mode.epoch, buffer, 1), "fill a lease");
        close(fd);
    }
};

// What the game's process sees. `events` counts what reaches the owner.
struct TestPort {
    static inline TestPort *current = nullptr;
    Lease lease;
    std::mutex lock;
    std::vector<VkImage> images;
    std::map<uint64_t, uint64_t> shown; // serial, time of the call
    unsigned opens = 0, adds = 0, closes = 0;
    std::atomic<unsigned> users{0};
    std::atomic<bool> closed{true};
    std::thread::id caller;

    explicit TestPort(RKScanout *broker) : lease(broker, RK_SCANOUT_GAME) { current = this; }

    // The port's rule: one thread calls what changes something.
    void one()
    {
        std::lock_guard guard(lock);
        if (caller == std::thread::id()) caller = std::this_thread::get_id();
        ensure(caller == std::this_thread::get_id(), "a second thread calls the port");
    }
    static int open(void *, ReadyScanoutMode *mode)
    {
        auto &t = *current;
        t.one();
        ++t.opens;
        const int rc = t.lease.open();
        t.closed = false;
        if (!rc) *mode = t.lease.mode;
        return rc;
    }
    static int add(void *, const ReadyScanoutDevice *d, ReadyScanoutImage *out)
    {
        auto &t = *current;
        t.one();
#define DEVICE(name) reinterpret_cast<PFN_##name>(d->device_proc(d->device, #name))
        const auto &mode = t.lease.mode;
        const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
        const VkImageFormatListCreateInfo views{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 2, formats};
        constexpr auto handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        const VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, d->flags ? &views : nullptr, handle};
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external, d->flags, VK_IMAGE_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM,
            {mode.width, mode.height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | d->usage};
        if (DEVICE(vkCreateImage)(d->device, &info, nullptr, &out->image)) return -95;
        VkMemoryRequirements needs;
        DEVICE(vkGetImageMemoryRequirements)(d->device, out->image, &needs);
        VkPhysicalDeviceMemoryProperties types;
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(d->instance_proc(d->instance, "vkGetPhysicalDeviceMemoryProperties"))(d->physical, &types);
        uint32_t type = 0;
        while (!(needs.memoryTypeBits & 1u << type) || !(types.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ++type;
        // A plane still reads the last picture after vkFreeMemory. Give SwiftShader
        // and the panel separate mappings of the same anonymous file. Mapping shared
        // pages over the driver's heap lets its allocator scribble on a visible image.
        const size_t bytes = (needs.size + 16383) & ~size_t(16383);
        const int fd = Lease::memory(bytes);
        const VkImportMemoryFdInfoKHR imported{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, handle, dup(fd)};
        const VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imported, bytes, type};
        if (imported.fd < 0 || DEVICE(vkAllocateMemory)(d->device, &allocation, nullptr, &out->memory)) {
            if (imported.fd >= 0) ::close(imported.fd);
            ::close(fd);
            return -12;
        }
        if (DEVICE(vkBindImageMemory)(d->device, out->image, out->memory, 0)) { ::close(fd); return -12; }
        VkSubresourceLayout layout;
        const VkImageSubresource plane{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        DEVICE(vkGetImageSubresourceLayout)(d->device, out->image, &plane, &layout);
        const int rc = t.lease.add(fd, bytes, uint32_t(layout.offset), uint32_t(layout.rowPitch), &out->buffer);
        ::close(fd);
#undef DEVICE
        std::lock_guard guard(t.lock);
        if (!rc) { ++t.adds; t.images.push_back(out->image); }
        return rc;
    }
    static int show(void *, uint32_t buffer, uint64_t serial)
    {
        auto &t = *current;
        t.one();
        const int rc = rk_scanout_show(t.lease.lease, t.lease.mode.epoch, buffer, serial);
        std::lock_guard guard(t.lock);
        if (!rc) t.shown[serial] = now();
        return rc;
    }
    static void state(void *, ReadyScanoutState *s)
    {
        auto &t = *current;
        ++t.users;
        ensure(!t.closed, "the page is read after close()");
        rk_scanout_read(t.lease.page, s);
        --t.users;
    }
    static void wait(void *, uint32_t seen, uint64_t ns)
    {
        auto &t = *current;
        ++t.users;
        ensure(!t.closed, "the page is read after close()");
        rk_scanout_sleep(t.lease.page, seen, ns);
        --t.users;
    }
    static void interrupt(void *) { rk_scanout_wake(current->lease.page); }
    static void outputs(void *, ReadyScanoutOutputs *o) { rk_scanout_read_outputs(current->lease.page, o); }
    static void close(void *)
    {
        auto &t = *current;
        t.one();
        t.closed = true;
        ensure(!t.users, "close() while the page is read");
        ++t.closes;
        t.lease.leave();
        std::lock_guard guard(t.lock);
        t.caller = {}; // the next one that opens it can be another
    }
    static int get(ReadyScanoutPort *port)
    {
        if (port->version != READY_SCANOUT_VERSION || port->size != sizeof(*port)) return -22;
        *port = {};
        port->version = READY_SCANOUT_VERSION;
        port->size = sizeof(*port);
        static const char *const extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
        port->extensions = extensions;
        port->extension_count = std::size(extensions);
        port->open = open; port->add = add; port->show = show; port->state = state; port->wait = wait;
        port->interrupt = interrupt; port->outputs = outputs; port->close = close;
        return 0;
    }
};

// A Vulkan device of the software driver.
struct GPU {
    PFN_vkGetInstanceProcAddr instanceProc = nullptr;
    PFN_vkGetDeviceProcAddr deviceProc = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::mutex queueLock;

    GPU()
    {
        void *driver = dlopen(std::getenv("READY_TEST_ICD"), RTLD_NOW | RTLD_LOCAL);
        ensure(driver, "READY_TEST_ICD");
        instanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(driver, "vk_icdGetInstanceProcAddr"));
        uint32_t version = 5;
        good(reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(driver, "vk_icdNegotiateLoaderICDInterfaceVersion"))(&version), "driver interface");
        const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "port test", 1, nullptr, 1, VK_API_VERSION_1_3};
        const VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
        good(reinterpret_cast<PFN_vkCreateInstance>(instanceProc(nullptr, "vkCreateInstance"))(&info, nullptr, &instance), "instance");
        uint32_t count = 1;
        (void)reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(instanceProc(instance, "vkEnumeratePhysicalDevices"))(instance, &count, &physical);
        const float priority = 1;
        const VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
        VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
        d.queueCreateInfoCount = 1;
        d.pQueueCreateInfos = &q;
        d.enabledExtensionCount = std::size(extensions);
        d.ppEnabledExtensionNames = extensions;
        good(reinterpret_cast<PFN_vkCreateDevice>(instanceProc(instance, "vkCreateDevice"))(physical, &d, nullptr, &device), "device");
        deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(instanceProc(instance, "vkGetDeviceProcAddr"));
        proc<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(device, 0, 0, &queue);
    }
    ~GPU()
    {
        proc<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(device);
        proc<PFN_vkDestroyDevice>("vkDestroyDevice")(device, nullptr);
        reinterpret_cast<PFN_vkDestroyInstance>(instanceProc(instance, "vkDestroyInstance"))(instance, nullptr);
    }
    template<class Fn> Fn proc(const char *name) const { return reinterpret_cast<Fn>(deviceProc(device, name)); }
    ReadyPortDevice port()
    {
        return {instance, physical, device, instanceProc, deviceProc, queue, 0, this,
                [](void *c) { static_cast<GPU *>(c)->queueLock.lock(); }, [](void *c) { static_cast<GPU *>(c)->queueLock.unlock(); }};
    }
};
