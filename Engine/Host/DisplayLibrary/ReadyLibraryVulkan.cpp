// SPDX-License-Identifier: GPL-3.0-only
// The library on the external card. This process opens the card's own Vulkan
// driver and creates its own device. The kernel driver and the monitor's mode
// are in the process that started this one.
#include "ReadyLibraryRenderer.h"
#include "ReadyDirectVulkanHandoff.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyPagePort.h"
#include "ReadyScanoutPort.h"
#include "ReadyDisplayHDR.h"
#include "ReadyDisplayColor.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtGui/QVulkanInstance>
#include <QtQuick/QQuickGraphicsDevice>
#include <private/qbasicvulkanplatforminstance_p.h>
#include <private/qvulkaninstance_p.h>
#include <rhi/qrhi_platform.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <utility>
#include <vector>

namespace {

void check(VkResult result, const char *operation)
{
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " (VkResult " + std::to_string(result) + ")");
}

void *open(const std::string &path)
{
    void *image = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!image) throw std::runtime_error("load " + path.substr(path.rfind('/') + 1));
    return image; // for the life of the process, like every thread a driver starts
}

template<class Fn> Fn symbol(void *image, const char *name)
{
    const auto fn = reinterpret_cast<Fn>(dlsym(image, name));
    if (!fn) throw std::runtime_error(std::string("missing export ") + name);
    return fn;
}

// Qt asks its platform plugin for the Vulkan loader, and the offscreen one has
// none. Qt only needs the functions of an instance that exists already.
class PlatformVulkan final : public QBasicPlatformVulkanInstance {
    QVulkanInstance *const owner;
    const QString loader;
public:
    PlatformVulkan(QVulkanInstance *instance, const std::string &path) : owner(instance), loader(QString::fromStdString(path)) {}
    void createOrAdoptInstance() override
    {
        loadVulkanLibrary(loader);
        initInstance(owner, {});
    }
};

class ScanoutRenderer final : public ReadyLibraryRenderer {
    struct Frame {
        ReadyScanoutImage scanout{};
        std::unique_ptr<ReadyLibraryTarget> target;
        std::unique_ptr<ReadyDisplayHDR> conversion;
    };

    // The image of a game or of a page in this device, or the fact that it could not be had.
    struct Lent {
        uint32_t name = 0;
        ReadyScanoutImage scanout{};
        int status = 0;
    };

    // A web page's stream that the scene shows, with the images it has imported.
    struct Page {
        uint64_t stream = 0;
        std::vector<Lent> images;
        VkImage held = VK_NULL_HANDLE; // taken last, the browser does not draw into it
        bool sampled = false;
    };

    const std::function<void()> wake;
    ReadyDirectVulkanBackendV1 backend{};
    ReadyScanoutPort port{};
    ReadyPagePort paging{}; // empty with a backend that has none
    std::vector<Page> pages;
    ReadyScanoutDevice device{};
    uint32_t family = 0;
    QVulkanInstance vulkan;
    PFN_vkCmdPipelineBarrier pipelineBarrier = nullptr;
    ReadyScanoutMode mode{};
    using SelectHDR = int (*)(ReadyScanoutMode *, int);
    SelectHDR selectHDR = nullptr;
    ReadySelectDisplayColor selectColor = nullptr;
    ReadyDisplayColor negotiated{};
    bool hdr = false;
    bool dither = false;
    bool precise = false;
    bool computeAvailable = false;
    std::vector<Frame> frames;
    Frame *current = nullptr;
    QRhi *rhi = nullptr;
    QSize size;
    // Test only: the pixels of every frame, read from the image the monitor gets,
    // while the folder has a file named `capture`.
    const QString capture = qEnvironmentVariable("READY_LIBRARY_CAPTURE");
    QRhiReadbackResult captured;
    uint64_t serial = 0;
    struct Revision {
        uint64_t serial, revision;
        ReadyWebPicture web;
    };
    std::vector<Revision> revisions;
    const bool webAhead = qgetenv("READY_WEB_AHEAD") != "0";
    const bool measure = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
    ReadyWebFrameStats stats;
    ReadyWebPicture submittedPage;
    uint64_t statsStart = 0;
    bool early = false;
    uint64_t visible = 0;
    bool drawn = false, reading = false;
    std::vector<Lent> lent;
    std::vector<std::pair<ReadyScanoutImage, unsigned>> retired; // Qt may hold a view of it for some frames
    VkImage taken = VK_NULL_HANDLE, sampled = VK_NULL_HANDLE;
    uint32_t seen = 0, player = 0; // state.picture and state.game at the last take()
    bool given = false;         // and whether it gave one
    uint32_t epoch = 0;         // of `frames`
    bool composing = false;
    ReadyScanoutImage nobody{}; // the picture of a rehearsal
    bool rehearsing = false;
    uint64_t firstComposed = 0; // serial, 0 for none
    std::thread waiter;
    std::atomic_bool stopping{false};

