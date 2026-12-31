// SPDX-License-Identifier: GPL-3.0-only
// A Linux title on the monitor of the card's owner, offline: the resident display
// module as a client, and the guest's Vulkan table with swapchains of the port.
// No guest runs and no GPU is opened. See ../../DirectVulkan/tests/port_cpu.hpp.
#define READY_RESIDENT_DISPLAY_MODULE 1
#include <atomic>
#include <memory>
#include "../DisplayLibrary.cpp"
#include "../../DirectVulkan/tests/port_cpu.hpp"
#include "../../../LinuxWine/vulkan/ReadyVkCommands.h"
#include "ReadyTelemetry.h"
#include "ReadyPresentLayers.h"
#include <fstream>

// This program is also the client driver and the presentation library it loads.
#define PUBLIC extern "C" __attribute__((visibility("default")))
PUBLIC int ready_scanout_port_v1(ReadyScanoutPort *port) { return TestPort::get(port); }
// Its header declares it for C++.
PUBLIC unsigned clientStates(ready_display_state *, unsigned, int) __asm__("_ready_linux_gpu_display_states_v1");
PUBLIC unsigned clientStates(ready_display_state *, unsigned, int) { return 0; }
PUBLIC void ready_display_library_link(int) {}
// The resident module accepts an NVIDIA or AMD card only.
static void *driver;
static PFN_vkGetInstanceProcAddr resolver;
static PFN_vkGetPhysicalDeviceProperties realProperties;
static PFN_vkGetPhysicalDeviceProperties2 realProperties2;
static PFN_vkCreateInstance realInstance;
static std::string engines; // of the instances, as the driver hears them
static VKAPI_ATTR VkResult VKAPI_CALL instanceFor(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator, VkInstance *out)
{
    const auto *app = info->pApplicationInfo;
    engines += std::string(app && app->pEngineName ? app->pEngineName : "-") + "|";
    return realInstance(info, allocator, out);
}
static VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice device, VkPhysicalDeviceProperties *out)
{
    realProperties(device, out);
    out->vendorID = 0x10de;
}
static VKAPI_ATTR void VKAPI_CALL properties2(VkPhysicalDevice device, VkPhysicalDeviceProperties2 *out)
{
    realProperties2(device, out);
    out->properties.vendorID = 0x10de;
    out->properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    for (auto *next = static_cast<VkBaseOutStructure *>(out->pNext); next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES)
            reinterpret_cast<VkPhysicalDeviceDriverProperties *>(next)->driverID = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL resolve(VkInstance instance, const char *name)
{
    if (!std::strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion")) return reinterpret_cast<PFN_vkVoidFunction>(dlsym(driver, name));
    const auto found = resolver(instance, name);
    if (found && !std::strcmp(name, "vkGetPhysicalDeviceProperties")) {
        realProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(found);
        return reinterpret_cast<PFN_vkVoidFunction>(properties);
    }
    if (found && !std::strncmp(name, "vkGetPhysicalDeviceProperties2", 30)) {
        realProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(found);
        return reinterpret_cast<PFN_vkVoidFunction>(properties2);
    }
    if (found && !std::strcmp(name, "vkCreateInstance")) {
        realInstance = reinterpret_cast<PFN_vkCreateInstance>(found);
        return reinterpret_cast<PFN_vkVoidFunction>(instanceFor);
    }
    return found;
}
PUBLIC VkResult ready_direct_vulkan_acquire_backend_v1(ReadyDirectVulkanBackendV1 *out)
{
    driver = dlopen(std::getenv("READY_TEST_ICD"), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!driver) return VK_ERROR_INITIALIZATION_FAILED;
    resolver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(driver, "vk_icdGetInstanceProcAddr"));
    out->vendor_id = 0x10de;
    out->device_id = 0xc0de;
    out->icd_resolver = resolve;
    out->release = [](void *) {};
    return VK_SUCCESS;
}

namespace {
constexpr uint32_t W = 640, H = 360;

void *control;
ReadyResidentDisplaySend sendLine;
std::vector<std::string> events;
void received(void *, const char *line)
{
    events.emplace_back(line);
    if (events.back() == "READY_DISPLAY_LIBRARY visible") sendLine(control, "quit");
}

// What the title host runs, up to the moment when Ready lets the title start.
std::string hosted(const char *program)
{
    events.clear();
    const ReadyResidentDisplayClient client{nullptr, [](void *, void *value, ReadyResidentDisplaySend send) { control = value; sendLine = send; }, received};
    ensure(!ready_resident_display_embed_v2(program, "/model", &client), "resident module");
    std::string all;
    for (const auto &e : events) all += e.substr(e.find(' ') + 1) + "|";
    return all;
}

// The Qt thread of a session: all that uses the queue runs here, in order.
class Owner {
    std::mutex lock;
    std::condition_variable changed;
    std::list<std::pair<std::function<int32_t()>, std::pair<int32_t, bool> *>> jobs;
    bool stop = false;
    std::thread thread{[this] {
        std::unique_lock guard(lock);
        for (;;) {
            changed.wait(guard, [this] { return stop || !jobs.empty(); });
            if (jobs.empty()) return;
            auto job = std::move(jobs.front());
            jobs.pop_front();
            guard.unlock();
            const auto began = now();
            const int32_t result = job.first();
            longest = std::max(longest, now() - began);
            guard.lock();
            *job.second = {result, true};
            changed.notify_all();
        }
    }};
public:
    uint64_t longest = 0;
    ~Owner() { { std::lock_guard guard(lock); stop = true; changed.notify_all(); } thread.join(); }
    int32_t operator()(std::function<int32_t()> work)
    {
        if (std::this_thread::get_id() == thread.get_id()) return work();
        std::unique_lock guard(lock);
        std::pair<int32_t, bool> done{0, false};
        jobs.emplace_back(std::move(work), &done);
        changed.notify_all();
        changed.wait(guard, [&] { return done.second; });
        return done.first;
    }
};

uint8_t guest[8192];
int copyIn(uint64_t at, void *to, size_t n) { if (at > sizeof(guest) || n > sizeof(guest) - at) return -14; std::memcpy(to, guest + at, n); return 0; }
int copyOut(uint64_t at, const void *from, size_t n) { if (at > sizeof(guest) || n > sizeof(guest) - at) return -14; std::memcpy(guest + at, from, n); return 0; }
template<class T> T read(uint64_t at) { T v; ensure(!copyIn(at, &v, sizeof(v)), "guest read"); return v; }
template<class T> void put(uint64_t at, const T &v) { ensure(!copyOut(at, &v, sizeof(v)), "guest write"); }

void title(const std::string &folder, Panel &monitor, TestPort &port)
{
    const std::string telemetry = folder + "/linux-telemetry.bin", layers = folder + "/linux-layers.bin";
    ensure(ready_telemetry_create(telemetry.c_str()), "telemetry");
    Runtime runtime;
    runtime.monitorOnly = true;
    runtime.open();
    Owner owner;
    Output output(runtime, {});
    output.startPort();
    ensure(output.extent.width == W && output.refreshMilliHz == 120000 && !output.kmsMode && !output.surface, "facts of the monitor");
    ReadyLinuxTransfer gpu{output.device, output.resolve, output.render, output.family, {}};
    INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &gpu.memory);
    std::vector<VkImage> images; // of the newest swapchain
    const auto scanout = output.portScanout();
    uint64_t submitted = 0;
    ReadyLinuxVulkan table(runtime.binding.instance, runtime.binding.get_instance_proc_addr, runtime.binding.physical_device, gpu,
        [&](ReadyLinuxVulkan::QueueWork work) { return owner(std::move(work)); },
        [&](VkImage image, VkFormat, VkExtent2D size) { return image ? output.presentPort(image, size) : VK_SUCCESS; },
        nullptr, nullptr, {}, nullptr, nullptr,
        [&](const VkSwapchainCreateInfoKHR &info, std::vector<VkImage> &frames, ReadyLinuxVulkan::ScanoutAccess &access) {
            auto lease = scanout(info, frames, access);
            images = frames;
            return lease;
        }, true, true);
    const ReadyLinuxMemory memory{copyIn, copyOut, nullptr};
    const auto call = [&](uint32_t op, std::initializer_list<uint64_t> args) {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op, 0, 0, 0, 0, {}};
        std::memset(request.args, 0, sizeof(request.args));
        std::copy(args.begin(), args.end(), request.args);
        return table.dispatch(request, memory);
    };
    put(256, VkInstanceCreateInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO});
    good(VkResult(call(RVK_CreateInstance, {256, 0, 64})), "guest instance");
    const auto instance = read<uint64_t>(64);
    put(80, uint32_t(1));
    good(VkResult(call(RVK_EnumeratePhysicalDevices, {instance, 80, 88})), "guest adapter");
    const auto physical = read<uint64_t>(88);
    const float priority = 1;
    put(700, priority);
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, reinterpret_cast<const float *>(700)};
    put(512, q);
    VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    d.queueCreateInfoCount = 1;
    d.pQueueCreateInfos = reinterpret_cast<const VkDeviceQueueCreateInfo *>(512);
    put(256, d);
    good(VkResult(call(RVK_CreateDevice, {physical, 256, 0, 96})), "guest device");
    const auto device = read<uint64_t>(96);
    good(VkResult(call(RVK_GetDeviceQueue, {device, 0, 0, 128})), "guest queue");
    const auto queue = read<uint64_t>(128);
    put(512, VkHeadlessSurfaceCreateInfoEXT{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT});
    good(VkResult(call(RVK_CreateHeadlessSurfaceEXT, {instance, 512, 0, 144})), "guest surface");
    const auto surface = read<uint64_t>(144);
    put(200, uint32_t(8));
    good(VkResult(call(RVK_GetPhysicalDeviceSurfaceFormatsKHR, {physical, surface, 200, 1024})), "formats");
    ensure(read<uint32_t>(200) == 2 && read<VkSurfaceFormatKHR>(1024).format == VK_FORMAT_B8G8R8A8_UNORM &&
           read<VkSurfaceFormatKHR>(1032).format == VK_FORMAT_B8G8R8A8_SRGB, "only what the plane reads");
    good(VkResult(call(RVK_GetPhysicalDeviceSurfaceCapabilitiesKHR, {physical, surface, 1024})), "capabilities");
    ensure(read<VkSurfaceCapabilitiesKHR>(1024).maxImageCount == 4, "four images");
    put(512, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO});
    good(VkResult(call(RVK_CreateFence, {device, 512, 0, 160})), "guest fence");
    const auto fence = read<uint64_t>(160);

    // The guest's drawing, as its submissions do it: on the owner's thread and queue.
    const auto proc = [&](const char *name) { return output.resolve(output.device, name); };
