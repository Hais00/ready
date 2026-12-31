// SPDX-License-Identifier: GPL-3.0-only
// Part of DisplayLibrary.cpp, after Output and ReadyLinuxSession. See ReadyLinuxFamily.h.
#include "ReadyLinuxFamily.h"
#include <objc/objc.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/socket.h>

extern "C" void *objc_autoreleasePoolPush(void);
extern "C" void objc_autoreleasePoolPop(void *);

namespace {
const ReadyLinuxFamily *linuxFamily;

void tellReady(const QByteArray &line)
{
    (void)!send(linuxFamily->events, line.constData(), size_t(line.size()), 0);
}

// No Cocoa loop runs here, so nobody else drains what Metal autoreleases.
class ReadyLinuxFamilyApp final : public QCoreApplication {
public:
    using QCoreApplication::QCoreApplication;
    bool notify(QObject *receiver, QEvent *event) override
    {
        void *pool = objc_autoreleasePoolPush();
        const bool done = QCoreApplication::notify(receiver, event);
        objc_autoreleasePoolPop(pool);
        return done;
    }
};

// The driver of one process from its first Vulkan call, and the device and the picture of
// the device that the guest has. The last ones are not torn down: the process ends with
// the guest's exit, and the owner of the card takes back what it had, as after a crash.
class ReadyLinuxRenderer final : public ReadyLinuxQueueOwner {
    Runtime runtime;
    std::unique_ptr<ReadyLinuxFeatures> features; // of the instance, before a device
    std::unique_ptr<Output> output;               // the guest's device, also after it closed it
    std::optional<ReadyLinuxVulkan::Application> named;
    std::unique_ptr<ReadyLinuxVulkan> vulkan;
    QTimer tick;
    void *layer = nullptr;
    uint32_t context = 0, change = 0;
    ReadyLinuxFamilyState wanted = *linuxFamily->state; // `change` 0: the first tick reads it again
    bool counted = false;
    unsigned presented = 0;
    const bool wantCopy = ready_linux_default_on("READY_LINUX_COPY_QUEUE");
    const bool wantLibraries = ready_linux_default_on("READY_LINUX_PIPELINE_LIBRARIES");
    const bool frameTrace = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE") == 1;
    std::chrono::steady_clock::time_point first{};
    const ReadyResidentDisplayClient silent{this, nullptr, [](void *, const char *) {}};

    static bool stopped() { return __atomic_load_n(&linuxFamily->state->stop, __ATOMIC_RELAXED) != 0; }