    template<class Fn> Fn instanceProc(const char *name) const
    {
        const auto fn = reinterpret_cast<Fn>(device.instance_proc(device.instance, name));
        if (!fn) throw std::runtime_error(std::string("missing Vulkan entry point ") + name);
        return fn;
    }
#define INSTANCE(name) instanceProc<PFN_##name>(#name)
#define DEVICE(name) reinterpret_cast<PFN_##name>(device.device_proc(device.device, #name))

    ReadyScanoutState state() const
    {
        ReadyScanoutState now{};
        port.state(port.context, &now);
        return now;
    }

    void reportWeb(bool force)
    {
        if (!statsStart) return;
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!force && end - statsStart < 1000000000) return;
        const auto counts = std::exchange(stats.counts, {});
        if (counts.notifications || counts.submitted || counts.flips || counts.unobserved)
            std::fprintf(stderr, "READY_WEB_SCANOUT target_millihz=%u ahead=%d elapsed_ms=%.3f notifications=%u submitted=%u "
                         "sampled=%u prerendered=%u flips=%u distinct=%u unobserved=%u first_flip_ns=%llu last_flip_ns=%llu\n",
                         mode.refresh_millihz, int(webAhead), double(end - statsStart) / 1e6, counts.notifications,
                         counts.submitted, counts.sampled, counts.prerendered, counts.flips, counts.distinct, counts.unobserved,
                         (unsigned long long)counts.firstFlip, (unsigned long long)counts.lastFlip);
        statsStart = end;
    }

    void createInstance(const std::string &loader)
    {
        // The one driver of the bundled backend, never a driver of this system.
        const VkDirectDriverLoadingInfoLUNARG driver{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG, nullptr, 0,
                                                     backend.icd_resolver};
        const VkDirectDriverLoadingListLUNARG drivers{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, nullptr,
                                                      VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, 1, &driver};
        const char *extension = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
        VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        application.pApplicationName = "Ready Library";
        application.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &drivers};
        info.pApplicationInfo = &application;
        info.enabledExtensionCount = 1;
        info.ppEnabledExtensionNames = &extension;
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(device.instance_proc(nullptr, "vkCreateInstance"));
        if (!create) throw std::runtime_error("missing Vulkan loader entry point");
        check(create(&info, nullptr, &device.instance), "create Ready library Vulkan instance");

        uint32_t count = 1;
        check(INSTANCE(vkEnumeratePhysicalDevices)(device.instance, &count, &device.physical), "find the one GPU");
        VkPhysicalDeviceProperties found{};
        if (count) INSTANCE(vkGetPhysicalDeviceProperties)(device.physical, &found);
        if (!count || found.vendorID != backend.vendor_id || found.deviceID != backend.device_id)
            throw std::runtime_error("the Vulkan driver does not show the owner's card");

        QVulkanInstancePrivate::get(&vulkan)->platformInst.reset(new PlatformVulkan(&vulkan, loader));
        vulkan.setVkInstance(device.instance);
        vulkan.setFlags(QVulkanInstance::NoDebugOutputRedirect | QVulkanInstance::NoPortabilityDrivers);
        vulkan.setApiVersion(QVersionNumber(1, 3));
        vulkan.setExtensions({extension});
        if (!vulkan.create()) check(vulkan.errorCode() ? vulkan.errorCode() : VK_ERROR_INITIALIZATION_FAILED, "adopt Vulkan instance");
        std::fprintf(stderr, "READY_LIBRARY_VULKAN gpu=%04x:%04x api=%u.%u driver=%#x name=%s\n", found.vendorID, found.deviceID,
                     VK_API_VERSION_MAJOR(found.apiVersion), VK_API_VERSION_MINOR(found.apiVersion), found.driverVersion, found.deviceName);
    }

    void createDevice()
    {
        uint32_t count = 0;
        const auto queues = INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
        queues(device.physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        queues(device.physical, &count, families.data());
        while (family < count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
        if (family == count) throw std::runtime_error("no graphics queue");

        computeAvailable = families[family].queueFlags & VK_QUEUE_COMPUTE_BIT;
        const auto enumerate = INSTANCE(vkEnumerateDeviceExtensionProperties);
        check(enumerate(device.physical, nullptr, &count, nullptr), "count device extensions");
        std::vector<VkExtensionProperties> offered(count);
        check(enumerate(device.physical, nullptr, &count, offered.data()), "list device extensions");
        std::vector<const char *> extensions;
        for (uint32_t i = 0; i < port.extension_count; ++i)
            for (const auto &entry : offered)
                if (!std::strcmp(entry.extensionName, port.extensions[i])) extensions.push_back(port.extensions[i]);

        // The features Qt enables itself when it creates the device.
        VkPhysicalDeviceFeatures features{};
        INSTANCE(vkGetPhysicalDeviceFeatures)(device.physical, &features);
        features.robustBufferAccess = VK_FALSE;
        const float priority = 1;
        VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue.queueFamilyIndex = family;
        queue.queueCount = 1;
        queue.pQueuePriorities = &priority;
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queue;
        info.enabledExtensionCount = uint32_t(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        info.pEnabledFeatures = &features;
        check(INSTANCE(vkCreateDevice)(device.physical, &info, nullptr, &device.device), "create Ready library Vulkan device");
        pipelineBarrier = DEVICE(vkCmdPipelineBarrier);
    }

    void destroy(const ReadyScanoutImage &image)
    {
        DEVICE(vkDestroyImage)(device.device, image.image, nullptr);
        DEVICE(vkFreeMemory)(device.device, image.memory, nullptr);
    }

    void retire(uint32_t name)
    {
        const auto found = std::find_if(lent.begin(), lent.end(), [&](const Lent &l) { return l.name == name; });
        if (found->scanout.image) retired.emplace_back(found->scanout, 4u);
        lent.erase(found);
    }

    // Hands an image over between the display engine, the game or the browser, all outside this
    // device, and this queue.
    void exchange(QRhiCommandBuffer &commands, VkImage image, VkImageLayout from, VkImageLayout to, bool in)
    {
        commands.beginExternal();
        const auto *native = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commands.nativeHandles());
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = in ? 0 : VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = in ? VK_ACCESS_SHADER_READ_BIT : 0;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = in ? VK_QUEUE_FAMILY_EXTERNAL : family;
        barrier.dstQueueFamilyIndex = in ? family : VK_QUEUE_FAMILY_EXTERNAL;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        pipelineBarrier(native->commandBuffer, in ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        in ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                        0, 0, nullptr, 0, nullptr, 1, &barrier);
        commands.endExternal();
    }

    void destroyFrames()
    {
        current = nullptr;
        if (frames.empty()) return;
        DEVICE(vkDeviceWaitIdle)(device.device);
        for (auto &frame : frames) {
            frame.conversion.reset();
            frame.target.reset();
            destroy(frame.scanout);
        }
        frames.clear();
    }

    // Three images: one on the monitor, one that waits for its flip, one to draw.
    bool createFrames()
    {
        destroyFrames();
        drawn = false;
        firstComposed = 0;
        const int opened = port.open(port.context, &mode);
        if (opened == -19) return false; // no monitor: its return wakes this process
        if (opened) throw std::runtime_error("open the monitor (" + std::to_string(opened) + ")");
        if (QSize(int(mode.width), int(mode.height)) != size) return false; // the scene is laid out again first, see display()
        const bool capable = computeAvailable && capture.isEmpty()
            && rhi->isTextureFormatSupported(QRhiTexture::RGBA16F) && rhi->isTextureFormatSupported(QRhiTexture::RGB10A2);
        // Keep color selection independent from the display mode. Only
        // change the buffer depth after the owner has accepted that mode.
        const ReadyDisplayColor basic{READY_DISPLAY_COLOR_VERSION, sizeof(ReadyDisplayColor), 0,
                                      READY_HDR_OFF, READY_SPACE_SRGB, 0};
        ReadyDisplayColor request{READY_DISPLAY_COLOR_VERSION, sizeof(ReadyDisplayColor),
                                  uint32_t(qEnvironmentVariableIntValue("READY_DISPLAY_DEPTH")),
                                  uint32_t(qEnvironmentVariableIntValue("READY_DISPLAY_HDR")),
                                  uint32_t(qEnvironmentVariableIntValue("READY_DISPLAY_GAMUT")), 0};
        if (!ready_display_color_valid(&request)) request = basic;
        const bool wantDither = qgetenv("READY_DISPLAY_DITHER") != "0";
        bool fallback = false;
        bool attempt = capable && (selectColor || selectHDR);
        auto allocate = [&]() -> int {
            if (hdr && (!ready_display_is_10bit(mode.fourcc) || negotiated.space != READY_SPACE_BT2020)) return -95;
            if (mode.fourcc != READY_COLOR_XR24 && !ready_display_is_10bit(mode.fourcc)) return -95;
            for (unsigned i = 0; i < 3; ++i) {
                Frame frame;
                auto outputDevice = device;
                if (precise) outputDevice.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                const int added = port.add(port.context, &outputDevice, &frame.scanout);
                if (added) return added;
                frames.push_back(std::move(frame));
                auto &next = frames.back();
                next.target = std::make_unique<ReadyLibraryTarget>(rhi, size, !capture.isEmpty(),
                                                                   precise ? 0 : quint64(next.scanout.image), precise);
                if (precise) {
                    next.conversion = std::make_unique<ReadyDisplayHDR>();
                    if (!next.conversion->prepare(rhi, next.target->color.get(),
                                                   ready_display_is_10bit(mode.fourcc) ? 10 : 8, hdr, negotiated.space, dither,
                                                   ready_display_red_low(mode.fourcc))) return -95;
                }
            }
            return 0;
        };
        int added = 0;
        for (unsigned pass = 0; ; ++pass) {
            negotiated = basic;
            bool selected = false;
            if (attempt && selectColor) {
                auto choice = request;
                if (!selectColor(&mode, &choice)) {
                    negotiated = choice;
                    selected = true;
                } else
                    fallback = true;
            } else if (attempt && selectHDR && request.hdr && request.depth != 8 && !selectHDR(&mode, 1)) {
                negotiated.hdr = READY_HDR_10;
                negotiated.space = READY_SPACE_BT2020;
                selected = true;
            }
            hdr = negotiated.hdr == READY_HDR_10;
            dither = wantDither && selected;
            precise = selected && (ready_display_is_10bit(mode.fourcc) || negotiated.space != READY_SPACE_SRGB || dither);
            try { added = allocate(); }
            catch (const std::exception &) {
                if (!selected) throw;
                added = -95;
            }
            if (!added || !selected || added == -19 || added == -116) break;
            // Do not mix formats in one lease. Stop the waiter before
            // replacing its state mapping. A final legacy attempt is
            // always available even if all explicit modes were refused.
            fallback = true;
            request = negotiated;
            attempt = pass < 4 && selectColor && ready_display_color_retry(&request);
            std::fprintf(stderr, "READY_LIBRARY_VULKAN color retry=%u status=%d\n", pass + 1, added);
            const bool restart = waiter.joinable();
            if (restart) {
                stopping = true;
                port.interrupt(port.context);
                waiter.join();
            }
            port.close(port.context);
            destroyFrames();
            hdr = precise = dither = false;
            mode = {};
            added = port.open(port.context, &mode);
            if (restart) { stopping = false; startWaiter(); }
            if (added) break;
            if (QSize(int(mode.width), int(mode.height)) != size) return false;
        }
        if (fallback) negotiated.flags |= READY_COLOR_FALLBACK;
        if (added == -19 || added == -116) { destroyFrames(); return false; }
        if (added) throw std::runtime_error("share an image with the monitor (" + std::to_string(added) + ")");
        std::fprintf(stderr, "READY_LIBRARY_VULKAN hdr=%d fourcc=%08x bpc_request=%u space=%u flags=%u dither=%d\n",
                     int(hdr), mode.fourcc, negotiated.depth, negotiated.space, negotiated.flags, int(dither));
        epoch = mode.epoch;
        std::fprintf(stderr, "READY_LIBRARY_VULKAN scanout=%ux%u@%u images=%zu epoch=%u\n", mode.width, mode.height,
                     mode.refresh_millihz, frames.size(), mode.epoch);
        return true;
    }

public:
    ScanoutRenderer(const std::string &loader, const std::string &path, std::function<void()> flipped) : wake(std::move(flipped))
    {
        device.instance_proc = symbol<PFN_vkGetInstanceProcAddr>(open(loader), "vkGetInstanceProcAddr");
        void *image = open(path);
        selectColor = reinterpret_cast<ReadySelectDisplayColor>(dlsym(image, READY_SCANOUT_COLOR_SYMBOL));
        selectHDR = reinterpret_cast<SelectHDR>(dlsym(image, "ready_scanout_hdr_v1"));
        port.version = READY_SCANOUT_VERSION;
        port.size = sizeof(port);
        if (symbol<ReadyOpenScanoutPort>(image, READY_SCANOUT_PORT_SYMBOL)(&port)) throw std::runtime_error("scanout port version");
        paging.version = READY_PAGE_VERSION;
        paging.size = sizeof(paging);
        const auto share = reinterpret_cast<ReadyOpenPagePort>(dlsym(image, READY_PAGE_PORT_SYMBOL));
        if (!share || share(&paging)) paging = {};
        backend.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
        backend.size = sizeof(backend);
        check(symbol<ReadyDirectVulkanAcquireBackendV1>(image, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL)(&backend), "join the card's owner");
        createInstance(loader);
        device.device_proc = INSTANCE(vkGetDeviceProcAddr);
        createDevice();
        if (!capture.isEmpty()) device.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }

    ~ScanoutRenderer() override
    {
        stopping = true;
        if (waiter.joinable()) {
            port.interrupt(port.context);
            waiter.join();
        }
        if (device.device) {
            if (measure) reportWeb(true);
            port.close(port.context);
            destroyFrames();
            DEVICE(vkDeviceWaitIdle)(device.device);
            if (nobody.image) destroy(nobody);
            while (!lent.empty()) retire(lent.back().name);
            while (!pages.empty()) leavePage(pages.back().stream);
            for (const auto &[image, frames] : retired) destroy(image);
            vulkan.resetDeviceFunctions(device.device);
            DEVICE(vkDestroyDevice)(device.device, nullptr);
        }
        vulkan.destroy();
        if (device.instance) INSTANCE(vkDestroyInstance)(device.instance, nullptr);
        if (backend.release) backend.release(backend.context);
    }

    QSGRendererInterface::GraphicsApi api() const override { return QSGRendererInterface::Vulkan; }

    std::optional<ReadyLibraryDisplay> display() override
    {
        const int status = !mode.width || state().epoch != mode.epoch ? port.open(port.context, &mode) : 0;
        if (status && status != -19) throw std::runtime_error("open the monitor (" + std::to_string(status) + ")");
        if (status) return std::nullopt;
        return ReadyLibraryDisplay{QSize(int(mode.width), int(mode.height)), mode.refresh_millihz, outputs()};
    }

    QByteArray outputs() const
    {
        ReadyScanoutOutputs offer{};
        port.outputs(port.context, &offer);
        if (!offer.mode_count) return {};
        const auto label = [](const uint32_t (&m)[3]) {
            return QStringLiteral("%1x%2@%3").arg(m[0]).arg(m[1]).arg(m[2] / 1000.0, 0, 'f', 3);
        };
        QJsonArray modes, connectors;
        for (uint32_t i = 0; i < std::min<size_t>(offer.mode_count, std::size(offer.modes)); ++i)
            if (const auto name = label(offer.modes[i]); !modes.contains(name)) modes.append(name);
        for (uint32_t i = 0; i < std::min<size_t>(offer.connector_count, std::size(offer.connectors)); ++i)
            connectors.append(QString::fromLatin1(offer.connectors[i], qsizetype(strnlen(offer.connectors[i], sizeof(offer.connectors[i])))));
        const bool active = !frames.empty() && epoch == mode.epoch;
        return QJsonDocument(QJsonObject{
            {QStringLiteral("connector"), QString::fromLatin1(offer.connector, qsizetype(strnlen(offer.connector, sizeof(offer.connector))))},
            {QStringLiteral("mode"), label(offer.mode)}, {QStringLiteral("modes"), modes}, {QStringLiteral("connectors"), connectors},
            {QStringLiteral("hdr"), active && hdr},
            {QStringLiteral("frameBits"), active ? (ready_display_is_10bit(mode.fourcc) ? 10 : 8) : 0},
            {QStringLiteral("linkRequest"), active ? int(negotiated.depth) : 0},
            {QStringLiteral("colorSpace"), active ? int(negotiated.space) : 0},
            {QStringLiteral("colorFlags"), active ? int(negotiated.flags) : 0},
            {QStringLiteral("dither"), active && dither},
            {QStringLiteral("millimeters"), QJsonArray{int(offer.millimeters[0]), int(offer.millimeters[1])}}
        }).toJson(QJsonDocument::Compact);
    }

    void attach(QQuickWindow &window) override
    {
        window.setVulkanInstance(&vulkan);
        window.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(device.physical, device.device, int(family), 0));
    }

    void resize(QRhi *graphics, QSize pixels) override
    {
        rhi = graphics;
        if (size != pixels && nobody.image) retired.emplace_back(std::exchange(nobody, {}), 4u);
        size = pixels;
        (void)createFrames();
        startWaiter();
    }

    bool hdrOutput() const override { return hdr; }

    void startWaiter()
    {
        if (waiter.joinable()) return;
        waiter = std::thread([this] {
            pthread_setname_np("ready.library.flip");
            for (uint32_t seen = state().sequence; !stopping;) {
                port.wait(port.context, seen, 1000000000);
                const auto now = state().sequence;
                if (stopping || now == seen) continue;
                seen = now;
                QMetaObject::invokeMethod(QCoreApplication::instance(), [this] { wake(); }, Qt::QueuedConnection);
            }
        });
    }

    bool ready() override { return readyForWeb({}); }

    bool readyForWeb(ReadyWebPicture next) override
    {
        const auto now = state();
        if (now.hidden) return false;
        if (frames.empty() || now.epoch != epoch) return createFrames();
        if (!freeFrame(now)) return false;
        if (!now.queued) return true;
        // Only a new picture of a visible web page may overlap the flip
        // of the previous image. Keep the existing owner and Qt fences.
        return webAhead && next && !composing && !rehearsing && !now.game && !now.direct && !now.taken &&
               now.flip_ns && frames.size() == 3 && readyWebCanLead(now.queued, now.serial, serial);
    }

    bool stale() const override { return !drawn || state().epoch != epoch; }

    Frame *freeFrame(const ReadyScanoutState &now)
    {
        for (auto &frame : frames) if (!(now.busy & (1u << frame.scanout.buffer))) return &frame;
        return nullptr;
    }

    QRhiTextureRenderTarget *begin() override
    {
        const auto now = state();
        current = freeFrame(now);
        early = now.queued != 0;
        if (!current) throw std::runtime_error("no free library image");
        current->target->color->setNativeLayout(VK_IMAGE_LAYOUT_UNDEFINED); // the former picture is discarded
        return current->target->target.get();
    }

    void record(QRhi *graphics, QRhiCommandBuffer &commands) override
    {
        reading = !rehearsing && !capture.isEmpty() && QFile::exists(capture + "/capture");
        if (reading) {
            auto *batch = graphics->nextResourceUpdateBatch();
            captured = {};
            batch->readBackTexture(QRhiReadbackDescription(current->target->color.get()), &captured);
            commands.resourceUpdate(batch);
        }
        if (current->conversion) {
            current->conversion->record(commands, current->scanout.image, mode.width, mode.height,
                                        pipelineBarrier, DEVICE(vkCmdCopyBufferToImage));
            exchange(commands, current->scanout.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, false);
        } else
            exchange(commands, current->scanout.image, VkImageLayout(current->target->color->nativeTexture().layout),
                     VK_IMAGE_LAYOUT_GENERAL, false);
        if (const auto game = std::exchange(sampled, VkImage(VK_NULL_HANDLE)))
            exchange(commands, game, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, false);
        for (auto &page : pages) if (std::exchange(page.sampled, false))
            exchange(commands, page.held, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, false);
    }

    void webStats(ReadyWebPicture picture, unsigned notifications) override
    {
        submittedPage = picture;
        if (!statsStart && (picture || notifications)) statsStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        stats.submit(picture, notifications, early);
    }

    void present(uint64_t revision) override
    {
        if (reading) {
            QSaveFile file(capture + "/" + QString::number(revision) + ".bgra");
            if (!file.open(QIODevice::WriteOnly) || file.write(captured.data) != captured.data.size() || !file.commit())
                throw std::runtime_error("save the captured library frame");
        }
        // Qt ends an offscreen frame by waiting for its fence. The picture is
        // complete, so the flip needs no fence of this process.
        const int status = port.show(port.context, current->scanout.buffer, ++serial);
        current = nullptr;
        for (auto &old : retired) if (!--old.second) destroy(old.first);
        retired.erase(std::remove_if(retired.begin(), retired.end(), [](const auto &old) { return !old.second; }), retired.end());
        if (status == -116 || status == -19) return; // the monitor has gone meanwhile
        if (status) throw std::runtime_error("show a library image (" + std::to_string(status) + ")");
        revisions.push_back({serial, revision, submittedPage});
        drawn = true;
        if (composing && !firstComposed) firstComposed = serial;
    }

    bool canCompose() const override { return mode.compositor != 0; }

    void compose(bool on) override
    {
        if (on == composing) return;
        const int status = port.compose(port.context, on);
        std::fprintf(stderr, "READY_LIBRARY_VULKAN compose=%d status=%d\n", on, status);
        if (status && on) throw std::runtime_error("compose over the game (" + std::to_string(status) + ")");
        composing = on;
        firstComposed = 0;
        taken = VK_NULL_HANDLE;
        given = false;
        // What the monitor showed last has a game in it, or is hidden by one.
        if (!on) drawn = false;
    }

    // The game's images are imported once, when it starts or after a new mode, and
    // go when the owner no longer lists them.
    void prepare() override
    {
        const auto now = state();
        const auto listed = [&](uint32_t name) { return std::find(std::begin(now.images), std::end(now.images), name) != std::end(now.images); };
        for (size_t i = lent.size(); i--;) if (!listed(lent[i].name)) {
            if (taken == lent[i].scanout.image) taken = VK_NULL_HANDLE;
            retire(lent[i].name);
        }
        for (const uint32_t name : now.images) {
            if (!name || std::any_of(lent.begin(), lent.end(), [&](const Lent &l) { return l.name == name; })) continue;
            Lent next{name, {}, 0};
            next.status = port.lend(port.context, &device, name, &next.scanout);
            std::fprintf(stderr, "READY_LIBRARY_VULKAN game=%u image=%u status=%d\n", now.game, name, next.status);
            if (next.status) next.scanout = {};
            if (next.status != -116) lent.push_back(next); // that one has gone meanwhile
        }
    }

    std::optional<ReadyLibraryPicture> take() override
    {
        const auto now = state();
        seen = now.picture;
        player = now.game;
        given = false;
        ReadyScanoutPicture picture{};
        taken = VK_NULL_HANDLE;
        if (!composing || port.take(port.context, &picture)) return std::nullopt;
        prepare();
        for (const auto &l : lent) if (l.name == picture.image) taken = l.scanout.image;
        if (!taken) return std::nullopt;
        given = true;
        return ReadyLibraryPicture{quint64(taken), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, size};
    }

    bool available() const override
    {
        const auto now = state();
        return composing && now.game && std::any_of(lent.begin(), lent.end(), [&](const Lent &l) {
            return l.scanout.image && std::find(std::begin(now.images), std::end(now.images), l.name) != std::end(now.images); });
    }

    std::optional<ReadyLibraryPicture> rehearse() override
    {
        const auto now = state();
        if (composing || !now.hidden || !now.game || now.epoch != epoch || !freeFrame(now) ||
            std::none_of(lent.begin(), lent.end(), [](const Lent &l) { return l.scanout.image; })) return std::nullopt;
        if (!nobody.image) {
            VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            info.imageType = VK_IMAGE_TYPE_2D;
            info.format = VK_FORMAT_B8G8R8A8_UNORM;
            info.extent = {uint32_t(size.width()), uint32_t(size.height()), 1};
            info.mipLevels = info.arrayLayers = 1;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            check(DEVICE(vkCreateImage)(device.device, &info, nullptr, &nobody.image), "create the rehearsal's picture");
            VkMemoryRequirements needs;
            DEVICE(vkGetImageMemoryRequirements)(device.device, nobody.image, &needs);
            VkPhysicalDeviceMemoryProperties types;
            INSTANCE(vkGetPhysicalDeviceMemoryProperties)(device.physical, &types);
            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, 0};
            while (!(needs.memoryTypeBits & 1u << allocation.memoryTypeIndex) ||
                   !(types.memoryTypes[allocation.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                if (++allocation.memoryTypeIndex == types.memoryTypeCount) throw std::runtime_error("no memory for a rehearsal");
            check(DEVICE(vkAllocateMemory)(device.device, &allocation, nullptr, &nobody.memory), "memory of the rehearsal's picture");
            check(DEVICE(vkBindImageMemory)(device.device, nobody.image, nobody.memory, 0), "bind the rehearsal's picture");
        }
        rehearsing = true;
        return ReadyLibraryPicture{quint64(nobody.image), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, size};
    }

    void rehearsed(bool last) override
    {
        rehearsing = false;
        current = nullptr;
        if (last && nobody.image) retired.emplace_back(std::exchange(nobody, {}), 4u); // Qt may still have a view of it
    }

    bool fresh() const override
    {
        const auto now = state();
        return composing && (now.picture != seen || now.game != player || (given && !taken));
    }
    bool direct() const override { return state().direct; }
    bool composed() const override { return composing && firstComposed && state().serial >= firstComposed; }

    // Also what makes the card read the picture again and not its caches.
    void sample(QRhiCommandBuffer &commands) override
    {
        if (rehearsing) { // never drawn to: no owner before, and no content
            commands.beginExternal();
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = nobody.image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            pipelineBarrier(static_cast<const QRhiVulkanCommandBufferNativeHandles *>(commands.nativeHandles())->commandBuffer,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &barrier);
            commands.endExternal();
            return;
        }
        if (!taken) return;
        exchange(commands, taken, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
        sampled = taken;
    }

    int page(uint64_t stream, ReadyLibraryPicture &out) override
    {
        if (!paging.take) return -95;
        ReadyPagePicture picture{};
        if (const int status = paging.take(stream, &picture)) return status;
        auto page = std::find_if(pages.begin(), pages.end(), [&](const Page &p) { return p.stream == stream; });
        if (page == pages.end()) page = pages.insert(page, Page{stream, {}, VK_NULL_HANDLE, false});
        auto image = std::find_if(page->images.begin(), page->images.end(), [&](const Lent &l) { return l.name == picture.buffer; });
        if (image == page->images.end()) {
            Lent next{picture.buffer, {}, 0};
            next.status = paging.lend(stream, &device, picture.buffer, &next.scanout);
            std::fprintf(stderr, "READY_LIBRARY_VULKAN page=%ux%u image=%u status=%d\n", picture.width, picture.height, picture.buffer, next.status);
            if (next.status) {
                // Nobody draws into the images of an ended stream. Those of any other are the
                // browser's again, so the picture of before must not be read either.
                if (next.status != -116) leavePage(stream);
                return next.status;
            }
            image = page->images.insert(image, next);
        }
        page->held = image->scanout.image;
        out = {quint64(page->held), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, QSize(int(picture.width), int(picture.height)), picture.reserved == 0x30334241u, picture.reserved == 0x53334241u, picture.serial};
        return 0;
    }

    void leavePage(uint64_t stream) override
    {
        const auto page = std::find_if(pages.begin(), pages.end(), [&](const Page &p) { return p.stream == stream; });
        if (page == pages.end()) return;
        (void)paging.leave(stream); // the owner may be gone, or the stream
        for (const auto &image : page->images) retired.emplace_back(image.scanout, 4u);
        pages.erase(page);
    }

    void samplePages(QRhiCommandBuffer &commands) override
    {
        for (auto &page : pages) if (page.held) {
            exchange(commands, page.held, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
            page.sampled = true;
        }
    }

    int configure(const std::string &connector, const std::array<uint32_t, 3> &wanted) override
    {
        const int status = port.configure(port.context, connector.empty() ? nullptr : connector.c_str(), wanted.data());
        std::fprintf(stderr, "READY_LIBRARY_VULKAN configure=%s:%ux%u@%u status=%d\n", connector.c_str(), wanted[0], wanted[1], wanted[2], status);
        return status;
    }

    uint64_t shown() override
    {
        const auto now = state();
        while (!revisions.empty() && revisions.front().serial <= now.serial) {
            const auto &frame = revisions.front();
            visible = frame.revision;
            if (measure) stats.observe(frame.web, frame.serial == now.serial ? now.flip_ns : 0);
            revisions.erase(revisions.begin());
        }
        if (measure) reportWeb(false);
        return visible;
    }

    void release() override
    {
        for (auto &frame : frames) {
            frame.conversion.reset();
            frame.target.reset();
        }
    }
};

} // namespace

std::unique_ptr<ReadyLibraryRenderer> readyScanoutRenderer(const std::string &loader, const std::string &backend,
                                                           std::function<void()> wake)
{
    return std::make_unique<ScanoutRenderer>(loader, backend, std::move(wake));
}