#define N(name) reinterpret_cast<PFN_##name>(proc(#name))
    VkCommandPool pool;
    const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, output.family};
    good(N(vkCreateCommandPool)(output.device, &poolInfo, nullptr, &pool), "pool");
    struct Draw { VkCommandBuffer cmd; VkFence fence; } draws[8];
    for (auto &x : draws) {
        const VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        const VkFenceCreateInfo f{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        good(N(vkAllocateCommandBuffers)(output.device, &a, &x.cmd), "commands");
        good(N(vkCreateFence)(output.device, &f, nullptr, &x.fence), "fence");
    }
    const auto draw = [&](VkImage image, float red) {
        return owner([&, image, red]() -> int32_t {
            auto &x = draws[submitted++ % 8];
            good(N(vkWaitForFences)(output.device, 1, &x.fence, VK_TRUE, UINT64_MAX), "former drawing");
            good(N(vkResetFences)(output.device, 1, &x.fence), "reset");
            const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            good(N(vkBeginCommandBuffer)(x.cmd, &begin), "begin");
            VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            N(vkCmdPipelineBarrier)(x.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
            const VkClearColorValue color{{red, 0.5f, 0.25f, 1}};
            N(vkCmdClearColorImage)(x.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &move.subresourceRange);
            move.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            move.dstAccessMask = 0;
            move.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            move.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            N(vkCmdPipelineBarrier)(x.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
            good(N(vkEndCommandBuffer)(x.cmd), "end");
            const VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &x.cmd, 0, nullptr};
            return N(vkQueueSubmit)(output.render, 1, &s, x.fence);
        });
    };

    uint64_t presented = 0;
    const auto swapchain = [&](VkExtent2D size, VkPresentModeKHR mode, uint64_t old) {
        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = reinterpret_cast<VkSurfaceKHR>(surface);
        ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        ci.minImageCount = 3;
        ci.imageExtent = size;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        ci.presentMode = mode;
        ci.oldSwapchain = reinterpret_cast<VkSwapchainKHR>(old);
        put(512, ci);
        good(VkResult(call(RVK_CreateSwapchainKHR, {device, 512, 0, 152})), "guest swapchain");
        return read<uint64_t>(152);
    };
    const auto play = [&](uint64_t chain, unsigned frames, float last) {
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.swapchainCount = 1;
        info.pSwapchains = reinterpret_cast<VkSwapchainKHR *>(176);
        info.pImageIndices = reinterpret_cast<uint32_t *>(168);
        put(176, chain);
        put(600, info);
        for (unsigned i = 0; i < frames; ++i) {
            good(VkResult(call(RVK_AcquireNextImageKHR, {device, chain, UINT64_MAX, 0, fence, 168})), "guest acquire");
            put(184, fence);
            good(VkResult(call(RVK_WaitForFences, {device, 1, 184, 1, UINT64_MAX})), "guest wait");
            good(VkResult(call(RVK_ResetFences, {device, 1, 184})), "guest reset");
            good(VkResult(draw(images[read<uint32_t>(168)], i + 1 == frames ? last : float(i % 200) / 255)), "draw");
            good(VkResult(call(RVK_QueuePresentKHR, {queue, 600})), "guest present");
            ++presented;
        }
        pause(60);
    };
    const auto pixel = [&](uint32_t x, uint32_t y) { const auto p = monitor.photo(); const auto *c = p.data() + (size_t(y) * W + x) * 4; return std::array<int, 3>{c[2], c[1], c[0]}; };

    owner([&]() -> int32_t { return output.startCounters(telemetry.c_str(), layers.c_str(), false); });
    auto chain = swapchain({W, H}, VK_PRESENT_MODE_FIFO_KHR, 0);
    ensure(std::count(port.images.begin(), port.images.end(), images[0]) && images.size() == 6, "direct images");
    auto from = monitor.shown();
    owner.longest = 0;
    play(chain, 240, 1);
    std::map<uint64_t, unsigned> gap;
    for (size_t i = from + 1, end = monitor.shown(); i < end; ++i) ++gap[monitor.flips[i] - monitor.flips[i - 1]];
    std::printf("LINUX fifo flips=%zu gap1=%u longest_owner_call_us=%.0f\n", monitor.shown() - from, gap[1], double(owner.longest) / 1000);
    ensure(monitor.shown() - from == 240 && gap[1] >= 234 && pixel(5, 5) == std::array<int, 3>{255, 128, 64}, "FIFO");

    // Another size next to the old swapchain, with Ready's layers on top.
    std::vector<uint32_t> packet{uint32_t(READY_PRESENT_LAYERS_MAGIC), 1, W, H, 1, 1, 8, 16, 40, 24};
    packet.insert(packet.end(), 40 * 24, 0xff112233);
    std::ofstream(layers + ".new", std::ios::binary).write(reinterpret_cast<const char *>(packet.data()), std::streamsize(packet.size() * 4));
    std::filesystem::rename(layers + ".new", layers);
    const auto small = swapchain({240, 180}, VK_PRESENT_MODE_FIFO_KHR, chain);
    good(VkResult(call(RVK_DestroySwapchainKHR, {device, chain})), "destroy the old one");
    play(small, 60, 0);
    ensure(pixel(20, 100) == std::array<int, 3>{0, 0, 0} && pixel(W / 2, H / 2) == std::array<int, 3>{0, 128, 64} &&
           pixel(20, 20) == std::array<int, 3>{0x11, 0x22, 0x33}, "scaled, with borders and layers");
    chain = swapchain({W, H}, VK_PRESENT_MODE_IMMEDIATE_KHR, small);
    good(VkResult(call(RVK_DestroySwapchainKHR, {device, small})), "destroy the small one");
    from = monitor.shown();
    play(chain, 400, 1);
    std::printf("LINUX immediate presents=400 flips=%zu\n", monitor.shown() - from);
    ensure(monitor.shown() - from < 400 && pixel(300, 5) == std::array<int, 3>{255, 128, 64}, "the newest picture");

    auto *reader = ready_telemetry_reader_open(telemetry.c_str());
    ReadyTelemetryStreamInfo info;
    ensure(reader && ready_telemetry_read_stream_info(reader, &info) && info.transport == READY_STREAM_DISPLAY && info.source_width == W &&
           info.output_width == W && info.output_height == H && info.refresh_hz == 120, "stream facts");
    std::printf("LINUX presents=%llu counted=%llu flips=%llu\n", (unsigned long long)presented, (unsigned long long)ready_telemetry_frame_count(reader),
                (unsigned long long)ready_telemetry_stream_count(reader));
    ensure(ready_telemetry_frame_count(reader) == presented && ready_telemetry_stream_count(reader) >= 300 &&
           ready_telemetry_stream_count(reader) < presented, "counters");
    ready_telemetry_reader_close(reader);

    good(VkResult(call(RVK_DestroySwapchainKHR, {device, chain})), "destroy swapchain");
    good(VkResult(call(RVK_DestroyFence, {device, fence})), "destroy fence");
    good(VkResult(call(RVK_DestroySurfaceKHR, {instance, surface})), "destroy surface");
    good(VkResult(call(RVK_DestroyDevice, {device})), "destroy device");
    good(N(vkDeviceWaitIdle)(output.device), "idle");
    N(vkDestroyCommandPool)(output.device, pool, nullptr);
    for (auto &x : draws) N(vkDestroyFence)(output.device, x.fence, nullptr);
    owner([&]() -> int32_t { output.closeStream(); return 0; });
}

int64_t copyText(uint64_t at, char *to, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (copyIn(at + i, to + i, 1)) return -14;
        if (!to[i]) return int64_t(i);
    }
    return -36;
}