    void follow()
    {
        const auto *state = linuxFamily->state;
        const uint32_t now = __atomic_load_n(&state->change, __ATOMIC_ACQUIRE);
        if (now != change && !(now & 1)) {
            ReadyLinuxFamilyState seen;
            std::memcpy(&seen, state, sizeof(seen));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&state->change, __ATOMIC_RELAXED) != now) return; // the next tick sees all of it
            if (layer && (seen.width != wanted.width || seen.height != wanted.height))
                linuxFamily->resize(layer, seen.width, seen.height);
            if (layer && (seen.rate != wanted.rate || seen.chroma != wanted.chroma))
                if (output) (void)output->bindStream(linuxFamily->generation, nullptr, seen.rate, seen.chroma);
            wanted = seen;
            change = now;
        }
        if (!wanted.counted || counted || !presented || !output) return; // once this process is the one that is seen
        counted = true;
        wanted.counters[sizeof(wanted.counters) - 1] = wanted.layers[sizeof(wanted.layers) - 1] = 0;
        const int status = output->startCounters(wanted.counters, wanted.layers, wanted.sensors);
        std::fprintf(stderr, "READY_TITLE_HOST counters=%d\n", status);
    }

    VkResult show(VkImage image, VkFormat format, VkExtent2D size)
    {
        if (image && stopped()) return VK_ERROR_SURFACE_LOST_KHR;
        VkResult status = VK_SUCCESS;
        try {
            if (image) output->markTitleQueue();
            if (output->port) status = image ? output->presentPort(image, size) : VK_SUCCESS;
            else if (output->mac) {
                if (image) status = output->accepted(output->mac->show(image, format, size, ReadyLinuxVulkan::presentMode()), image, size);
            }
            else if (image) status = output->accepted(output->offer(image, format, size), image, size);
            else if (output->streamContext) status = output->offer(image, format, size);
        } catch (const VulkanFailure &error) { status = error.code; }
        if (status || !image) return status;
        const auto now = std::chrono::steady_clock::now();
        if (!presented++) {
            first = now;
            if (context) tellReady("context " + QByteArray::number(context));
            tellReady(QByteArray("linux-first-frame ") + linuxFamily->generation);
        }
        if (frameTrace) {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - first).count();
            // Only this. show() runs inside the decoder's dispatch, which holds the lock that its statistics take.
            std::fprintf(stderr, "READY_LINUX_FRAME owner=%d renderer=%d frame=%u elapsed_us=%lld\n",
                         getpid(), getpid(), presented, (long long)us);
        }
        return VK_SUCCESS;
    }

    void openOutput(const ReadyLinuxVulkan::Application &guest)
    {
        auto next = std::make_unique<Output>(runtime, QString());
        next->client = &silent;
        next->linuxFeatures = std::make_unique<ReadyLinuxFeatures>();
        next->linuxFeatures->heaps = true;
        next->linuxFeatures->libraries = wantLibraries;
        next->wantCopy = wantCopy;
        if (!linuxFamily->apple) next->uploadGuest = &guest; // the Mac has one memory for both
        if (linuxFamily->monitor) next->startPort();
        else {
            next->start(true);
            if (!layer) layer = linuxFamily->layer(linuxFamily->owner, wanted.width, wanted.height, &context);
            if (!layer) throw std::runtime_error("layer for the Mac");
            if (linuxFamily->apple) {
                unsigned width = 0, height = 0, hz = 0;
                (void)std::sscanf(qgetenv("READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE").constData(), "%ux%u@%u", &width, &height, &hz);
                next->refreshMilliHz = hz * 1000;
                auto *shown = next.get();
                next->mac = std::make_unique<ReadyLinuxMacPicture>(runtime.binding, next->device, next->resolve, next->render,
                    next->family, layer, [shown](uint64_t presented, uint64_t flip) {
                        std::lock_guard guard(shown->flipLock);
                        if (shown->titleCounters) shown->runtime.statsApi->flipped(shown->titleCounters, presented, flip);
                    });
            } else if (next->bindStream(linuxFamily->generation, layer, wanted.rate, wanted.chroma))
                throw std::runtime_error("picture for the Mac");
        }
        if (!next->linuxFeatures) throw std::runtime_error("graphics profile for Wine");
        next->uploadGuest = nullptr;
        output = std::move(next);
    }

    void name(const ReadyLinuxVulkan::Application &guest)
    {
        named.reset();
        const auto text = [](const std::string &value) { return value.empty() ? nullptr : value.c_str(); };
        const VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, text(guest.name), guest.version,
            text(guest.engine), guest.engineVersion, guest.api};
        runtime.openInstance(&application);
        const auto physical = runtime.binding.physical_device;
        VkPhysicalDeviceProperties card{};
        INST(vkGetPhysicalDeviceProperties)(physical, &card);
        if (card.apiVersion < VK_API_VERSION_1_3) throw std::runtime_error("graphics profile for Wine");
        VkDeviceCreateInfo none{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        features = std::make_unique<ReadyLinuxFeatures>();
        features->heaps = true;
        features->libraries = wantLibraries;
        check(features->prepare(physical, INST(vkEnumerateDeviceExtensionProperties), INST(vkGetPhysicalDeviceFeatures2), none),
              "Linux Vulkan capabilities");
        named = guest;
    }

    // Where the device will have its queues: Output::start() takes the same ones.
    ReadyLinuxTransfer places() const
    {
        uint32_t count = 0;
        const auto query = INST(vkGetPhysicalDeviceQueueFamilyProperties);
        query(runtime.binding.physical_device, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        query(runtime.binding.physical_device, &count, families.data());
        const auto needed = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        for (uint32_t i = 0; i < count; ++i) {
            if ((families[i].queueFlags & needed) != needed || !families[i].queueCount) continue;
            ReadyLinuxTransfer gpu{VK_NULL_HANDLE, nullptr, VK_NULL_HANDLE, i, {}};
            if (wantCopy) gpu.copyFamily = ReadyLinuxTransfer::copyOnly(families.data(), count);
            return gpu;
        }
        throw std::runtime_error("Vulkan graphics/present queue");
    }

    // The guest's device is new each time, on an instance with the name that the guest gave its own.
    // One for all is not the same: NVIDIA's driver changes with the name, and writes to the last
    // descriptor heap of a device that the guest has closed. Then the card reports a fault.
    VkResult connectGuest(const ReadyLinuxVulkan::Application &guest, bool device, ReadyLinuxVulkan::Native &native)
    {
        try {
            if (output) {
                output.reset();
                counted = false;
            }
            if (!named || !(*named == guest)) name(guest);
            native.gpu = places();
            if (device) {
                openOutput(guest);
                native.gpu = {output->device, output->resolve, output->render, output->family, {}};
                native.gpu.resolve = ready_upload_linux_resolver(output->device, output->resolve);
                native.gpu.uploads = ready_upload_guest_api(output->device);
                native.gpu.copy = output->copy;
                native.gpu.copyFamily = output->copyFamily;
                if (output->mac) native.gpu.pictureRead = &output->mac->read;
                native.gpu.unified = linuxFamily->apple;
                if (output->selection) {
                    native.gpu.encoderRead = &output->encoderRead;
                    native.gpu.encoderFamily = output->computeFamily;
                }
            }
            INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &native.gpu.memory);
            ready_vulkan_hide_bar(&native.gpu.memory);
            native.features = device ? output->linuxFeatures.get() : features.get();
            native.instance = runtime.binding.instance;
            native.resolve = runtime.binding.get_instance_proc_addr;
            native.physical = runtime.binding.physical_device;
            std::fprintf(stderr, "READY_LINUX_RENDERER pid=%d %s engine=%.32s copies=%s\n", getpid(), device ? "device" : "instance",
                         guest.engine.c_str(), native.gpu.copyFamily == VK_QUEUE_FAMILY_IGNORED ? "same-queue" : "own-queue");
            return VK_SUCCESS;
        } catch (const VulkanFailure &error) {
            std::fprintf(stderr, "READY_LINUX_RENDERER pid=%d failed=%s status=%d\n", getpid(), error.what(), error.code);
            return error.code;
        } catch (const std::exception &error) {
            std::fprintf(stderr, "READY_LINUX_RENDERER pid=%d failed=%s\n", getpid(), error.what());
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

public:
    explicit ReadyLinuxRenderer(void *module)
    {
        runtime.monitorOnly = linuxFamily->monitor;
        if (linuxFamily->apple) runtime.acquireApple((QByteArray(linuxFamily->contents) + "/Frameworks/libvulkan_kosmickrisp.dylib").constData());
        else runtime.acquire();
        const auto guard = reinterpret_cast<ReadyLinuxGuard>(dlsym(module, "ready_linux_mapping_guard_v1"));
        const auto alias = ready_linux_default_on("READY_DISPLAY_LIBRARY_LINUX_ALIAS")
            ? reinterpret_cast<ReadyLinuxVulkan::Alias>(dlsym(module, "ready_linux_alias_v1")) : nullptr;
        // Another owner's monitor and the Mac stream can both show a frame before the refresh.
        const bool immediate = true;
        auto scanout = [this](const VkSwapchainCreateInfoKHR &info, std::vector<VkImage> &frames, ReadyLinuxVulkan::ScanoutAccess &access) {
            return output->portScanout()(info, frames, access);
        };
        vulkan = std::make_unique<ReadyLinuxVulkan>(VkInstance{}, nullptr, VkPhysicalDevice{}, ReadyLinuxTransfer{},
            [this](ReadyLinuxVulkan::QueueWork work) { return onOwner(std::move(work)); },
            [this](VkImage image, VkFormat format, VkExtent2D size) { return show(image, format, size); },
            nullptr, nullptr, [] { return stopped(); }, guard, alias,
            linuxFamily->monitor ? ReadyLinuxVulkan::Scanout(scanout) : ReadyLinuxVulkan::Scanout{}, immediate, linuxFamily->monitor);
        vulkan->opens([this](const ReadyLinuxVulkan::Application &guest, bool device, ReadyLinuxVulkan::Native &native) {
            return connectGuest(guest, device, native);
        });
        connect(&tick, &QTimer::timeout, this, [this] { follow(); });
        tick.start(100);
        std::fprintf(stderr, "READY_LINUX_RENDERER pid=%d parent=%d gpu=%s monitor=%d alias=%d\n", getpid(), getppid(),
                     linuxFamily->apple ? "apple" : "card", linuxFamily->monitor, alias != nullptr);
    }
    int32_t dispatch(ReadyLinuxMessage &message, const ReadyLinuxMemory &memory) { return vulkan->dispatch(message, memory); }
};

std::atomic<ReadyLinuxRenderer *> renderer;
std::atomic<bool> rendererFailed;

void *renderLinux(void *)
{
    pthread_setname_np("Ready Linux renderer");
    /* Every submit and present of the title's Vulkan passes this thread. */
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    static int count = 1;
    static char name[] = "ReadyEngine", *arguments[] = {name, nullptr};
    try {
        auto *app = new ReadyLinuxFamilyApp(count, arguments);
        renderer.store(new ReadyLinuxRenderer(ReadyLinuxSession::load(QDir(QFile::decodeName(linuxFamily->contents)))));
        app->exec();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_LINUX_RENDERER pid=%d failed=%s\n", getpid(), error.what());
        rendererFailed.store(true);
    }
    return nullptr;
}

}