// The Linux guest can dispatch independent Vulkan calls from several
// threads while the Qt owner has one notification pending. Each caller
// must see its own return value, including calls made inside another job.
class QueueProbe final : public ReadyLinuxQueueOwner {
public:
    using ReadyLinuxQueueOwner::closeQueue;
    using ReadyLinuxQueueOwner::onOwner;
};

static void checkHandoff(QueueProbe &queue)
{
    std::array<std::thread, 6> clients;
    std::atomic<bool> valid{true};
    int calls = 0;
    for (unsigned k = 0; k < clients.size(); ++k) {
        clients[k] = std::thread([&, k] {
            for (int i = 0; i < 128; ++i) {
                const int id = int(128 * k) + i;
                int32_t result = queue.onOwner([&, id] {
                    if (QThread::currentThread() != queue.thread()) valid = false;
                    ++calls;
                    return queue.onOwner([id] { return id; });
                });
                if (result != id) valid = false;
            }
        });
    }
    for (auto &client : clients) client.join();
    ensure(valid && calls == int(clients.size()) * 128, "concurrent owner handoff");
    ensure(queue.onOwner([]() -> int32_t { throw std::runtime_error("test"); }) == VK_ERROR_DEVICE_LOST,
           "failed request completes");
    queue.closeQueue();
    ensure(queue.onOwner([] { return 7; }) == VK_ERROR_DEVICE_LOST, "closed owner refuses new work");
}

// A process of a title that closes its device and opens another, for another engine: the
// module's own renderer on its own thread, and only the guest's calls.
void devices(Panel &monitor, TestPort &port)
{
    ReadyLinuxFamilyState state{};
    state.stop = 0;
    int events[2];
    ensure(!socketpair(AF_UNIX, SOCK_DGRAM, 0, events), "events");
    ReadyLinuxFamily family{};
    family.contents = "/none";
    family.generation = "devices";
    family.state = &state;
    family.events = events[0];
    family.monitor = 1;
    linuxFamily = &family;
    engines.clear();
    std::atomic<ReadyLinuxRenderer *> active{nullptr};
    QCoreApplication *app = nullptr;
    QueueProbe *probe = nullptr;
    std::thread owner([&] {
        int count = 1;
        char name[] = "renderer", *arguments[] = {name, nullptr};
        ReadyLinuxFamilyApp loop(count, arguments);
        QueueProbe test;
        probe = &test;
        ReadyLinuxRenderer renderer(RTLD_SELF);
        app = &loop;
        active = &renderer;
        loop.exec();
    });
    while (!active) pause(1);
    checkHandoff(*probe);
    const ReadyLinuxMemory memory{copyIn, copyOut, copyText};
    const auto call = [&](uint32_t op, std::initializer_list<uint64_t> args) {
        ReadyLinuxMessage request{sizeof(request), READY_LINUX_VULKAN, -1, op, 0, 0, 0, 0, {}};
        std::memset(request.args, 0, sizeof(request.args));
        std::copy(args.begin(), args.end(), request.args);
        return VkResult(active.load()->dispatch(request, memory));
    };
    const auto make = [&](uint32_t op, uint64_t device, const auto &info, const char *what) {
        put(512, info);
        good(call(op, {device, 512, 0, 64}), what);
        return read<uint64_t>(64);
    };
    const auto at = [](uint64_t address) { return reinterpret_cast<void *>(address); };
    struct Instance { uint64_t id, physical; };
    const auto instance = [&](const char (&engine)[4]) {
        put(700, engine);
        put(600, VkApplicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, nullptr, 0, static_cast<const char *>(at(700)), 0, VK_API_VERSION_1_3});
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = static_cast<const VkApplicationInfo *>(at(600));
        put(512, info);
        good(call(RVK_CreateInstance, {512, 0, 64}), "instance");
        const auto id = read<uint64_t>(64);
        put(80, uint32_t(1));
        good(call(RVK_EnumeratePhysicalDevices, {id, 80, 88}), "adapter");
        return Instance{id, read<uint64_t>(88)};
    };
    // One device's life, with a picture of one color.
    const auto play = [&](const Instance &guest, std::array<int, 3> color) {
        put(700, 1.f);
        put(600, VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, static_cast<const float *>(at(700))});
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = static_cast<const VkDeviceQueueCreateInfo *>(at(600));
        const auto device = make(RVK_CreateDevice, guest.physical, info, "device");
        good(call(RVK_GetDeviceQueue, {device, 0, 0, 64}), "queue");
        const auto queue = read<uint64_t>(64);
        const auto surface = make(RVK_CreateHeadlessSurfaceEXT, guest.id, VkHeadlessSurfaceCreateInfoEXT{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT}, "surface");
        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = reinterpret_cast<VkSurfaceKHR>(surface);
        ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        ci.minImageCount = 3;
        ci.imageExtent = {W, H};
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        const auto chain = make(RVK_CreateSwapchainKHR, device, ci, "swapchain");
        put(80, uint32_t(8));
        good(call(RVK_GetSwapchainImagesKHR, {device, chain, 80, 1024}), "images");
        const auto fence = make(RVK_CreateFence, device, VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, "fence");
        const auto pool = make(RVK_CreateCommandPool, device, VkCommandPoolCreateInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0}, "pool");
        put(512, VkCommandBufferAllocateInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, reinterpret_cast<VkCommandPool>(pool),
            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1});
        good(call(RVK_AllocateCommandBuffers, {device, 512, 96}), "commands");
        const auto cmd = read<uint64_t>(96);
        put(104, fence);
        const auto finished = [&] {
            good(call(RVK_WaitForFences, {device, 1, 104, 1, UINT64_MAX}), "wait");
            good(call(RVK_ResetFences, {device, 1, 104}), "reset");
        };
        const auto from = monitor.shown();
        for (unsigned i = 0; i < 30; ++i) {
            good(call(RVK_AcquireNextImageKHR, {device, chain, UINT64_MAX, 0, fence, 112}), "acquire");
            finished();
            const auto image = read<uint64_t>(1024 + 8 * read<uint32_t>(112));
            put(512, VkCommandBufferBeginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
            good(call(RVK_BeginCommandBuffer, {cmd, 512}), "begin");
            VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, reinterpret_cast<VkImage>(image),
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            put(512, move);
            good(call(RVK_CmdPipelineBarrier, {cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, 512}), "to clear");
            put(600, VkClearColorValue{{float(color[0]) / 255, float(color[1]) / 255, float(color[2]) / 255, 1}});
            put(640, move.subresourceRange);
            good(call(RVK_CmdClearColorImage, {cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 600, 1, 640}), "clear");
            move.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            move.dstAccessMask = 0;
            move.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            move.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            put(512, move);
            good(call(RVK_CmdPipelineBarrier, {cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0, 1, 512}), "to present");
            good(call(RVK_EndCommandBuffer, {cmd}), "end");
            put(512, VkSubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, static_cast<const VkCommandBuffer *>(at(96)), 0, nullptr});
            good(call(RVK_QueueSubmit, {queue, 1, 512, fence}), "submit");
            put(120, chain);
            VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            present.swapchainCount = 1;
            present.pSwapchains = static_cast<const VkSwapchainKHR *>(at(120));
            present.pImageIndices = static_cast<const uint32_t *>(at(112));
            put(600, present);
            good(call(RVK_QueuePresentKHR, {queue, 600}), "present");
            finished();
        }
        pause(60);
        const auto photo = monitor.photo();
        ensure(monitor.shown() - from == 30 && std::array<int, 3>{photo[2], photo[1], photo[0]} == color, "the picture of this device");
        // The game's end of a device leaves the swapchain to it, as after a crash of its renderer.
        good(call(RVK_DestroyDevice, {device}), "destroy device");
        good(call(RVK_DestroySurfaceKHR, {guest.id, surface}), "destroy surface");
    };
    const auto adds = port.adds, closes = port.closes;
    const auto one = instance("one"), two = instance("two");
    ensure(one.physical != two.physical && engines.empty(), "no driver before the first question");
    play(one, {255, 0, 0});
    play(one, {0, 255, 0});
    play(two, {0, 0, 255});
    ensure(engines == "one|two|", "the driver hears the title's names");
    std::printf("LINUX devices=3 engines=%s images=%u ports=%u\n", engines.c_str(), port.adds - adds, port.closes - closes);
    ensure(port.closes - closes == 2, "the last device stays open");
    QMetaObject::invokeMethod(app, [&] { app->quit(); }, Qt::QueuedConnection);
    owner.join();
    ensure(port.closes - closes == 3, "all closed at the end");
    char line[256];
    std::string all;
    for (ssize_t n; (n = recv(events[1], line, sizeof(line), MSG_DONTWAIT)) > 0;) all += std::string(line, size_t(n)) + "|";
    ensure(all == "linux-first-frame devices|", "one first frame");
    close(events[0]);
    close(events[1]);
}
}