extern "C" __attribute__((visibility("default"))) int32_t ready_linux_family_vulkan_v1(
    const ReadyLinuxFamily *family, ReadyLinuxMessage *message, const ReadyLinuxMemory *memory)
{
    static std::atomic<bool> begun;
    if (!begun.exchange(true)) {
        linuxFamily = family;
        pthread_attr_t attributes;
        pthread_t thread;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, 8 << 20); // what a main thread has
        if (pthread_create(&thread, &attributes, renderLinux, nullptr)) rendererFailed.store(true);
        pthread_attr_destroy(&attributes);
    }
    ReadyLinuxRenderer *active;
    while (!(active = renderer.load())) {
        if (rendererFailed.load()) return VK_ERROR_INCOMPATIBLE_DRIVER;
        usleep(500); // only while the driver starts
    }
    return active->dispatch(*message, *memory);
}

extern "C" __attribute__((visibility("default"))) int ready_linux_family_mode_v1(const ReadyLinuxFamily *family)
{
    linuxFamily = family;
    ready_native_vulkan_environment();
    try {
        Runtime runtime;
        runtime.monitorOnly = true;
        runtime.open();
        ReadyPort *port = runtime.portApi->create(runtime.scanoutPort);
        if (!port) return 1;
        ReadyScanoutMode mode{};
        for (unsigned i = 0; i < 80 && runtime.portApi->mode(port, 0, &mode, nullptr); ++i) usleep(100000);
        // Without a monitor the title starts all the same. It is seen once there is one.
        tellReady("linux-mode " + QByteArray::number(mode.width ? mode.width : 1920) + " " +
                  QByteArray::number(mode.height ? mode.height : 1080) + " " +
                  QByteArray::number(mode.refresh_millihz ? mode.refresh_millihz : 60000));
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_LINUX_RENDERER mode failed=%s\n", error.what());
        return 1;
    }
}