int main(int argc, char **argv)
try {
    ensure(argc == 2, "usage: linux-port FOLDER");
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setenv("READY_SHARED_OWNER", "/owner", 1);
    char self[PATH_MAX];
    ensure(realpath(argv[0], self), "own path");
    setenv("READY_DISPLAY_LIBRARY_BACKEND", self, 1);
    setenv("READY_DISPLAY_LIBRARY_PRESENT", self, 1);
    Panel monitor(W, H, 120000);
    RKScanout *broker = brokerFor(monitor);
    {
        TestPort port(broker); // no monitor: the title starts all the same, after a while
        const auto began = now();
        const auto lines = hosted(argv[0]);
        std::printf("HOST none=%s after_ms=%.0f\n", lines.c_str(), double(now() - began) / 1e6);
        ensure(lines == "linux-mode 1920 1080 60000|visible|", "events without a monitor");
    }
    rk_scanout_output(broker, &monitor.output, 120000);
    {
        TestPort port(broker);
        const auto lines = hosted(argv[0]);
        std::printf("HOST monitor=%s\n", lines.c_str());
        ensure(lines == "linux-mode 640 360 120000|visible|", "events with a monitor");
    }
    Lease library(broker, RK_SCANOUT_LIBRARY);
    library.fill(0xff0000ff);
    {
        TestPort port(broker);
        title(argv[1], monitor, port);
        ensure(port.adds == 6 && port.closes == 1, "port images");
        devices(monitor, port);
    }
    pause(40);
    ensure(monitor.photo()[0] == 0xff, "the library has the monitor back");
    library.leave();
    ensure(!monitor.torn, "torn");
    rk_scanout_output(broker, nullptr, 0);
    rk_scanout_destroy(broker);
    std::puts("LINUX ok");
    return 0;
} catch (const std::exception &error) {
    std::fflush(stdout);
    std::fprintf(stderr, "LINUX_PORT error=%s\n", error.what());
    _exit(1);
}