namespace {
int launchHost = -1;

bool hostBytes(void *bytes, size_t count, bool out)
{
    for (auto *at = static_cast<char *>(bytes); count;) {
        const auto n = out ? send(launchHost, at, count, 0) : recv(launchHost, at, count, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += n;
        count -= size_t(n);
    }
    return true;
}

// Takes the place of the Linux module's own entry: the host runs the guest.
int orderGuest(const ReadyLinuxLaunch *call)
{
    const auto &paths = *call->session;
    const auto *steam = paths.steam;
    const char *const first[READY_LINUX_ORDER_PATHS] = {call->root, call->wine, call->home, call->title, paths.ipc, paths.vulkan,
        paths.cwd, paths.family, steam ? steam->client : nullptr, steam ? steam->dotnet : nullptr, steam ? steam->worker : nullptr};
    ReadyLinuxOrder order{0, call->argc, call->envc, paths.familyMode, 0, 0};
    QByteArray text;
    const auto add = [&text](const char *value) { text.append(value ? value : "").append('\0'); };
    for (unsigned i = 0; i < READY_LINUX_ORDER_PATHS; ++i) {
        if (!first[i]) order.absent |= 1u << i;
        add(first[i]);
    }
    for (unsigned i = 0; i < call->argc; ++i) add(call->argv[i]);
    for (unsigned i = 0; i < call->envc; ++i) add(call->envp[i]);
    order.bytes = uint32_t(text.size());
    int32_t status = -EIO;
    if (text.size() > READY_LINUX_ORDER_BYTES || !hostBytes(&order, sizeof(order), true) ||
        !hostBytes(text.data(), size_t(text.size()), true) || !hostBytes(&status, sizeof(status), false)) status = -EIO;
    text.fill(0); // a store's arguments
    return status;
}
}

extern "C" __attribute__((visibility("default"))) int ready_linux_family_title_v1(const ReadyLinuxFamily *family, int host)
{
    linuxFamily = family;
    launchHost = host;
    try {
        const QDir contents(QFile::decodeName(family->contents));
        ReadyLinuxSession::load(contents); // the host loads the same file after this check
        ReadyLinuxTitle::SteamLink link;
        if (family->steam) {
            link.payload = QByteArray(static_cast<const char *>(family->steam), qsizetype(family->steamBytes));
            link.health = family->pipes[0];
            link.lifetime = family->pipes[1];
        }
        ReadyLinuxTitle title(family->generation,
            QByteArray(static_cast<const char *>(family->request), qsizetype(family->requestBytes)), contents,
            family->steam ? &link : nullptr);
        const auto mode = ready_presentation_policy().mode;
        // VSync forced off for the game: by the mode chosen in the settings, else by its Ready switch.
        title.requestImmediate = mode ? mode == READY_MODE_IMMEDIATE : title.requestImmediate;
        title.directDisplay = family->monitor;
        title.perProcess = true;
        const auto runtime = contents.filePath("Resources/ReadySupport/LinuxWine");
        const auto root = QFile::encodeName(runtime + "/rootfs"), wine = QFile::encodeName(runtime + "/wine");
        ReadyLinuxLaunch call{};
        call.size = sizeof(call);
        call.root = root.constData();
        call.wine = wine.constData();
        call.context = family->state;
        return title.run(orderGuest, call, [](void *state) -> int {
            return int(__atomic_load_n(&static_cast<ReadyLinuxFamilyState *>(state)->stop, __ATOMIC_RELAXED));
        });
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_LINUX_TITLE error=%s\n", error.what());
        return -EIO;
    }
}
