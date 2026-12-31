// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyKmsSwapchain.h"
#include "ReadyPortPresent.h"
#include "ReadyLinuxStream.h"
#include "ReadyLinuxMailbox.hpp"
#include "ReadyAutoPresent.h"
#include "ReadyVulkanUploads.h"
#include "ReadyVulkanMemory.h"
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_metal.h>
#include "ReadyResidentDisplay.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyNativeVulkanEnvironment.h"
#include "ready_display_state.h"
#include "ReadyDisplayLink.h"
#include "ReadyFrameClock.h"
#include "ReadyInterfaceScale.h"
#include "ReadyLibraryProcess.hpp"
#include <time.h>
#include "SyntheticGameImage.h"
#include "ReadyLinuxSession.h"
#ifdef READY_RESIDENT_DISPLAY_MODULE
#include "ReadyLinuxApple.h"
#endif
#include "../../LinuxWine/vulkan/ReadyLinuxFeatures.hpp"
#include "../../LinuxWine/bridge/ReadyLinuxTransfer.hpp"
extern "C" {
#include "ReadyWindowsHost.h"
}

#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QFile>
#include <QtCore/QDateTime>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QSocketNotifier>
#include <QtCore/QTimer>
#include <QtCore/QAnimationDriver>
#include <QtCore/QThread>
#include <QtCore/QtLogging>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtGui/QVulkanInstance>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickGraphicsDevice>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickPaintedItem>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>
#include <rhi/qrhi.h>
#include <QtQuick/QQuickWindow>

#include <algorithm>
#include <thread>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unistd.h>
#include <vector>
#include <utility>

class VulkanFailure : public std::runtime_error {
public:
    VulkanFailure(VkResult result, const char *what)
        : std::runtime_error(std::string(what) + " result=" + std::to_string(result)), code(result) {}
    const VkResult code;
};

class OutputUnavailable : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

static void check(VkResult result, const char *what)
{
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) throw VulkanFailure(result, what);
}

template<typename Fn> static Fn require(Fn fn, const char *what)
{
    if (!fn) throw std::runtime_error(what);
    return fn;
}

template<typename Fn> static Fn symbol(void *image, const char *name)
{
    return require(reinterpret_cast<Fn>(dlsym(image, name)), name);
}

static const char *setting(const char *name)
{
    const char *value = std::getenv(name);
    if (!value || !*value) throw std::runtime_error(name);
    return value;
}

struct Runtime {
    void *loader = nullptr;
    ReadyDirectVulkanBackendV1 backend = {};
    ReadyDirectVulkanBinding binding = {};
    decltype(&ready_linux_gpu_display_states_v1) state = nullptr;
    void (*displayState)(int) = nullptr;
    uint32_t (*nvidiaConnector)(const char *) = nullptr;
    int (*wakeDP)(uint32_t) = nullptr;
    void (*capsDP)(uint32_t) = nullptr;
    void (*compressionDP)(uint32_t) = nullptr;
    void (*drmCompressionDP)(const char *) = nullptr;
    void (*probeDP)(ready_display_state *) = nullptr;
    int (*openDrmConnector)(const char *, uint32_t *) = nullptr;
    void (*closeDrm)(int) = nullptr;
    ReadyKmsImmediate immediateFlip = nullptr;
    int (*kmsGeneration)(unsigned *) = nullptr;
    int (*kmsConnectors)(ready_display_state *, unsigned, int) = nullptr;
    int (*kmsStatus)(const ReadyKmsOutput *, int) = nullptr;
    int (*kmsScrambled)(const ReadyKmsOutput *) = nullptr;
    int (*kmsModes)(const char *, uint32_t (*)[3], unsigned) = nullptr;
    int (*kmsSize)(const char *, uint32_t (*)[2]) = nullptr;
    int (*openKmsMode)(const char *, uint32_t, uint32_t, uint32_t, ReadyKmsOutput *) = nullptr;
    // Ready's KMS presenter and swapchain (ReadyVulkanPresent.dylib), shared with the game.
    struct KmsApi {
        decltype(&ready_kms_presenter_create) createPresenter = nullptr;
        decltype(&ready_kms_presenter_destroy) destroyPresenter = nullptr;
        decltype(&ready_kms_swapchain_create) createSwapchain = nullptr;
        decltype(&ready_kms_swapchain_destroy) destroySwapchain = nullptr;
        decltype(&ready_kms_swapchain_images) images = nullptr;
        decltype(&ready_kms_swapchain_acquire) acquire = nullptr;
        decltype(&ready_kms_swapchain_present) present = nullptr;
        decltype(&ready_kms_swapchain_set_immediate) setImmediate = nullptr;
        decltype(&ready_kms_swapchain_configure) configure = nullptr;
        decltype(&ready_kms_swapchain_release_image) releaseImage = nullptr;
        decltype(&ready_kms_swapchain_present_selected) presentSelected = nullptr;
        decltype(&ready_kms_swapchain_complete) complete = nullptr;
        bool loaded() const { return createPresenter && destroyPresenter && createSwapchain && destroySwapchain &&
                                     images && acquire && present; }
    } kmsApi;
    // The monitor of a card that another process owns. Games then present through its
    // port: no KMS, no display extension and no library is in this process.
    const ReadyPortAPI *portApi = nullptr;
    ReadyOpenScanoutPort scanoutPort = nullptr;
    bool monitorOnly = false;
    // The Mac's own GPU instead of a card (acquireApple).
    bool apple = false;
    const ReadyLinuxStreamAPI *streamApi = nullptr;
    decltype(&ready_linux_stream_selected_v1) selectFrame = nullptr;
    decltype(&ready_linux_stream_mode_v1) streamMode = nullptr;
    decltype(&ready_linux_stream_mark_v1) markFrame = nullptr;
    const ReadyLinuxStatsAPI *statsApi = nullptr;
    decltype(&ready_native_paint_hud_v1) paintHUD = nullptr;
    decltype(&ready_native_bind_hud_v1) bindHUD = nullptr;
    decltype(&ready_linux_gpu_clock_v1) gpuClock = nullptr;
    int (*sensorProfile)(char *, size_t) = nullptr;
    bool (*startTitleSampler)(const char *) = nullptr;
    void (*stopTitleSampler)() = nullptr;
    bool drmMapping = false;
    bool linkStarted = false;

    ~Runtime()
    {
        ready_direct_vulkan_close(&binding);
        if (linkStarted) displayState(0);
        if (backend.release) backend.release(backend.context);
    }

    void open()
    {
        acquire();
        openInstance(nullptr);
    }

    // Ready's presenter: the KMS output, the stream, the statistics.
    void loadPresent()
    {
        if (const char *path = std::getenv("READY_DISPLAY_LIBRARY_PRESENT")) {
            if (void *present = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST)) {
#define READY_KMS_SYMBOL(field, name) kmsApi.field = reinterpret_cast<decltype(kmsApi.field)>(dlsym(present, name))
                READY_KMS_SYMBOL(createPresenter, "ready_kms_presenter_create");
                READY_KMS_SYMBOL(destroyPresenter, "ready_kms_presenter_destroy");
                READY_KMS_SYMBOL(createSwapchain, "ready_kms_swapchain_create");
                READY_KMS_SYMBOL(destroySwapchain, "ready_kms_swapchain_destroy");
                READY_KMS_SYMBOL(images, "ready_kms_swapchain_images");
                READY_KMS_SYMBOL(acquire, "ready_kms_swapchain_acquire");
                READY_KMS_SYMBOL(present, "ready_kms_swapchain_present");
                READY_KMS_SYMBOL(setImmediate, "ready_kms_swapchain_set_immediate");
                READY_KMS_SYMBOL(configure, "ready_kms_swapchain_configure");
                READY_KMS_SYMBOL(releaseImage, "ready_kms_swapchain_release_image");
                READY_KMS_SYMBOL(presentSelected, "ready_kms_swapchain_present_selected");
                READY_KMS_SYMBOL(complete, "ready_kms_swapchain_complete");
#undef READY_KMS_SYMBOL
                auto ports = reinterpret_cast<decltype(&ready_port_api_v1)>(dlsym(present, "ready_port_api_v1"));
                if (ports) portApi = ports();
                auto stream = reinterpret_cast<decltype(&ready_linux_stream_api_v1)>(dlsym(present, "ready_linux_stream_api_v1"));
                if (stream) streamApi = stream();
                markFrame = reinterpret_cast<decltype(markFrame)>(dlsym(present, "ready_linux_stream_mark_v1"));
                selectFrame = reinterpret_cast<decltype(selectFrame)>(dlsym(present, "ready_linux_stream_selected_v1"));
                streamMode = reinterpret_cast<decltype(streamMode)>(dlsym(present, "ready_linux_stream_mode_v1"));
                auto stats = reinterpret_cast<decltype(&ready_linux_stats_api_v1)>(dlsym(present, "ready_linux_stats_api_v1"));
                if (stats) statsApi = stats();
                bindHUD = reinterpret_cast<decltype(bindHUD)>(dlsym(present, "ready_native_bind_hud_v1"));
                paintHUD = reinterpret_cast<decltype(paintHUD)>(dlsym(present, "ready_native_paint_hud_v1"));
                gpuClock = reinterpret_cast<decltype(gpuClock)>(dlsym(present, "ready_linux_gpu_clock_v1"));
            }
        }
    }

    // Mesa's Vulkan driver on Metal, part of the app (Engine/KosmicKrisp). Nothing of a card is opened.
    void acquireApple(const char *path)
    {
        static PFN_vkGetInstanceProcAddr resolve;
        static void *driver;
        loader = dlopen(setting("QT_VULKAN_LIB"), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!loader || !(driver = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST))) throw std::runtime_error(dlerror());
        resolve = symbol<PFN_vkGetInstanceProcAddr>(driver, "vk_icdGetInstanceProcAddr");
        loadPresent();
        backend.vendor_id = READY_DIRECT_VULKAN_APPLE_VENDOR;
        backend.icd_resolver = [](VkInstance instance, const char *name) -> PFN_vkVoidFunction {
            return std::strncmp(name, "vk_icd", 6) ? resolve(instance, name) : reinterpret_cast<PFN_vkVoidFunction>(dlsym(driver, name));
        };
        apple = true;
    }

    // The card and its driver, still without an instance.
    void acquire()
    {
        const auto loaderPath = setting("QT_VULKAN_LIB");
        loader = dlopen(loaderPath, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!loader) throw std::runtime_error(dlerror());
        void *gpu = dlopen(setting("READY_DISPLAY_LIBRARY_BACKEND"), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!gpu) throw std::runtime_error(dlerror());
        sensorProfile = reinterpret_cast<decltype(sensorProfile)>(dlsym(gpu, "ready_gpu_backend_sensor_profile_v1"));
        startTitleSampler = reinterpret_cast<decltype(startTitleSampler)>(dlsym(gpu, "ready_gpu_backend_start_title_sampler_v1"));
        stopTitleSampler = reinterpret_cast<decltype(stopTitleSampler)>(dlsym(gpu, "ready_gpu_backend_stop_title_sampler_v1"));
        auto acquire = symbol<ReadyDirectVulkanAcquireBackendV1>(gpu, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
        state = symbol<decltype(state)>(gpu, "ready_linux_gpu_display_states_v1");
        displayState = symbol<decltype(displayState)>(gpu, "ready_display_library_link");
        nvidiaConnector = reinterpret_cast<decltype(nvidiaConnector)>(dlsym(gpu, "ready_display_library_nvidia_connector"));
        wakeDP = reinterpret_cast<decltype(wakeDP)>(dlsym(gpu, "ready_display_library_wake_dp_v1"));
        capsDP = reinterpret_cast<decltype(capsDP)>(dlsym(gpu, "ready_display_library_dp_caps_v1"));
        compressionDP = reinterpret_cast<decltype(compressionDP)>(dlsym(gpu, "ready_display_library_dp_compression_v1"));
        drmCompressionDP = reinterpret_cast<decltype(drmCompressionDP)>(dlsym(gpu, "ready_display_library_drm_dp_compression_v1"));
        probeDP = reinterpret_cast<decltype(probeDP)>(dlsym(gpu, "ready_display_library_dp_link_v1"));
        openDrmConnector = reinterpret_cast<decltype(openDrmConnector)>(dlsym(gpu, "ready_display_library_open_drm_connector"));
        closeDrm = reinterpret_cast<decltype(closeDrm)>(dlsym(gpu, "ready_display_library_close_drm"));
        immediateFlip = reinterpret_cast<ReadyKmsImmediate>(dlsym(gpu, "ready_kms_immediate_v1"));
        kmsGeneration = reinterpret_cast<decltype(kmsGeneration)>(dlsym(gpu, "ready_kms_generation_v1"));
        kmsConnectors = reinterpret_cast<decltype(kmsConnectors)>(dlsym(gpu, "ready_kms_connectors_v1"));
        kmsStatus = reinterpret_cast<decltype(kmsStatus)>(dlsym(gpu, "ready_kms_status_v1"));
        kmsScrambled = reinterpret_cast<decltype(kmsScrambled)>(dlsym(gpu, "ready_kms_scrambled_v1"));
        kmsModes = reinterpret_cast<decltype(kmsModes)>(dlsym(gpu, "ready_display_library_kms_modes_v1"));
        kmsSize = reinterpret_cast<decltype(kmsSize)>(dlsym(gpu, "ready_display_library_kms_size_v1"));
        openKmsMode = reinterpret_cast<decltype(openKmsMode)>(dlsym(gpu, "ready_display_library_kms_open_mode_v1"));
        loadPresent();
        scanoutPort = reinterpret_cast<ReadyOpenScanoutPort>(dlsym(gpu, READY_SCANOUT_PORT_SYMBOL));
        if (monitorOnly && (!portApi || !scanoutPort)) throw std::runtime_error("the card's owner offers no monitor");
        backend.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
        backend.size = sizeof(backend);
        check(acquire(&backend), "OpenPCI acquire");
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY acquired=%04x:%04x pid=%d\n", backend.vendor_id, backend.device_id, getpid());
        displayState(1);
        linkStarted = true;
        // DRM/KMS is the display path whenever the driver offers it (amdgpu,
        // NVIDIA with nvidia-drm). NVIDIA without it keeps VK_KHR_display on NVKMS.
        const auto drmAvailable = reinterpret_cast<int (*)()>(dlsym(gpu, "ready_display_library_drm_available"));
        const int drmNode = !monitorOnly && openDrmConnector && closeDrm && drmAvailable ? drmAvailable() : -1;
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY drm node=%d\n", drmNode);
        if (drmNode == 1) {
            const auto extensionsForICD = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
                backend.icd_resolver(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
            uint32_t count = 0;
            if (extensionsForICD && extensionsForICD(nullptr, &count, nullptr) == VK_SUCCESS) {
                std::vector<VkExtensionProperties> available(count);
                if (extensionsForICD(nullptr, &count, available.data()) == VK_SUCCESS) {
                    const auto contains = [&](const char *name) {
                        return std::any_of(available.begin(), available.end(), [&](const auto &entry) {
                            return !std::strcmp(entry.extensionName, name);
                        });
                    };
                    drmMapping = contains(instanceExtensions[2]) && contains(instanceExtensions[3]);
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY drm path=%d direct_mode=%d acquire_drm=%d\n",
                                 drmMapping ? 1 : 0, contains(instanceExtensions[2]) ? 1 : 0, contains(instanceExtensions[3]) ? 1 : 0);
                }
            }
        }
    }

    static constexpr const char *instanceExtensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME,
        VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME, VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME};

    // Ends the one before. Nothing made from that one may be left.
    void openInstance(const VkApplicationInfo *application)
    {
        ready_direct_vulkan_close(&binding);
        VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = application;
        static constexpr const char *window[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        info.enabledExtensionCount = monitorOnly ? 0 : drmMapping ? 4 : 2;
        info.ppEnabledExtensionNames = apple ? window : instanceExtensions;
        ReadyDirectVulkanSelector selector = {backend.vendor_id, backend.device_id, nullptr};
        check(ready_direct_vulkan_open_with_info(symbol<PFN_vkGetInstanceProcAddr>(loader, "vkGetInstanceProcAddr"),
                                                backend.icd_resolver, &selector, &info, nullptr, &binding), "Vulkan instance");
    }

    template<typename Fn> Fn instance(const char *name) const
    {
        return require(reinterpret_cast<Fn>(binding.get_instance_proc_addr(binding.instance, name)), name);
    }

    std::vector<ready_display_state> monitors(bool ddcci = false) const
    {
        std::vector<ready_display_state> result(16);
        const auto count = state(result.data(), unsigned(result.size()), ddcci);
        result.resize(std::min<size_t>(count, result.size()));
        return result;
    }

    // HDMI has no link status in DRM: only its receiver knows whether it is awake
    // and shows the mode. DisplayPort is never asked here.
    void askReceivers(std::vector<ready_display_state> &outputs) const
    {
        if (std::none_of(outputs.begin(), outputs.end(), [](const auto &o) { return o.kind == READY_DISPLAY_KIND_HDMI; })) return;
        const auto receivers = monitors();
        for (auto &output : outputs) {
            const auto match = std::find_if(receivers.begin(), receivers.end(), [&](const auto &r) { return !std::strcmp(r.name, output.name); });
            if (output.kind != READY_DISPLAY_KIND_HDMI || match == receivers.end()) continue;
            output.awake = match->awake;
            output.locked = match->locked;
        }
    }

    // As ready_kms_status_v1(): 0 gone, 1 not showing the mode, 2 showing it.
    int outputStatus(const ReadyKmsOutput *output, const char *name, bool refresh) const
    {
        const int status = kmsStatus(output, refresh);
        if (status != 2 || !kmsScrambled || !kmsScrambled(output)) return status;
        std::vector<ready_display_state> hdmi(1);
        hdmi[0].kind = READY_DISPLAY_KIND_HDMI;
        hdmi[0].awake = hdmi[0].locked = -1;
        std::strncpy(hdmi[0].name, name, sizeof(hdmi[0].name) - 1);
        askReceivers(hdmi);
        return !hdmi[0].awake ? 0 : hdmi[0].awake == 1 && !hdmi[0].locked ? 1 : 2;
    }

    static void reportLink(const char *phase, const ready_display_state &value)
    {
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY link phase=%s outputs=%d name=%s awake=%d signal=%d lock=%d power=%d input=%d %s\n",
                     phase, value.connected, value.name, value.awake, value.signal, value.locked,
                     value.power_mode, value.input, value.detail);
    }

    ready_display_state link(const char *phase, bool log, uint32_t id = 0, bool ddcci = false) const
    {
        const auto values = monitors(ddcci);
        const auto match = std::find_if(values.begin(), values.end(), [id](const auto &value) { return !id || value.id == id; });
        ready_display_state result = {};
        if (match != values.end()) result = *match;
        else result.awake = result.signal = result.locked = result.power_mode = result.input = -1;
        if (log) reportLink(phase, result);
        return result;
    }

};

#define INST(name) runtime.instance<PFN_##name>(#name)
#define DEV(name) proc<PFN_##name>(#name)

struct DisplaySettings {
    QString connector = qEnvironmentVariable("READY_DISPLAY_CONNECTOR");
    QByteArray mode = qgetenv("READY_DISPLAY_MODE");
    bool savedMode = qEnvironmentVariableIntValue("READY_DISPLAY_SAVED_MODE") == 1;
    double scale = qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCALE").toDouble();
};

static std::optional<DisplaySettings> wantedSettings(const QByteArray &base64)
{
    const auto json = QJsonDocument::fromJson(QByteArray::fromBase64(base64)).object();
    DisplaySettings wanted;
    wanted.connector = json.value("connector").toString();
    wanted.mode = json.value("mode").toString().toLatin1();
    wanted.savedMode = false;
    wanted.scale = json.value("scale").toDouble();
    if (!readyInterfaceScale(wanted.scale) || wanted.connector.size() > 512 || wanted.mode.size() > 48 ||
        wanted.mode.contains('\0') || wanted.connector.contains(QChar::Null)) return std::nullopt;
    return wanted;
}

// A name of ready_kms_connectors_v1(). NVIDIA's display swapchain has names of
// its own, such as "Monitor (HDMI-0)", which only discoverWSI() can find.
static bool drmOutputName(const QString &name)
{
    for (const auto prefix : {QLatin1String("DP-"), QLatin1String("HDMI-A-"), QLatin1String("DVI-D-"), QLatin1String("DVI-I-")}) {
        bool number = false;
        if (name.startsWith(prefix) && name.mid(prefix.size()).toUInt(&number) && number) return true;
    }
    return false;
}

// An HDMI monitor in standby or on another input keeps its connector.
static bool outputAvailable(const ready_display_state &state, bool drm)
{
    if (!drm) return ready_display_receiver_awake(&state) != 0;
    return state.connected && (state.kind != READY_DISPLAY_KIND_HDMI || state.awake);
}

#include "ReadyLinuxMacPicture.inc"

struct Output {
    const Runtime &runtime;
    DisplaySettings settings;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDisplayKHR drmDisplay = VK_NULL_HANDLE;
    VkExtent2D extent = {};
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr resolve = nullptr;
    VkQueue render = VK_NULL_HANDLE, present = VK_NULL_HANDLE;
    VkQueue hudQueue = VK_NULL_HANDLE;
    uint32_t hudQueueIndex = 0;
    std::mutex hudLock;
    uint32_t family = 0;
    uint32_t linkID = 0;
    bool displayPort = false;
    bool compressionSampled = false;
    bool drmEvents = false;
    bool canObserveDrm() const
    {
        return runtime.drmMapping && runtime.kmsModes && runtime.openKmsMode && runtime.kmsApi.loaded() &&
            runtime.kmsGeneration && runtime.kmsConnectors && runtime.kmsStatus &&
            ready_direct_vulkan_vendor_supported(runtime.backend.vendor_id) &&
            (settings.connector.isEmpty() || drmOutputName(settings.connector)) &&
            qEnvironmentVariable("READY_DISPLAY_LIBRARY_OUTPUT") != QStringLiteral("wsi") &&
            !qEnvironmentVariableIsSet("READY_DISPLAY_AUX_DIAGNOSTICS");
    }

    // Called on the display worker only. DRM connector IDs must never be
    // passed to NVIDIA RM, whose display IDs are single-bit masks.
    void reportCompression(const char *phase) const
    {
        if (!displayPort || drmEvents) return;
        const auto vendor = runtime.backend.vendor_id;
        const bool nvidia = vendor == READY_DIRECT_VULKAN_NVIDIA_VENDOR && runtime.compressionDP;
        const bool amd = vendor == READY_DIRECT_VULKAN_AMD_VENDOR && runtime.drmCompressionDP &&
            qEnvironmentVariableIsSet("READY_DISPLAY_AUX_DIAGNOSTICS");
        if (!nvidia && !amd) return;
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY DP sample=%s mode=%ux%u@%u\n",
                     phase, modeWidth, modeHeight, refreshMilliHz);
        if (amd) runtime.drmCompressionDP(connectorName.constData());
        else runtime.compressionDP(linkID);
    }

    ready_display_state receiver{};
    ready_display_state sampleLink(const char *phase, bool log) const
    {
        if (!displayPort || runtime.backend.vendor_id != READY_DIRECT_VULKAN_NVIDIA_VENDOR || !runtime.probeDP)
            return runtime.link(phase, log, linkID);
        auto current = receiver;
        runtime.probeDP(&current);
        if (log) Runtime::reportLink(phase, current);
        return current;
    }
    uint32_t refreshMilliHz = 0;
    QByteArray connectorName;
    // The library itself presents through Ready's KMS output: dma-buf images,
    // atomic commits and fences on the DRM device, the same path the game's
    // frames take. A driver whose own display swapchain bypasses DRM (NVIDIA
    // flips through NVKMS) then leaves the CRTC in Ready's hands for the game.
    bool kmsMode = false;
    ReadyKmsOutput libraryKms = {};
    ReadyKmsPresenter *libraryPresenter = nullptr;
    ReadyKmsSwapchain *libraryChain = nullptr;
    uint32_t modeWidth = 0, modeHeight = 0;
    bool libraryNeedsFrame = false;
    const ReadyResidentDisplayClient *client = nullptr;

    void notify(const QByteArray &message) const
    {
        const QByteArray line = "READY_DISPLAY_LIBRARY " + message;
        if (client) client->receive(client->owner, line.constData());
        else std::puts(line.constData());
    }
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence acquireFence = VK_NULL_HANDLE, transferFence = VK_NULL_HANDLE;
    VkImage testTarget = VK_NULL_HANDLE;
    std::unique_ptr<ReadyLinuxFeatures> linuxFeatures;
    std::unique_ptr<ReadyLinuxMacPicture> mac; // on the Mac's own GPU
    bool stream = false, compressed = false;
    const bool localLibrary = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LOCAL") == 1;
    ReadyPyroWaveFeatures *codecFeatures = nullptr;
    void *streamContext = nullptr;
    QByteArray streamGeneration;
    VkExtent2D streamExtent{1920, 1080};
    uint32_t streamHz = 60;
    VkQueue compute = VK_NULL_HANDLE;
    uint32_t computeFamily = VK_QUEUE_FAMILY_IGNORED;
    // For a title that has this device to itself: its copies then run beside its drawing.
    bool wantCopy = false;
    const ReadyLinuxVulkan::Application *uploadGuest = nullptr;
    VkQueue copy = VK_NULL_HANDLE;
    uint32_t copyFamily = VK_QUEUE_FAMILY_IGNORED;
    ReadyLinuxMailbox mailbox;
    ReadyLinuxImageRead encoderRead;
    std::unique_ptr<QTimer> selection;
    VkResult streamError = VK_SUCCESS;
    uint64_t deferredSelections = 0;

    // Whether frames can wait here for their turn, so that the ones replaced meanwhile are never
    // encoded. In Automatic the game decides frame by frame (newestOnly).
    bool preEncode() const {
        const auto p = ready_presentation_policy();
        const bool automatic = p.mode == READY_MODE_AUTO && runtime.streamMode;
        return runtime.selectFrame && compressed && (p.mode == READY_MODE_MAILBOX || automatic) &&
            p.async_mode != READY_ASYNC_OFF && p.flight != 1 &&
            qgetenv("READY_LINUX_PREENCODE") != "0";
    }
    bool newestOnly() const {
        return ready_presentation_policy().mode == READY_MODE_MAILBOX || offeredMode == VK_PRESENT_MODE_MAILBOX_KHR;
    }

    // Timer, WSI callbacks and all queue submissions share the Qt owner.
    // The WSI retains the latest candidate. A selected image additionally
    // remains leased until the fence worker finishes its Vulkan read.
    VkResult selectLatest(bool flush) {
        if (!mailbox.pending.image || streamError) return streamError;
        const auto now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const auto wait = mailbox.delay(now);
        if (!flush && wait) {
            if (!selection->isActive()) selection->start(int((wait + 999999) / 1000000));
            return VK_SUCCESS;
        }
        const auto next = mailbox.pending;
        const bool allowDeferral = !flush && now - next.entered < mailbox.interval;
        const auto status = runtime.selectFrame(streamContext, next.image, next.format, next.extent,
                                                next.entered, &encoderRead, allowDeferral);
        if (allowDeferral && status == VK_NOT_READY) {
            // New offers can replace this image immediately. A one-shot
            // deadline guarantees progress if this is the last still frame.
            ++deferredSelections;
            if (!selection->isActive())
                selection->start(int((mailbox.interval - (now - next.entered) + 999999) / 1000000));
            return VK_SUCCESS;
        }
        selection->stop();
        mailbox.take(now);
        streamError = status;
        return status;
    }

    // The mode of the frames that follow, as the game's WSI decided it (ReadyLinuxVulkan::presentMode).
    VkPresentModeKHR offeredMode = VK_PRESENT_MODE_FIFO_KHR;
    void streamMode(VkPresentModeKHR mode) {
        if (!streamContext || !runtime.streamMode || mode == offeredMode) return;
        if (selection) selectLatest(true); // the frame that waits was offered with the old mode
        offeredMode = mode;
        runtime.streamMode(streamContext, mode);
    }

    VkResult offer(VkImage image, VkFormat format, VkExtent2D extent) {
        if (image) streamMode(ReadyLinuxVulkan::presentMode());
        if (!selection) return runtime.streamApi->present(streamContext, image, format, extent);
        if (!image) {
            const auto prior = selectLatest(true);
            const auto result = runtime.streamApi->present(streamContext, image, format, extent);
            return prior ? prior : result;
        }
        if (streamError) return streamError;
        const auto entered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (compute && runtime.markFrame && linuxFeatures->v12.timelineSemaphore) {
            streamError = runtime.markFrame(streamContext);
            if (streamError) return streamError;
        }
        // VSync on, or low latency: every frame goes on at once.
        if (!newestOnly()) return runtime.streamApi->present(streamContext, image, format, extent);
        mailbox.offer({image, format, extent, entered});
        return selectLatest(false);
    }

    void *titleCounters = nullptr;
    std::mutex flipLock; // titleCounters, for the port's threads
    bool titleSampler = false;
    QByteArray hudFile;

    int startCounters(const char *path, const char *layers, bool sensors) {
        if (!runtime.statsApi || titleCounters || (stream && !streamContext)) return ENOTSUP;
        if (!stream && layers) hudFile = layers;
        if (port) runtime.portApi->hud(port, hudFile.constData());
        std::lock_guard guard(flipLock);
        titleCounters = runtime.statsApi->begin(streamContext, path, refreshMilliHz);
        if (!titleCounters) { hudFile.clear(); return EIO; }
        titleSampler = sensors && runtime.startTitleSampler && runtime.stopTitleSampler && runtime.startTitleSampler(path);
        std::fprintf(stderr, "READY_LINUX_STATS active=1 stream=%d gpu_sampler=%d\n", stream, titleSampler);
        return 0;
    }

    void markTitleQueue() {
        if (!titleCounters || !runtime.gpuClock) return;
        const auto &binding = runtime.binding;
        runtime.gpuClock(titleCounters, binding.instance, binding.physical_device, device, family, render,
                         binding.get_instance_proc_addr, resolve);
    }

    void recordAccepted(VkExtent2D extent) {
        if (titleCounters) runtime.statsApi->accepted(titleCounters, extent);
    }

    VkResult accepted(VkResult result, VkImage image, VkExtent2D extent) {
        if (!result && image) recordAccepted(extent);
        return result;
    }

    void closeStream() {
        if (selection) {
            encoderRead.setResume({});
            selection.reset();
            std::fprintf(stderr, "READY_LINUX_MAILBOX offered=%llu selected=%llu replaced=%llu cancelled=%d status=%d deferred=%llu\n",
                         (unsigned long long)mailbox.offered, (unsigned long long)mailbox.selected,
                         (unsigned long long)mailbox.replaced, mailbox.pending.image != VK_NULL_HANDLE, int(streamError),
                         (unsigned long long)deferredSelections);
            deferredSelections = 0;
            mailbox = {};
            streamError = VK_SUCCESS;
        }
        if (titleSampler) runtime.stopTitleSampler();
        titleSampler = false;
        {
            std::lock_guard guard(flipLock);
            if (titleCounters) {
                for (const auto &entry : linuxPlanes)
                    if (!entry.second.index) runtime.statsApi->observe(nullptr, entry.second.chain);
                runtime.statsApi->end(titleCounters);
            }
            titleCounters = nullptr;
        }
        hudFile.clear();
        if (streamContext) runtime.streamApi->destroy(streamContext);
        streamContext = nullptr;
        offeredMode = VK_PRESENT_MODE_FIFO_KHR; // a new stream starts as FIFO
        streamGeneration.clear();
    }

    int bindStream(const QByteArray &id, void *target, uint32_t rate, uint32_t chroma) {
        if (!stream || !linuxFeatures || !runtime.streamApi || !device || !render ||
            rate > 100000 || (chroma != 444 && chroma != 420)) return EINVAL;
        if (target) {
            if (streamContext) return EBUSY;
            ReadyPyroWaveNative native{};
            native.gipa = runtime.binding.get_instance_proc_addr;
            native.instance = runtime.binding.instance;
            native.physical = runtime.binding.physical_device;
            native.device = device;
            native.features = codecFeatures;
            native.queue = native.graphics_queue = render;
            native.queue_family = native.graphics_family = family;
            native.queue_type = VK_QUEUE_GRAPHICS_BIT;
            native.device_extensions = linuxFeatures->deviceNames.data();
            native.device_extension_count = uint32_t(linuxFeatures->deviceNames.size());
            if (compute) {
                native.queue = compute;
                native.queue_family = computeFamily;
                native.queue_index = computeFamily == family ? 1 : 0;
                native.queue_type = VK_QUEUE_COMPUTE_BIT;
            }
            streamContext = runtime.streamApi->create(&native, target, streamHz, compressed);
            if (!streamContext && compute) {
                std::fprintf(stderr, "READY_LINUX_COMPUTE fallback=codec\n");
                compute = VK_NULL_HANDLE;
                computeFamily = VK_QUEUE_FAMILY_IGNORED;
                native.queue = render;
                native.queue_family = family;
                native.queue_index = 0;
                native.queue_type = VK_QUEUE_GRAPHICS_BIT;
                streamContext = runtime.streamApi->create(&native, target, streamHz, compressed);
            }
            if (!streamContext) return ENOTSUP;
            offeredMode = VK_PRESENT_MODE_FIFO_KHR;
            if (preEncode()) {
                mailbox.interval = (1000000000ull + streamHz / 2) / streamHz;
                selection = std::make_unique<QTimer>();
                selection->setSingleShot(true);
                selection->setTimerType(Qt::PreciseTimer);
                QObject::connect(selection.get(), &QTimer::timeout, selection.get(), [this]{ selectLatest(false); });
                encoderRead.setResume([this] {
                    QMetaObject::invokeMethod(selection.get(), [this] {
                        if (mailbox.pending.image) selectLatest(false);
                    }, Qt::QueuedConnection);
                });
            }
            std::fprintf(stderr, "READY_LINUX_COMPUTE active=%d render_family=%u encode_family=%u preencode=%d hz=%u\n",
                         bool(compute), family, native.queue_family, bool(selection), streamHz);
            streamGeneration = id;
        }
        if (!streamContext || streamGeneration != id) return ENODEV;
        runtime.streamApi->configure(streamContext, rate, chroma);
        std::fprintf(stderr, "READY_LINUX_STREAM settings transport=%s preset=%s requested_mbps=%u custom_chroma=%u\n",
                     compressed ? "pyrowave" : "framebuffer", rate ? "custom" : "auto", rate, chroma);
        return 0;
    }
    VkDeviceMemory testMemory = VK_NULL_HANDLE;
    VkBuffer screenshotBuffer = VK_NULL_HANDLE;
    VkDeviceMemory screenshotMemory = VK_NULL_HANDLE;
    QString screenshotPath;
    bool screenshotSaved = false;
    std::vector<VkImage> images;
    std::vector<VkSemaphore> available;
    bool acquired = false;
    bool firstFrame = true;
    bool queuedDisplayWork = false;
    bool drmEventsStopped = false;
    QByteArray capabilities;
    uint32_t index = 0;

    Output(const Runtime &runtime, const QString &screenshotPath)
        : runtime(runtime), screenshotPath(screenshotPath) {}

    void stopDrmEvents()
    {
        if (!drmDisplay || !queuedDisplayWork || drmEventsStopped) return;
        const VkResult status = INST(vkReleaseDisplayEXT)(runtime.binding.physical_device, drmDisplay);
        drmEventsStopped = status == VK_SUCCESS;
        if (!drmEventsStopped)
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY release DRM display=%d\n", status);
    }

    ~Output()
    {
        mac.reset(); // its thread counts for the stream's statistics
        closeStream();
        if (codecFeatures) runtime.streamApi->release(codecFeatures);
        if (port) runtime.portApi->destroy(port); // before the device, whose images it has
        if (device) {
            // Complete our render submissions. Retiring the swapchain releases
            // the display driver's outstanding presentation before device idle.
            if (render != present && render) DEV(vkQueueWaitIdle)(render);
            if (libraryChain) { DEV(vkDeviceWaitIdle)(device); runtime.kmsApi.destroySwapchain(libraryChain); libraryChain = nullptr; }
            stopDrmEvents();
            if (swapchain) DEV(vkDestroySwapchainKHR)(device, swapchain, nullptr);
            DEV(vkDeviceWaitIdle)(device);
            if (acquireFence) DEV(vkDestroyFence)(device, acquireFence, nullptr);
            if (transferFence) DEV(vkDestroyFence)(device, transferFence, nullptr);
            for (auto sem : available) DEV(vkDestroySemaphore)(device, sem, nullptr);
            if (pool) DEV(vkDestroyCommandPool)(device, pool, nullptr);
            if (testTarget) DEV(vkDestroyImage)(device, testTarget, nullptr);
            if (testMemory) DEV(vkFreeMemory)(device, testMemory, nullptr);
            if (screenshotBuffer) DEV(vkDestroyBuffer)(device, screenshotBuffer, nullptr);
            if (screenshotMemory) DEV(vkFreeMemory)(device, screenshotMemory, nullptr);
            ready_upload_release_device(device);
            DEV(vkDestroyDevice)(device, nullptr);
        }
        if (libraryPresenter) runtime.kmsApi.destroyPresenter(libraryPresenter);
        if (libraryKms.close) libraryKms.close(libraryKms.context);
        if (surface) INST(vkDestroySurfaceKHR)(runtime.binding.instance, surface, nullptr);
    }

    template<typename Fn> Fn proc(const char *name) const
    {
        return require(reinterpret_cast<Fn>(resolve(device, name)), name);
    }

    std::vector<const char *> supported(std::vector<const char *> names) const
    {
        uint32_t count = 0;
        const auto enumerate = INST(vkEnumerateDeviceExtensionProperties);
        check(enumerate(runtime.binding.physical_device, nullptr, &count, nullptr), "count device extensions");
        std::vector<VkExtensionProperties> available(count);
        check(enumerate(runtime.binding.physical_device, nullptr, &count, available.data()), "list device extensions");
        names.erase(std::remove_if(names.begin(), names.end(), [&](const char *name) {
            return std::none_of(available.begin(), available.end(), [name](const auto &e) { return !std::strcmp(e.extensionName, name); });
        }), names.end());
        return names;
    }

    bool deviceCanExportScanout() const
    {
        uint32_t count = 0;
        const auto enumerate = INST(vkEnumerateDeviceExtensionProperties);
        if (enumerate(runtime.binding.physical_device, nullptr, &count, nullptr) != VK_SUCCESS || !count) return false;
        std::vector<VkExtensionProperties> available(count);
        if (enumerate(runtime.binding.physical_device, nullptr, &count, available.data()) != VK_SUCCESS) return false;
        available.resize(count);
        for (const char *name : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                 VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME}) {
            if (std::none_of(available.begin(), available.end(), [name](const auto &entry) {
                    return !std::strcmp(entry.extensionName, name);
                })) return false;
        }
        return true;
    }

    // Vulkan display lookup alone does not guarantee dma-buf export.
    // Keep an empty inventory on the event path until the first hotplug.
    bool useDrmInventory(const std::vector<ready_display_state> &states) const
    {
        if (states.empty()) return true;
        return std::all_of(states.begin(), states.end(), [](const auto &state) {
            return drmOutputName(QString::fromUtf8(state.name));
        }) && deviceCanExportScanout();
    }

    struct Connector {
        VkDisplayKHR display;
        QString name;
        ready_display_state state;
    };

    bool discoverWSI(const std::vector<ready_display_state> &states,
                     std::vector<VkDisplayPropertiesKHR> &displays, std::vector<Connector> &connectors)
    {
        const auto physical = runtime.binding.physical_device;
        uint32_t count = 0;
        auto getDisplays = INST(vkGetPhysicalDeviceDisplayPropertiesKHR);
        check(getDisplays(physical, &count, nullptr), "display count");
        if (!count) {
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY waiting for Vulkan display enumeration\n");
            return false;
        }
        displays.resize(count);
        const auto displayResult = getDisplays(physical, &count, displays.data());
        if (displayResult == VK_INCOMPLETE) return false;
        check(displayResult, "displays");
        displays.resize(count);

        if (displays.size() == 1 && states.size() == 1) {
            const auto &display = displays.front();
            const auto &state = states.front();
            connectors.push_back({display.display, QString::fromUtf8(display.displayName ? display.displayName : state.name), state});
        } else if (runtime.drmMapping) {
            const auto getDrm = INST(vkGetDrmDisplayEXT);
            for (const auto &state : states) {
                uint32_t connectorID = 0;
                const int fd = runtime.openDrmConnector(state.name, &connectorID);
                if (fd < 0) continue;
                VkDisplayKHR display = VK_NULL_HANDLE;
                const VkResult rc = getDrm(physical, fd, connectorID, &display);
                runtime.closeDrm(fd);
                if (rc == VK_SUCCESS && display) connectors.push_back({display, QString::fromUtf8(state.name), state});
            }
        } else if (runtime.nvidiaConnector) {
            for (const auto &display : displays) {
                if (!display.displayName) continue;
                const auto id = runtime.nvidiaConnector(display.displayName);
                if (!id) continue;
                const auto match = std::find_if(states.begin(), states.end(), [id](const auto &state) { return state.id == id; });
                if (match != states.end()) connectors.push_back({display.display, QString::fromUtf8(display.displayName), *match});
            }
        }
        return !connectors.empty();
    }

    // Called only on the serial display worker, before a Qt scene exists.
    bool connect(const std::vector<ready_display_state> &states, bool drm)
    {
        const auto physical = runtime.binding.physical_device;
        std::vector<VkDisplayPropertiesKHR> displays;
        std::vector<Connector> connectors;
        const auto available = [drm](const auto &state) { return outputAvailable(state, drm); };
        // A sleeping DP panel can be present in DRM and absent from
        // VK_KHR_display. Scanout via KMS needs neither a Vulkan display
        // nor a presentation plane. Keep WSI for explicit WSI names.
        const bool direct = runtime.drmMapping && runtime.kmsModes && runtime.openKmsMode &&
            runtime.kmsApi.loaded() && qEnvironmentVariable("READY_DISPLAY_LIBRARY_OUTPUT") != QStringLiteral("wsi") &&
            std::any_of(states.begin(), states.end(), [&](const auto &state) {
                return available(state) && std::strchr(state.name, '-') &&
                    (settings.connector.isEmpty() || settings.connector == QString::fromUtf8(state.name));
            }) && (drm || deviceCanExportScanout());
        if (drm && !direct) return false;
        if (direct) {
            for (const auto &state : states) {
                if (std::strchr(state.name, '-'))
                    connectors.push_back({VK_NULL_HANDLE, QString::fromUtf8(state.name), state});
            }
        } else if (!discoverWSI(states, displays, connectors)) return false;
        if (connectors.empty()) return false;
        const auto &requestedConnector = settings.connector;
        auto selected = std::find_if(connectors.begin(), connectors.end(), [&](const auto &candidate) {
            return requestedConnector.isEmpty() ? available(candidate.state) :
                candidate.name == requestedConnector || QString::fromUtf8(candidate.state.name) == requestedConnector;
        });
        if (selected == connectors.end() || !available(selected->state)) return false;
        Runtime::reportLink("before-modeset", selected->state);
        const auto display = selected->display;
        const auto connector = selected->name;
        connectorName = QByteArray(selected->state.name);
        linkID = selected->state.id;
        receiver = selected->state;
        displayPort = selected->state.kind == READY_DISPLAY_KIND_DISPLAYPORT;
        drmEvents = drm;
        if (!drmEvents && displayPort && runtime.backend.vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR && runtime.wakeDP &&
            !selected->state.signal && !selected->state.locked) {
            const int wake = runtime.wakeDP(linkID);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY DP wake connector=%s result=%d\n",
                         connectorName.constData(), wake);
            if (wake == -2) return false;
            if (wake > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1200));
                const auto check = sampleLink("after-wake", true);
                if (!ready_display_receiver_awake(&check)) return false;
            }
        }
        if (!drmEvents && displayPort && runtime.backend.vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR && runtime.capsDP)
            runtime.capsDP(linkID);
        uint32_t count = 0;
        std::vector<VkDisplayModePropertiesKHR> modes;
        if (direct) {
            uint32_t timings[256][3];
            const int n = runtime.kmsModes(connectorName.constData(), timings, 256);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY DRM connector=%s modes=%d\n", connectorName.constData(), n);
            if (n <= 0 || n > 256) return false;
            for (int i = 0; i < n; ++i)
                modes.push_back({VK_NULL_HANDLE, {{timings[i][0], timings[i][1]}, timings[i][2]}});
        } else {
            const auto getModes = INST(vkGetDisplayModePropertiesKHR);
            count = 0;
            check(getModes(physical, display, &count, nullptr), "mode count");
            if (!count) return false;
            modes.resize(count);
            const auto modeResult = getModes(physical, display, &count, modes.data());
            if (modeResult == VK_INCOMPLETE) return false;
            check(modeResult, "display modes");
            modes.resize(count);
        }
        if (modes.empty()) return false;
        unsigned width = 1920, height = 1080;
        double hz = 60;
        bool exactRefresh = false;
        const char *modePreference = settings.mode.isEmpty() ? nullptr : settings.mode.constData();
        if (const char *mode = modePreference) {
            char trailing = '\0';
            if (std::sscanf(mode, "%ux%u@%lf%c", &width, &height, &hz, &trailing) != 3 || !std::isfinite(hz) || hz <= 0)
                throw std::runtime_error("READY_DISPLAY_MODE expects WxH@Hz");
            exactRefresh = std::strchr(mode, '.') != nullptr;
        }
        if (!modePreference) {
            // The highest rate at the monitor's own resolution, like rk_scanout_native_mode().
            const auto native = modes.front().parameters.visibleRegion;
            uint32_t rate = 0;
            for (const auto &mode : modes) {
                const auto &p = mode.parameters;
                if (p.visibleRegion.width == native.width && p.visibleRegion.height == native.height) rate = std::max(rate, p.refreshRate);
            }
            width = native.width;
            height = native.height;
            hz = rate / 1000.0;
            exactRefresh = true;
        }
        auto chosen = std::find_if(modes.begin(), modes.end(), [&](const auto &mode) {
            const auto &p = mode.parameters;
            return p.visibleRegion.width == width && p.visibleRegion.height == height &&
                (exactRefresh ? std::abs(double(p.refreshRate) - hz * 1000) < 1 : (p.refreshRate + 500) / 1000 == hz);
        });
        if (chosen == modes.end()) {
            // The monitor or its DP input mode may have changed since the
            // selection was saved. Keep the saved preference on disk and
            // use an advertised timing for this session only. A live change
            // or explicit command-line override still requires an exact match.
            if (modePreference && !settings.savedMode) throw OutputUnavailable("requested mode unavailable");
            if (modePreference) {
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY saved mode unavailable, selecting a supported timing\n");
                settings.mode.clear();
            }
            for (auto mode = modes.begin(); mode != modes.end(); ++mode) {
                const auto &p = mode->parameters;
                if (p.visibleRegion.width == width && p.visibleRegion.height == height &&
                    (chosen == modes.end() || p.refreshRate > chosen->parameters.refreshRate)) chosen = mode;
            }
            if (chosen == modes.end()) chosen = std::find_if(modes.begin(), modes.end(), [](const auto &mode) {
                const auto &p = mode.parameters;
                return p.visibleRegion.width == 1920 && p.visibleRegion.height == 1080 &&
                    (p.refreshRate + 500) / 1000 == 60;
            });
            if (chosen == modes.end()) chosen = modes.begin();
            width = chosen->parameters.visibleRegion.width;
            height = chosen->parameters.visibleRegion.height;
        }

        const auto label = [](const VkDisplayModePropertiesKHR &mode) {
            return QStringLiteral("%1x%2@%3").arg(mode.parameters.visibleRegion.width)
                .arg(mode.parameters.visibleRegion.height).arg(mode.parameters.refreshRate / 1000.0, 0, 'f', 3);
        };
        QJsonArray displayModes;
        for (const auto &mode : modes) {
            const auto name = label(mode);
            if (!displayModes.contains(name)) displayModes.append(name);
        }
        QJsonArray connectedNames;
        for (const auto &entry : connectors) {
            if (!connectedNames.contains(entry.name)) connectedNames.append(entry.name);
        }
        // The monitor's own size, from its EDID. Zero when it declares none.
        uint32_t millimeters[2] = {};
        if (!runtime.kmsSize || connectorName.isEmpty() || runtime.kmsSize(connectorName.constData(), &millimeters) < 0) {
            for (const auto &entry : displays)
                if (entry.display == display) {
                    millimeters[0] = entry.physicalDimensions.width;
                    millimeters[1] = entry.physicalDimensions.height;
                }
        }
        const auto inventory = QJsonDocument(QJsonObject{
            {QStringLiteral("connector"), connector}, {QStringLiteral("mode"), label(*chosen)},
            {QStringLiteral("modes"), displayModes}, {QStringLiteral("connectors"), connectedNames},
            {QStringLiteral("millimeters"), QJsonArray{int(millimeters[0]), int(millimeters[1])}}
        }).toJson(QJsonDocument::Compact);
        capabilities = "display-capabilities " + inventory;
        modeWidth = chosen->parameters.visibleRegion.width;
        modeHeight = chosen->parameters.visibleRegion.height;
        kmsMode = direct || (runtime.drmMapping && runtime.openKmsMode && runtime.kmsApi.loaded() && !connectorName.isEmpty() &&
            qEnvironmentVariable("READY_DISPLAY_LIBRARY_OUTPUT") != QStringLiteral("wsi") && deviceCanExportScanout());
        if (kmsMode) {
            refreshMilliHz = chosen->parameters.refreshRate;
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY output=%s mode=%ux%u@%u kms=1\n",
                         qPrintable(connector), width, height, chosen->parameters.refreshRate);
            return true;
        }
        auto getPlanes = INST(vkGetPhysicalDeviceDisplayPlanePropertiesKHR);
        count = 0;
        check(getPlanes(physical, &count, nullptr), "plane count");
        std::vector<VkDisplayPlanePropertiesKHR> planes(count);
        check(getPlanes(physical, &count, planes.data()), "planes");
        auto compatible = INST(vkGetDisplayPlaneSupportedDisplaysKHR);
        bool found = false;
        uint32_t plane = 0;
        for (; plane < count; ++plane) {
            uint32_t n = 0;
            check(compatible(physical, plane, &n, nullptr), "plane display count");
            std::vector<VkDisplayKHR> list(n);
            check(compatible(physical, plane, &n, list.data()), "plane displays");
            if (std::find(list.begin(), list.end(), display) != list.end()) { found = true; break; }
        }
        if (!found) throw std::runtime_error("compatible display plane");
        VkDisplaySurfaceCreateInfoKHR surfaceInfo = {VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR};
        surfaceInfo.displayMode = chosen->displayMode;
        surfaceInfo.planeIndex = plane;
        surfaceInfo.planeStackIndex = planes[plane].currentStackIndex;
        surfaceInfo.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        surfaceInfo.globalAlpha = 1;
        surfaceInfo.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
        surfaceInfo.imageExtent = chosen->parameters.visibleRegion;
        check(INST(vkCreateDisplayPlaneSurfaceKHR)(runtime.binding.instance, &surfaceInfo, nullptr, &surface), "display surface");
        if (runtime.drmMapping && std::any_of(displays.begin(), displays.end(), [display](const auto &entry) {
                return entry.display == display;
            }))
            drmDisplay = display;
        refreshMilliHz = chosen->parameters.refreshRate;

        std::fprintf(stderr, "READY_DISPLAY_LIBRARY output=%s mode=%ux%u@%u plane=%u\n",
                     qPrintable(connector), width, height, chosen->parameters.refreshRate, plane);
        return true;
    }

    // A monitor is optional only for the explicit resident diagnostic. Qt
    // still renders the real library with the owner's device and queue.
    void startTestTarget()
    {
        extent = {1920, 1080};
        format = VK_FORMAT_R8G8B8A8_UNORM;
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = {extent.width, extent.height, 1};
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
#ifdef READY_LIBRARY_PROCESS_TEST
        image.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#endif
        check(DEV(vkCreateImage)(device, &image, nullptr, &testTarget), "offscreen Qt target");
        VkMemoryRequirements needs{};
        DEV(vkGetImageMemoryRequirements)(device, testTarget, &needs);
        VkPhysicalDeviceMemoryProperties types{};
        INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &types);
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        info.allocationSize = needs.size;
        for (; info.memoryTypeIndex < types.memoryTypeCount; ++info.memoryTypeIndex) {
            if ((needs.memoryTypeBits & (1u << info.memoryTypeIndex)) &&
                (types.memoryTypes[info.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
        }
        if (info.memoryTypeIndex == types.memoryTypeCount) throw std::runtime_error("offscreen target memory");
        check(DEV(vkAllocateMemory)(device, &info, nullptr, &testMemory), "allocate offscreen target");
        check(DEV(vkBindImageMemory)(device, testTarget, testMemory, 0), "bind offscreen target");
        images.push_back(testTarget);
    }

    void start(bool offscreen = false)
    {
        const auto physical = runtime.binding.physical_device;
        auto queues = INST(vkGetPhysicalDeviceQueueFamilyProperties);
        uint32_t count = 0;
        queues(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        queues(physical, &count, families.data());
        auto supports = (offscreen || kmsMode || port) ? nullptr : INST(vkGetPhysicalDeviceSurfaceSupportKHR);
        uint32_t requestCount = 0;
        for (uint32_t i = 0; i < count; ++i) {
            VkBool32 yes = VK_FALSE;
            const auto needed = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((families[i].queueFlags & needed) != needed || !families[i].queueCount) continue;
            if (kmsMode || offscreen || port) yes = VK_TRUE;
            else check(supports(physical, i, surface, &yes), "queue surface support");
            if (yes) { family = i; requestCount = std::min(families[i].queueCount, 2u); break; }
        }
        if (!requestCount) throw std::runtime_error("Vulkan graphics/present queue");
        const float priorities[] = {1, 1, 1};
        VkDeviceQueueCreateInfo queue = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue.queueFamilyIndex = family;
        queue.queueCount = requestCount;
        queue.pQueuePriorities = priorities;
        const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
        VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queue;
        deviceInfo.enabledExtensionCount = offscreen ? 0 : kmsMode ? uint32_t(sizeof(extensions) / sizeof(*extensions)) : 1;
        deviceInfo.ppEnabledExtensionNames = extensions;
        std::vector<const char *> wanted;
        if (port) {
            uint32_t offered = 0;
            const auto names = runtime.portApi->extensions(port, &offered);
            wanted = supported({names, names + offered});
            wanted.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            deviceInfo.enabledExtensionCount = uint32_t(wanted.size());
            deviceInfo.ppEnabledExtensionNames = wanted.data();
        }
        if (runtime.apple) {
            deviceInfo.enabledExtensionCount = uint32_t(std::size(ReadyLinuxMacPicture::extensions));
            deviceInfo.ppEnabledExtensionNames = ReadyLinuxMacPicture::extensions;
        }
        const auto libraryDevice = deviceInfo;
        if (linuxFeatures) {
            VkPhysicalDeviceProperties native{};
            INST(vkGetPhysicalDeviceProperties)(physical, &native);
            const auto result = native.apiVersion < VK_API_VERSION_1_3 ? VK_ERROR_FEATURE_NOT_PRESENT :
                linuxFeatures->prepare(physical, INST(vkEnumerateDeviceExtensionProperties),
                                       INST(vkGetPhysicalDeviceFeatures2), deviceInfo);
            if (client && (result == VK_ERROR_FEATURE_NOT_PRESENT || result == VK_ERROR_EXTENSION_NOT_PRESENT)) {
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-features unavailable=%d\n", result);
                deviceInfo = libraryDevice;
                linuxFeatures.reset();
            } else check(result, "Linux Vulkan capabilities");
        }
        if (linuxFeatures) {
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-features dynamic=%u sync2=%u timeline=%u address=%u extensions=%zu\n",
                linuxFeatures->v13.dynamicRendering, linuxFeatures->v13.synchronization2, linuxFeatures->v12.timelineSemaphore,
                linuxFeatures->v12.bufferDeviceAddress, linuxFeatures->extensions.size());
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-vertex divisor=%u zero=%u feedback=%u robust=%u null=%u\n",
                linuxFeatures->divisors.vertexAttributeInstanceRateDivisor, linuxFeatures->divisors.vertexAttributeInstanceRateZeroDivisor,
                linuxFeatures->transform.transformFeedback, linuxFeatures->robustness.robustBufferAccess2,
                linuxFeatures->robustness.nullDescriptor);
        }
        ReadyLinuxMacPicture::Features picture;
        if (runtime.apple) picture.enable(deviceInfo);
        resolve = INST(vkGetDeviceProcAddr);
        const QByteArray transport = client && !runtime.apple ? qgetenv("READY_DISPLAY_LIBRARY_STREAM") : QByteArray();
        compressed = transport == "pyrowave";
        stream = compressed || transport == "framebuffer";
        if (stream) {
            unsigned width = 0, height = 0, hz = 0;
            char tail;
            if (std::sscanf(qgetenv("READY_DISPLAY_LIBRARY_LINUX_STREAM_MODE").constData(),
                            "%ux%u@%u%c", &width, &height, &hz, &tail) != 3 ||
                width < 128 || height < 128 || width > 8192 || height > 8192 ||
                uint64_t(width) * height > 8192u * 4320u || !hz || hz > 1000)
                throw std::invalid_argument("invalid Mac display mode");
            streamExtent = {width, height};
            streamHz = hz;
            if (!runtime.streamApi || !linuxFeatures) throw std::runtime_error("resident stream unavailable");
            if (compressed) {
                codecFeatures = runtime.streamApi->prepare(&deviceInfo, physical,
                    runtime.binding.get_instance_proc_addr, runtime.binding.instance);
                if (!codecFeatures) throw std::runtime_error("PyroWave features unavailable");
            }
        }
        // A compute-only family is independent from Qt and guest graphics.
        // Fall back to the original device request on unsupported hardware.
        VkDeviceQueueCreateInfo requests[3] = {queue, queue, queue};
        const auto request = [&](uint32_t extra) {
            auto &entry = requests[deviceInfo.queueCreateInfoCount++];
            entry.queueFamilyIndex = extra;
            entry.queueCount = 1;
            deviceInfo.pQueueCreateInfos = requests;
        };
        const bool wantCompute = preEncode() && qgetenv("READY_LINUX_ASYNC_COMPUTE") == "1";
        if (wantCompute) {
            for (uint32_t i = 0; i < count; ++i) {
                const auto flags = families[i].queueFlags;
                if (!families[i].queueCount || !(flags & VK_QUEUE_COMPUTE_BIT) || (flags & VK_QUEUE_GRAPHICS_BIT)) continue;
                computeFamily = i;
                request(i);
                break;
            }
            if (computeFamily == VK_QUEUE_FAMILY_IGNORED)
                std::fprintf(stderr, "READY_LINUX_COMPUTE fallback=no-dedicated-family\n");
        }
        if (wantCopy) copyFamily = ReadyLinuxTransfer::copyOnly(families.data(), count);
        if (copyFamily != VK_QUEUE_FAMILY_IGNORED) request(copyFamily);
        if (client && !stream && kmsMode && !offscreen && linuxFeatures && linuxFeatures->v12.timelineSemaphore &&
            runtime.paintHUD && qEnvironmentVariableIntValue("READY_QT_HUD") == 1 && families[family].queueCount > requestCount) {
            hudQueueIndex = requestCount;
            queue.queueCount = requestCount + 1;
        }
        auto createGuest = [&] {
            auto create = INST(vkCreateDevice);
            if (!uploadGuest || !linuxFeatures) return create(physical, &deviceInfo, nullptr, &device);
            return ready_upload_create_device(runtime.binding.instance, runtime.binding.get_instance_proc_addr,
                                              create, physical, &deviceInfo, nullptr, &device,
                                              uploadGuest->engine.c_str(), uploadGuest->api);
        };
        auto created = createGuest();
        if (created != VK_SUCCESS && hudQueueIndex && created != VK_ERROR_DEVICE_LOST) {
            std::fprintf(stderr, "READY_QT_HUD fallback=device result=%d\n", created);
            hudQueueIndex = 0;
            queue.queueCount = requestCount;
            device = VK_NULL_HANDLE;
            created = createGuest();
        }
        if (created != VK_SUCCESS && computeFamily != VK_QUEUE_FAMILY_IGNORED && created != VK_ERROR_DEVICE_LOST) {
            std::fprintf(stderr, "READY_LINUX_COMPUTE fallback=create-device status=%d\n", created);
            computeFamily = VK_QUEUE_FAMILY_IGNORED;
            deviceInfo.queueCreateInfoCount = 1;
            deviceInfo.pQueueCreateInfos = &queue;
            if (copyFamily != VK_QUEUE_FAMILY_IGNORED) request(copyFamily);
            device = VK_NULL_HANDLE;
            created = createGuest();
        }
        if (codecFeatures) runtime.streamApi->restore(codecFeatures, &deviceInfo);
        if (client && !stream && linuxFeatures && (created == VK_ERROR_FEATURE_NOT_PRESENT || created == VK_ERROR_EXTENSION_NOT_PRESENT)) {
            // No logical device was created. Keep the existing OpenPCI
            // acquisition and the ordinary library.
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-device unavailable=%d\n", created);
            deviceInfo = libraryDevice;
            linuxFeatures.reset();
            copyFamily = VK_QUEUE_FAMILY_IGNORED;
            device = VK_NULL_HANDLE;
            created = createGuest();
        }
        if (created != VK_SUCCESS) {
            uint32_t available = 0;
            const auto enumerate = INST(vkEnumerateDeviceExtensionProperties);
            enumerate(physical, nullptr, &available, nullptr);
            std::vector<VkExtensionProperties> properties(available);
            enumerate(physical, nullptr, &available, properties.data());
            for (uint32_t i = 0; i < deviceInfo.enabledExtensionCount; ++i) {
                const bool present = std::any_of(properties.begin(), properties.end(), [&](const auto &entry) {
                    return !std::strcmp(entry.extensionName, deviceInfo.ppEnabledExtensionNames[i]);
                });
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY device extension %s present=%d (of %u)\n",
                             deviceInfo.ppEnabledExtensionNames[i], present ? 1 : 0, available);
            }
            for (const auto &entry : properties)
                if (std::strstr(entry.extensionName, "external") || std::strstr(entry.extensionName, "drm"))
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY device offers %s\n", entry.extensionName);
            VkPhysicalDeviceDrmPropertiesEXT drm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 properties2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm};
            if (const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
                    runtime.binding.get_instance_proc_addr(runtime.binding.instance, "vkGetPhysicalDeviceProperties2"))) {
                query(physical, &properties2);
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY physical drm primary=%d %lld:%lld render=%d %lld:%lld\n",
                             drm.hasPrimary, (long long)drm.primaryMajor, (long long)drm.primaryMinor,
                             drm.hasRender, (long long)drm.renderMajor, (long long)drm.renderMinor);
            }
        }
        check(created, "create device");
        DEV(vkGetDeviceQueue)(device, family, 0, &render);
        if (computeFamily != VK_QUEUE_FAMILY_IGNORED) DEV(vkGetDeviceQueue)(device, computeFamily, 0, &compute);
        if (copyFamily != VK_QUEUE_FAMILY_IGNORED) DEV(vkGetDeviceQueue)(device, copyFamily, 0, &copy);
        DEV(vkGetDeviceQueue)(device, family, requestCount - 1, &present);
        if (hudQueueIndex) DEV(vkGetDeviceQueue)(device, family, hudQueueIndex, &hudQueue);
        if (qEnvironmentVariableIntValue("READY_QT_HUD") == 1)
            std::fprintf(stderr, "READY_QT_HUD queues=%u reserved=%u kms=%d offscreen=%d\n",
                         families[family].queueCount, hudQueueIndex, kmsMode, offscreen);
        if (port || runtime.apple) return;
        if (offscreen) {
            startTestTarget();
            return;
        }
        if (kmsMode) {
            startKms();
            return;
        }

        VkSurfaceCapabilitiesKHR caps = {};
        check(INST(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(physical, surface, &caps), "surface capabilities");
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) throw std::runtime_error("scanout color attachment");
        extent = caps.currentExtent;
        auto getFormats = INST(vkGetPhysicalDeviceSurfaceFormatsKHR);
        count = 0;
        check(getFormats(physical, surface, &count, nullptr), "surface format count");
        std::vector<VkSurfaceFormatKHR> formats(count);
        check(getFormats(physical, surface, &count, formats.data()), "surface formats");
        const auto selected = std::find_if(formats.begin(), formats.end(), [](const auto &value) {
            return value.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
                && (value.format == VK_FORMAT_B8G8R8A8_UNORM || value.format == VK_FORMAT_R8G8B8A8_UNORM);
        });
        if (selected == formats.end()) throw std::runtime_error("display needs an 8-bit SDR format");
        format = selected->format;
        const auto alpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        if (!(caps.supportedCompositeAlpha & alpha)) throw std::runtime_error("display composite alpha");
        VkSwapchainCreateInfoKHR chain = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        chain.surface = surface;
        chain.minImageCount = caps.maxImageCount == 1 ? 1 : std::max(caps.minImageCount, 2u);
        chain.imageFormat = format;
        chain.imageColorSpace = selected->colorSpace;
        chain.imageExtent = extent;
        chain.imageArrayLayers = 1;
        chain.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (!screenshotPath.isEmpty()) {
            if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
                throw std::runtime_error("display cannot capture swapchain image");
            chain.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        chain.preTransform = caps.currentTransform;
        chain.compositeAlpha = alpha;
        chain.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        chain.clipped = VK_TRUE;
        check(DEV(vkCreateSwapchainKHR)(device, &chain, nullptr, &swapchain), "display swapchain");

        const auto getImages = DEV(vkGetSwapchainImagesKHR);
        check(getImages(device, swapchain, &count, nullptr), "image count");
        images.resize(count);
        available.resize(count);
        check(getImages(device, swapchain, &count, images.data()), "swapchain images");
        VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto &sem : available) check(DEV(vkCreateSemaphore)(device, &semaphoreInfo, nullptr, &sem), "present semaphore");
        prepareCommands();
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY swapchain images=%u format=%d dedicated-present=%d\n", count, format, render != present);
    }

    void startKms()
    {
        format = VK_FORMAT_B8G8R8A8_UNORM;
        extent = {modeWidth, modeHeight};
        libraryKms.version = READY_KMS_OUTPUT_VERSION;
        libraryKms.size = sizeof(libraryKms);
        const int opened = runtime.openKmsMode(connectorName.constData(), modeWidth, modeHeight, refreshMilliHz, &libraryKms);
        if (opened) {
            libraryKms = {};
            throw OutputUnavailable("Ready's KMS output is unavailable for this connector");
        }
        libraryPresenter = runtime.kmsApi.createPresenter(&libraryKms);
        if (!libraryPresenter) throw std::runtime_error("KMS presenter");
        VkSwapchainCreateInfoKHR chain = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        chain.minImageCount = 3;
        chain.imageFormat = format;
        chain.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        chain.imageExtent = extent;
        chain.imageArrayLayers = 1;
        chain.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (!screenshotPath.isEmpty()) chain.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        chain.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(runtime.kmsApi.createSwapchain(libraryPresenter, runtime.binding.physical_device, device,
                                             runtime.binding.instance, runtime.binding.get_instance_proc_addr, resolve,
                                             &chain, &libraryChain), "KMS swapchain");
        uint32_t count = 0;
        check(runtime.kmsApi.images(libraryChain, &count, nullptr), "KMS image count");
        images.resize(count);
        check(runtime.kmsApi.images(libraryChain, &count, images.data()), "KMS images");
        prepareCommands();
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY KMS swapchain images=%u format=%d mode=%ux%u@%u\n",
                     count, format, modeWidth, modeHeight, refreshMilliHz);
    }

#include "ReadyLinuxPort.inc"

    struct LinuxPlane {
        ReadyKmsSwapchain *chain; uint32_t index; bool deferred;
        std::shared_ptr<ReadyNativePresentLayers> layers;
    };
    std::map<VkImage, LinuxPlane> linuxPlanes;

    ReadyLinuxVulkan::Scanout linuxScanout(bool requestImmediate, bool &immediate)
    {
        if (!kmsMode || !libraryPresenter || !runtime.kmsApi.presentSelected || !runtime.kmsApi.complete ||
            testTarget || !ready_linux_default_on("READY_DISPLAY_LIBRARY_LINUX_KMS")) return {};
        const auto policy = ready_linux_kms_policy();
        immediate = requestImmediate && runtime.immediateFlip && runtime.kmsApi.setImmediate &&
            !runtime.immediateFlip(&libraryKms, 0, -1);
        return [this, immediate, policy](const VkSwapchainCreateInfoKHR &info, std::vector<VkImage> &frames,
                      ReadyLinuxVulkan::ScanoutAccess &access) -> std::shared_ptr<void> {
            ReadyKmsSwapchain *chain = nullptr;
            const auto &api = runtime.kmsApi;
            auto renderInfo = info;
            if (!hudFile.isEmpty()) renderInfo.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            const auto result = api.createSwapchain(libraryPresenter, runtime.binding.physical_device, device,
                runtime.binding.instance, runtime.binding.get_instance_proc_addr, resolve, &renderInfo, &chain);
            if (result != VK_SUCCESS) {
                std::fprintf(stderr, "READY_LINUX_KMS fallback=%d extent=%ux%u format=%d\n",
                             result, info.imageExtent.width, info.imageExtent.height, info.imageFormat);
                return {};
            }
            // Only the Qt queue owner mutates this registry. Its presenter
            // and DRM connector outlive the session and all its leases.
            std::shared_ptr<void> lease(chain, [this](ReadyKmsSwapchain *old) {
                for (auto it = linuxPlanes.begin(); it != linuxPlanes.end();) {
                    if (it->second.chain == old) it = linuxPlanes.erase(it);
                    else ++it;
                }
                runtime.kmsApi.destroySwapchain(old);
            });
            uint32_t count = info.minImageCount;
            frames.resize(count);
            if (api.images(chain, &count, frames.data()) != VK_SUCCESS || count != frames.size()) return {};
            if (titleCounters) runtime.statsApi->observe(titleCounters, chain);
            if (api.configure) api.configure(chain, immediate ? runtime.immediateFlip : nullptr);
            if (immediate && (info.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR || policy.mode == READY_MODE_IMMEDIATE))
                api.setImmediate(chain, runtime.immediateFlip);
            else if (immediate)
                std::fprintf(stderr, "READY_LINUX_KMS vsync=on fallback=guest-fifo\n");
            const bool deferred = api.releaseImage && ready_linux_defer_scanout(policy, count);
            if (deferred) {
                access.acquire = [this, chain](uint64_t timeout, uint32_t previous, uint32_t &index) {
                    const auto &kms = runtime.kmsApi;
                    // Bound the time spent in a single Qt callback, even when
                    // the caller requests an infinite wait on a lost display.
                    const auto budget = std::min(timeout, UINT64_C(35000000));
                    auto status = kms.acquire(chain, budget, &index);
                    if (status == VK_SUCCESS && index == previous) {
                        // Qt sampled the last image instead of flipping it.
                        // Preserve that texture while acquiring a different one.
                        status = kms.acquire(chain, 0, &index);
                        kms.releaseImage(chain, previous);
                        if (status == VK_NOT_READY && timeout) status = VK_TIMEOUT;
                    }
                    return status;
                };
                access.release = [this, chain](uint32_t index) { runtime.kmsApi.releaseImage(chain, index); };
            }
            std::shared_ptr<ReadyNativePresentLayers> layers;
            if (!hudFile.isEmpty() && runtime.statsApi) {
                VkPhysicalDeviceMemoryProperties memory{};
                INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &memory);
                auto *painter = runtime.statsApi->createLayers(hudFile.constData(), device, resolve, &memory,
                    reinterpret_cast<VkSwapchainKHR>(chain), info.imageFormat, info.imageExtent, family,
                    frames.data(), count);
                if (painter && runtime.bindHUD) runtime.bindHUD(painter, chain);
                if (painter) layers.reset(painter, [this](ReadyNativePresentLayers *p) {
                    std::lock_guard guard(hudLock);
                    runtime.statsApi->destroyLayers(p);
                });
                std::fprintf(stderr, "READY_LINUX_STATS kms_hud=%d\n", int(bool(layers)));
            }
            for (uint32_t i = 0; i < count; ++i) linuxPlanes.emplace(frames[i], LinuxPlane{chain, i, deferred, layers});
            std::fprintf(stderr, "READY_LINUX_KMS registered=%u extent=%ux%u format=%d async=%d\n",
                         count, info.imageExtent.width, info.imageExtent.height, info.imageFormat, deferred);
            return lease;
        };
    }

    // Only the overlay or a non-scanout swapchain needs Qt sampling. Keep
    // the layout promised by Wine on both sides of that operation.
    void linuxSampleLayout(VkImage image, bool sample)
    {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(DEV(vkBeginCommandBuffer)(command, &begin), "begin Linux layout");
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = sample ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
        barrier.dstAccessMask = sample ? VK_ACCESS_SHADER_READ_BIT : 0;
        barrier.oldLayout = sample ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.newLayout = sample ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        DEV(vkCmdPipelineBarrier)(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                  0, 0, nullptr, 0, nullptr, 1, &barrier);
        check(DEV(vkEndCommandBuffer)(command), "end Linux layout");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        check(DEV(vkQueueSubmit)(render, 1, &submit, transferFence), "Linux layout submit");
        check(DEV(vkWaitForFences)(device, 1, &transferFence, VK_TRUE, UINT64_C(500000000)), "Linux layout fence");
        check(DEV(vkResetFences)(device, 1, &transferFence), "reset Linux layout fence");
    }

    void prepareCommands()
    {
        VkFenceCreateInfo fences = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(DEV(vkCreateFence)(device, &fences, nullptr, &acquireFence), "acquire fence");
        check(DEV(vkCreateFence)(device, &fences, nullptr, &transferFence), "render fence");
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        check(DEV(vkCreateCommandPool)(device, &poolInfo, nullptr, &pool), "create Vulkan pool");
        VkCommandBufferAllocateInfo commands = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        commands.commandPool = pool;
        commands.commandBufferCount = 1;
        check(DEV(vkAllocateCommandBuffers)(device, &commands, &command), "presentation command buffer");
        if (!screenshotPath.isEmpty()) prepareScreenshot();
    }

    bool next(bool waitForImage = false)
    {
        if (testTarget) return true;
        if (kmsMode) {
            const VkResult result = runtime.kmsApi.acquire(libraryChain, UINT64_C(35000000), &index);
            if (result == VK_TIMEOUT || result == VK_NOT_READY) return false;
            check(result, "acquire monitor image");
            return true;
        }
        if (!acquired) {
            auto result = DEV(vkAcquireNextImageKHR)(device, swapchain, UINT64_C(35000000), VK_NULL_HANDLE, acquireFence, &index);
            if (result == VK_TIMEOUT || result == VK_NOT_READY) return false;
            check(result, "acquire monitor image");
            acquired = true;
        }
        const auto result = waitForImage ? DEV(vkWaitForFences)(device, 1, &acquireFence, VK_TRUE, UINT64_C(35000000))
                                         : DEV(vkGetFenceStatus)(device, acquireFence);
        if (result == VK_NOT_READY || result == VK_TIMEOUT) return false;
        check(result, "acquire fence status");
        check(DEV(vkResetFences)(device, 1, &acquireFence), "reset acquire fence");
        acquired = false;
        return true;
    }

    // Both endpoints transfer ownership in GENERAL. The local transition
    // is separate, so the two Vulkan instances agree on the handoff layout.
    void prepareScreenshot()
    {
        VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = VkDeviceSize(extent.width) * extent.height * 4;
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(DEV(vkCreateBuffer)(device, &info, nullptr, &screenshotBuffer), "create screenshot buffer");
        VkMemoryRequirements requirements = {};
        DEV(vkGetBufferMemoryRequirements)(device, screenshotBuffer, &requirements);
        VkPhysicalDeviceMemoryProperties props = {};
        INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &props);
        const auto required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t type = 0;
        for (; type < props.memoryTypeCount; ++type) {
            if ((requirements.memoryTypeBits & (1u << type))
                && (props.memoryTypes[type].propertyFlags & required) == required) break;
        }
        if (type == props.memoryTypeCount) throw std::runtime_error("screenshot memory type");
        VkMemoryAllocateInfo allocation = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        check(DEV(vkAllocateMemory)(device, &allocation, nullptr, &screenshotMemory), "allocate screenshot memory");
        check(DEV(vkBindBufferMemory)(device, screenshotBuffer, screenshotMemory, 0), "bind screenshot memory");
    }

    void saveScreenshot()
    {
        void *bytes = nullptr;
        const VkDeviceSize size = VkDeviceSize(extent.width) * extent.height * 4;
        check(DEV(vkMapMemory)(device, screenshotMemory, 0, size, 0, &bytes), "map screenshot memory");
        const auto layout = format == VK_FORMAT_B8G8R8A8_UNORM ? QImage::Format_ARGB32 : QImage::Format_RGBA8888;
        const QImage view(static_cast<const unsigned char *>(bytes), int(extent.width), int(extent.height),
                          qsizetype(extent.width) * 4, layout);
        QSaveFile file(screenshotPath);
        const bool ok = file.open(QIODevice::WriteOnly) && view.save(&file, "PNG") && file.commit();
        DEV(vkUnmapMemory)(device, screenshotMemory);
        if (!ok) throw std::runtime_error("save screenshot");
        screenshotSaved = true;
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY screenshot source=presented-vulkan-image size=%ux%u\n",
                     extent.width, extent.height);
    }

    void flip(unsigned submitted, bool capturePageReady)
    {
        if (testTarget) {
            // The test reuses one image and never presents it to a display.
            check(DEV(vkQueueWaitIdle)(render), "complete offscreen Qt frame");
            firstFrame = false;
            return;
        }
        const bool capture = screenshotBuffer && !screenshotSaved && submitted >= 9 && capturePageReady;
        const auto commands = command;
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(DEV(vkBeginCommandBuffer)(commands, &begin), "begin present transition");
        VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        const VkPipelineStageFlags drawing = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[index];
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (capture) {
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            DEV(vkCmdPipelineBarrier)(commands, drawing,
                                      VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
            VkBufferImageCopy copy = {};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {extent.width, extent.height, 1};
            DEV(vkCmdCopyImageToBuffer)(commands, images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       screenshotBuffer, 1, &copy);
            VkMemoryBarrier readback = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            readback.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            readback.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.dstAccessMask = 0;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            DEV(vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      0, 1, &readback, 0, nullptr, 1, &barrier);
        } else {
            DEV(vkCmdPipelineBarrier)(commands, drawing,
                                      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
        check(DEV(vkEndCommandBuffer)(commands), "end present transition");
        VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        submit.signalSemaphoreCount = kmsMode ? 0 : 1;
        submit.pSignalSemaphores = kmsMode ? nullptr : &available[index];
        check(DEV(vkQueueSubmit)(render, 1, &submit, transferFence), "Vulkan render submit");
        const auto completed = DEV(vkWaitForFences)(device, 1, &transferFence, VK_TRUE, UINT64_C(500000000));
        if (completed == VK_TIMEOUT) throw OutputUnavailable("monitor render fence timed out");
        check(completed, "render completed");
        check(DEV(vkResetFences)(device, 1, &transferFence), "reset render fence");
        if (kmsMode) {
            queuedDisplayWork = true;
            check(runtime.kmsApi.present(libraryChain, present, index), "present display frame");
            if (capture) saveScreenshot();
            if (firstFrame) {
                firstFrame = false;
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY first-frame present=success direct-render-target=1 kms=1\n");
            }
            return;
        }
        VkPresentInfoKHR frame = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        frame.waitSemaphoreCount = 1;
        frame.pWaitSemaphores = &available[index];
        frame.swapchainCount = 1;
        frame.pSwapchains = &swapchain;
        frame.pImageIndices = &index;
        queuedDisplayWork = true;
        check(DEV(vkQueuePresentKHR)(present, &frame), "present display frame");
        if (capture) saveScreenshot();
        if (firstFrame) {
            firstFrame = false;
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY first-frame present=success direct-render-target=1\n");
        }
    }
};

// The Linux guest produces a completed D3D client image in shared memory.
// The resident Qt scene owns the Vulkan texture and the physical output.
class LinuxClientImage final : public QQuickPaintedItem {
public:
    QImage frame;
    void paint(QPainter *painter) override
    {
        painter->drawImage(boundingRect(), frame);
    }
};

#include "ReadyQtHUD.hpp"
#include "ReadyHUDAtlas.hpp"

class Scene {
#ifdef READY_LIBRARY_PROCESS_TEST
    friend struct ReadyLibraryProcessTest;
#endif
    const Runtime &runtime;
    QQmlEngine &engine;
    std::unique_ptr<ReadyQtHUD> hud;
    bool hudUnavailable = false;
    Output &output;
    QVulkanInstance vulkan;
    QQuickRenderControl control;
    // Keep QRhi wrappers alive across image rotation. The output owns the
    // VkImages. The window must release its target before these objects,
    // and all of them must be destroyed before the QRhi in control.
    struct FrameTarget {
        std::unique_ptr<QRhiTexture> color;
        std::unique_ptr<QRhiRenderPassDescriptor> pass;
        std::unique_ptr<QRhiTextureRenderTarget> target;
    };
    std::unique_ptr<QRhiRenderBuffer> depthStencil;
    std::vector<FrameTarget> frameTargets;
    QQuickWindow window{&control};
    // The QML scene lives in the signed client. Only the imported UI
    // plane and the existing game/HUD rendering remain on this device.
    std::unique_ptr<ReadyLibraryPresenter> plane;
    std::unique_ptr<ReadyLibraryProcess> library;
    std::unique_ptr<LinuxClientImage> linuxClient;
    bool linuxTexture = false;
    bool linuxNativeLayout = false;
    unsigned linuxDirectFrames = 0, linuxSampledFrames = 0;
    ReadyKmsSwapchain *linuxDirectChain = nullptr;
    QByteArray linuxLaunch;
    bool linuxFirstFrame = false;
    bool playingOSD = false, syntheticBackdrop = false;
    std::unique_ptr<ReadyGameImageItem> gameImage;
    bool overlayWanted = false;
    bool returningLinux = false, returningNative = false;
    bool dirty = true;
    const QString gameShaders = QFileInfo(QString::fromUtf8(setting("READY_DISPLAY_LIBRARY_SCENE"))).absolutePath();
    const bool hasPerformance = !qEnvironmentVariableIsEmpty("READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL");
    qreal scale = 1;
    QString currentPage;
    const QString screenshotPage = qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCREENSHOT_PAGE");
    const bool screenshotModal = qEnvironmentVariableIsSet("READY_DISPLAY_LIBRARY_SCREENSHOT_MODAL");
    const int screenshotSettle = [] {
        bool valid = false;
        const int time = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_SCREENSHOT_SETTLE_MS", &valid);
        return valid ? std::clamp(time, 0, 10000) : 350;
    }();
    bool modalActive = false;
    QElapsedTimer pageAge;
    unsigned submitted = 0;
    const bool measure = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
    qint64 renderNs = 0, presentNs = 0;
public:
    qint64 takeRenderNs() { return std::exchange(renderNs, 0); }
    qint64 takePresentNs() { return std::exchange(presentNs, 0); }
    bool waitingForLibrary() const { return library->waiting() && !library->unavailable(); }
    bool libraryUnavailable() const { return library->unavailable(); }

    void serviceOverlay()
    {
        if (library->unavailable()) {
            if (overlayWanted) {
                overlayWanted = false;
                if (linuxClient) linuxClient->setOpacity(1);
                if (gameImage) gameImage->setOverlayProgress(0, false);
                input("focus 0");
                std::fprintf(stderr, "READY_LIBRARY_PROCESS overlay=closed reason=client-unavailable\n");
            }
            return;
        }
        if (overlayWanted) library->consume();
    }

    void showLibrary()
    {
        library->configure(!output.localLibrary, syntheticBackdrop, true, false);
    }

    void showLinuxOverlay()
    {
        library->configure(overlayWanted || playingOSD, true, overlayWanted, playingOSD,
                           overlayWanted ? 1.0 : 0.0);
    }

    Scene(const Runtime &runtime, Output &output, QQmlEngine &qml)
        : runtime(runtime), engine(qml), output(output)
    {
        vulkan.setFlags(QVulkanInstance::NoDebugOutputRedirect | QVulkanInstance::NoPortabilityDrivers);
        vulkan.setApiVersion(QVersionNumber(1, 3));
        vulkan.setVkInstance(runtime.binding.instance);
        if (!vulkan.create()) throw std::runtime_error("Qt Vulkan instance adoption");
        const double requestedScale = output.settings.scale;
        if (readyInterfaceScale(requestedScale)) scale = requestedScale;
        window.resize(QSize(int(output.extent.width), int(output.extent.height)) / scale);
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY viewport=%dx%d scale=%.2f\n", window.width(), window.height(), double(scale));
        window.setColor(output.localLibrary ? Qt::black : Qt::transparent);
        window.setVulkanInstance(&vulkan);
        window.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(runtime.binding.physical_device,
                                                                        output.device, int(output.family)));
        plane = std::make_unique<ReadyLibraryPresenter>(window.contentItem());
        plane->setSize(window.size());
        library = std::make_unique<ReadyLibraryProcess>(plane.get(), QSize(output.extent.width, output.extent.height),
            ReadyFrameClock::rate(output.stream ? output.streamHz * 1000 : output.refreshMilliHz), scale,
            [this](const QByteArray &line) { this->output.notify(line); },
            [this] { dirty = true; },
            [this](const QString &next, bool modal) {
                if (currentPage != next || modalActive != modal || !pageAge.isValid()) {
                    currentPage = next;
                    modalActive = modal;
                    pageAge.start();
                }
            });
        if (!control.initialize()) throw std::runtime_error("initialize Qt render control");
        showLibrary();
        if (qEnvironmentVariableIsSet("READY_DISPLAY_LIBRARY_COMPOSITION_TEST")) {
            syntheticBackdrop = true;
            showLibrary();
            gameImage = std::make_unique<SyntheticGameImage>(runtime.binding.physical_device,
                INST(vkGetPhysicalDeviceMemoryProperties), output.device, output.resolve, output.render, output.family);
            gameImage->setParentItem(window.contentItem());
            gameImage->setZ(-1);
            gameImage->setSize(window.size());
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY composition=qt-scene swapchain-target=1 native-vulkan-texture=1\n");
        }
        QObject::connect(&control, &QQuickRenderControl::renderRequested, &window, [this] { dirty = true; });
        QObject::connect(&control, &QQuickRenderControl::sceneChanged, &window, [this] { dirty = true; });
    }

    void endHUD() {
        hud.reset();
        hudUnavailable = false;
    }

    bool updateHUD(const QByteArray &bytes) {
        if (bytes.isEmpty()) {
            if (hud) hud->hide();
            return true;
        }
        if (hudUnavailable || !output.hudQueue || !output.kmsMode || !linuxNativeLayout ||
            output.linuxPlanes.empty()) return false;
        if (overlayWanted) return hud != nullptr;
        if (!hud) {
            auto next = std::make_unique<ReadyQtHUD>(output);
            if (!next->start(engine, gameShaders + "/ReadyPerformanceOSD.qml")) {
                hudUnavailable = true;
                std::fprintf(stderr, "READY_QT_HUD fallback=initialization\n");
                return false;
            }
            hud = std::move(next);
        }
        if (hud->update(bytes, scale)) return true;
        hudUnavailable = true;
        hud->hide();
        std::fprintf(stderr, "READY_QT_HUD fallback=render\n");
        return false;
    }

    ~Scene() {
        endHUD();
        library.reset();
        plane.reset();
        window.setRenderTarget({});
        control.invalidate();
    }

    QQuickRenderTarget renderTarget()
    {
        const QSize size(int(output.extent.width), int(output.extent.height));
        const auto image = output.images[output.index];
        if (!output.kmsMode)
            return QQuickRenderTarget::fromVulkanImage(image, VK_IMAGE_LAYOUT_UNDEFINED, output.format, size);

        // QQuickRenderControl submits a single offscreen frame at a time.
        // Reusing the depth buffer avoids a full-size allocation per frame.
        auto *rhi = control.rhi();
        if (!rhi) throw std::runtime_error("missing Qt rendering device");
        if (!depthStencil) {
            depthStencil.reset(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size, 1));
            if (!depthStencil || !depthStencil->create()) throw std::runtime_error("create library depth buffer");
            frameTargets.resize(output.images.size());
        }
        auto &frame = frameTargets.at(output.index);
        if (!frame.target) {
            const auto format = output.format == VK_FORMAT_B8G8R8A8_UNORM ? QRhiTexture::BGRA8 : QRhiTexture::RGBA8;
            frame.color.reset(rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget));
            if (!frame.color || !frame.color->createFrom({quint64(image), VK_IMAGE_LAYOUT_UNDEFINED}))
                throw std::runtime_error("import library scanout image");
            const QRhiTextureRenderTargetDescription desc(QRhiColorAttachment(frame.color.get()), depthStencil.get());
            frame.target.reset(rhi->newTextureRenderTarget(desc));
            if (!frame.target) throw std::runtime_error("allocate library render target");
            frame.pass.reset(frame.target->newCompatibleRenderPassDescriptor());
            if (!frame.pass) throw std::runtime_error("create library render pass");
            frame.target->setRenderPassDescriptor(frame.pass.get());
            if (!frame.target->create()) throw std::runtime_error("create library render target");
        } else {
            // Output::flip transitioned this image outside QRhi. The next
            // render pass clears its contents after KMS has released it.
            frame.color->setNativeLayout(VK_IMAGE_LAYOUT_UNDEFINED);
        }
        return QQuickRenderTarget::fromRhiRenderTarget(frame.target.get());
    }

    unsigned frames() const { return submitted; }
    void setScale(double value)
    {
        scale = value;
        window.resize(QSize(int(output.extent.width), int(output.extent.height)) / value);
        plane->setSize(window.size());
        library->setScale(scale);
        if (linuxClient) linuxClient->setSize(window.size());
        if (gameImage) gameImage->setSize(window.size());
        dirty = true;
    }
    bool presentingLinux() const { return linuxTexture; }
    bool ownsLinuxScanout() const { return linuxTexture && linuxNativeLayout; }
    bool setLinuxFrame(const QByteArray &launch, const QImage &frame)
    {
        if (!linuxLaunch.isEmpty() && launch != linuxLaunch) return false;
        if (frame.isNull()) {
            if (!linuxClient) return true;
            linuxClient.reset();
            linuxLaunch.clear();
            linuxFirstFrame = false;
            overlayWanted = false;
            showLibrary();
            output.libraryNeedsFrame = true;
            dirty = true;
            return true;
        }
        if (!linuxClient) {
            linuxLaunch = launch;
            linuxClient = std::make_unique<LinuxClientImage>();
            linuxClient->setParentItem(window.contentItem());
            linuxClient->setZ(-1);
            linuxClient->setSize(window.size());
            linuxClient->setOpaquePainting(true);
            showLinuxOverlay();
            linuxFirstFrame = true;
        }
        linuxClient->frame = frame;
        linuxClient->update();
        dirty = true;
        return true;
    }
    VkResult presentLinuxTexture(VkImage image, VkFormat format, VkExtent2D size, bool lost = false, bool nativeLayout = false)
    {
        if (linuxClient) return VK_ERROR_SURFACE_LOST_KHR;
        if (image && lost) return VK_ERROR_SURFACE_LOST_KHR;
        if (!image) {
            if (!linuxTexture) return VK_SUCCESS;
            linuxDirectChain = nullptr;
            gameImage.reset();
            if (linuxNativeLayout) {
                std::fprintf(stderr, "READY_LINUX_KMS direct=%u sampled=%u\n", linuxDirectFrames, linuxSampledFrames);
                linuxDirectFrames = linuxSampledFrames = 0;
                linuxNativeLayout = false;
            }
            linuxTexture = false;
            playingOSD = false;
            overlayWanted = false;
            showLibrary();
            output.libraryNeedsFrame = true;
            dirty = true;
            if (lost)
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-texture released-lost-output frame=%u\n", frames());
            else {
                // DRM CLOSEFB leaves the displayed FB on its plane. Never
                // wait for QML in the guest teardown callback. A later draw
                // can complete the handoff after the client has resumed.
                returningLinux = true;
                returningNative = nativeLayout;
                if (!library->waiting() && !library->unavailable()) draw(true);
            }
            return VK_SUCCESS;
        }
        if (!linuxTexture && gameImage)
            return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
        // Leave the previous Qt texture intact if scanout is still busy.
        const auto plane = output.linuxPlanes.find(image);
        if (overlayWanted) library->consume();
        const bool direct = nativeLayout && (!overlayWanted || library->waiting() || library->unavailable()) &&
                            plane != output.linuxPlanes.end();
        if (!direct && !output.next(true)) return VK_NOT_READY;
        if (!linuxTexture) {
            returningLinux = false;
            gameImage = std::make_unique<ReadyGameImageItem>(gameShaders);
            gameImage->setOverlayProgress(overlayWanted ? 1.f : 0.f, overlayWanted);
            gameImage->setParentItem(window.contentItem());
            gameImage->setZ(-1);
            gameImage->setSize(window.size());
            linuxTexture = true;
            playingOSD = !direct && !nativeLayout && hasPerformance;
            showLinuxOverlay();
            if (playingOSD) output.notify("linux-qt-hud");
        }
        linuxNativeLayout = nativeLayout;
        if (direct) {
            const auto &slot = plane->second;
            // The native acquire already claimed the exact index. Present
            // drains the preceding flip and queues this one with its render
            // fence. Wait for the first image on each handoff before the
            // launcher hides artwork or releases the previous chain.
            const bool handoff = linuxDirectChain != slot.chain;
            // All guest waits have already been submitted on this queue.
            // KMS exports a completion semaphore for all prior work, including
            // this optional native paint. No Qt full-frame composition.
            if (slot.layers) {
                if (hud && hud->active())
                    check(hud->paint(slot.layers.get(), output.render, slot.index), "Qt HUD");
                else check(runtime.statsApi->paint(slot.layers.get(), output.render, slot.index), "Linux HUD");
            }
            if (slot.deferred) {
                check(runtime.kmsApi.present(slot.chain, output.render, slot.index), "Linux KMS submit");
                if (handoff) check(runtime.kmsApi.complete(slot.chain), "Linux KMS handoff");
            } else {
                check(runtime.kmsApi.presentSelected(slot.chain, output.render, slot.index), "Linux KMS flip");
            }
            linuxDirectChain = slot.chain;
            ++linuxDirectFrames;
            if (handoff || linuxDirectFrames % 120 == 0)
                std::fprintf(stderr, "READY_LINUX_KMS %s=%u overlay=0 handoff=%d\n",
                             slot.deferred && !handoff ? "submitted" : "completed", linuxDirectFrames, handoff);
            return VK_SUCCESS;
        }
        linuxDirectChain = nullptr;
        if (nativeLayout) output.linuxSampleLayout(image, true);
        gameImage->setFrameImage(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, format, QSize(size.width, size.height));
        draw(true, true);
        if (nativeLayout) {
            output.linuxSampleLayout(image, false);
            check(runtime.kmsApi.complete(output.libraryChain), "Linux overlay KMS flip");
            if (plane != output.linuxPlanes.end() && plane->second.deferred)
                runtime.kmsApi.releaseImage(plane->second.chain, plane->second.index);
            if (++linuxSampledFrames == 1)
                std::fprintf(stderr, "READY_LINUX_KMS Qt composition overlay=%d\n", overlayWanted);
        }
        if (!gameImage->hasFrameTexture() || gameImage->sampledImageLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            return VK_ERROR_UNKNOWN;
        return VK_SUCCESS;
    }

    void setSyntheticGameActive(bool active)
    {
        if (!gameImage) return;
        gameImage->setVisible(active);
        syntheticBackdrop = active;
        showLibrary();
        dirty = true;
    }

    void setOverlayWanted(bool open)
    {
        if (!linuxClient && !linuxTexture) return;
        overlayWanted = open;
        showLinuxOverlay();
        if (linuxClient) linuxClient->setOpacity(open ? 0.45 : 1.0);
        if (linuxTexture) {
            gameImage->setOverlayProgress(open ? 1.f : 0.f, open);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-texture overlay=%d frame=%u\n", open, frames());
        }
        dirty = true;
    }

    bool draw(bool force, bool acquired = false, bool deferFirstPresent = false)
    {
        QElapsedTimer stage;
        if (measure) stage.start();
        library->consume();
        if (!acquired && !linuxClient && !linuxTexture) {
            if (library->unavailable() || library->waiting()) return false;
        }
        if (!acquired && ((!force && !dirty) || !output.next())) return false;
        dirty = false;
        auto target = renderTarget();
        target.setDevicePixelRatio(scale);
        window.setRenderTarget(target);
        control.polishItems();
        control.beginFrame();
        control.sync();
        if (gameImage) gameImage->recordOverlayBlur(control.commandBuffer());
        control.render();
        control.endFrame();
        const bool settled = pageAge.isValid() && pageAge.elapsed() >= screenshotSettle;
        const bool capturePageReady = (screenshotPage.isEmpty() || (currentPage == screenshotPage && settled))
            && (!screenshotModal || (modalActive && settled));
        if (deferFirstPresent) return true;
        const qint64 rendered = measure ? stage.nsecsElapsed() : 0;
        finishFrame(capturePageReady);
        if (measure) {
            renderNs += rendered;
            presentNs += stage.nsecsElapsed() - rendered;
        }
        return true;
    }

    void finishFrame(bool capturePageReady, bool alreadyPresented = false)
    {
        if (!alreadyPresented) output.flip(submitted, capturePageReady);
        if (returningLinux && !linuxTexture && !linuxClient) {
            if (returningNative) check(runtime.kmsApi.complete(output.libraryChain), "Linux return to library");
            returningLinux = false;
            output.libraryNeedsFrame = false;
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-texture returned-to-library frame=%u\n", submitted + 1);
        }
        if (linuxFirstFrame) {
            linuxFirstFrame = false;
            output.notify("linux-first-frame " + linuxLaunch);
        }
        ++submitted;
    }

    void input(const QByteArray &line)
    {
        if (line.startsWith("overlay ")) {
            const QByteArray mode = line.mid(8).trimmed();
            if (mode == "toggle" || mode == "0" || mode == "1")
                setOverlayWanted(mode == "toggle" ? !overlayWanted : mode == "1");
            return;
        }
        // Only pass the launcher's public input vocabulary. State changes,
        // frame revisions and suspension belong to the presentation owner.
        if (ReadyLibraryProcess::accepts(line)) library->input(line);
    }
};

struct ResidentControl {
    std::function<int(const QByteArray &, void *, uint32_t, uint32_t)> bindStream;
    std::function<int(const QByteArray &, const char *, const char *, bool)> bindStats;
    std::function<int(const QByteArray &, const QByteArray &)> hud;
    std::shared_ptr<std::function<void(const QByteArray &)>> send;
    std::function<bool(const QByteArray &, const QImage &)> present;
    std::function<int(const QByteArray &, const QByteArray &, const ReadyLinuxTitle::SteamLink *)> launchLinux;
    std::function<void(const QByteArray &)> stopLinux;
};

#ifdef READY_RESIDENT_DISPLAY_MODULE
// No GUI objects or Qt scene graph synchronization on the atlas route.
// The session path is only a key in the already-loaded presenter.
namespace {
struct ResidentAtlasWriter {
    void *module = nullptr;
    const ReadyHUDPublisherAPI *api = nullptr;
    void *channel = nullptr;
    ReadyHUDAtlas encoder;
    uint64_t frames = 0, items = 0, elapsed = 0;
    template<class Model> int push(const Model &model, int width, int height, double scale) {
        const auto now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        try {
            const auto scene = encoder.build(model, width, height, scale);
            if (!api->publish(channel, &scene)) return EIO;
            items += scene.count;
            ++frames;
            elapsed += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - now;
            return 0;
        } catch (...) { return EINVAL; }
    }
    ~ResidentAtlasWriter() {
        if (channel) api->end(channel);
        if (module) dlclose(module);
        if (frames)
            std::fprintf(stderr, "READY_HUD_PRODUCER updates=%llu items_per_update=%llu mean_us=%llu\n",
                         (unsigned long long)frames, (unsigned long long)(items / frames),
                         (unsigned long long)(elapsed / frames / 1000));
    }
};
}

extern "C" __attribute__((visibility("default"))) void *ready_resident_atlas_create_v1(const char *key)
{
    const char *path = std::getenv("READY_DISPLAY_LIBRARY_PRESENT");
    if (!path || !key || !QGuiApplication::instance()) return nullptr;
    try {
        auto w = std::make_unique<ResidentAtlasWriter>();
        w->module = dlopen(path, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!w->module) return nullptr;
        auto get = reinterpret_cast<decltype(&ready_native_hud_publisher_v1)>(dlsym(w->module, "ready_native_hud_publisher_v1"));
        if (!get || !(w->api = get()) || !(w->channel = w->api->begin(key))) return nullptr;
        return w.release();
    } catch (...) { return nullptr; }
}

extern "C" __attribute__((visibility("default"))) int ready_resident_atlas_update_v1(
    void *writer, const char *data, size_t count, int width, int height, double scale)
{
    if (!writer || !data || !count || count > 256 * 1024) return EINVAL;
    return static_cast<ResidentAtlasWriter *>(writer)->push(QByteArray::fromRawData(data, qsizetype(count)),
                                                          width, height, scale);
}

extern "C" __attribute__((visibility("default"))) int ready_resident_atlas_update_v2(
    void *writer, const ReadyHUDModel *model, int width, int height, double scale)
{
    if (!writer || !model || model->size != sizeof(ReadyHUDModel)) return EINVAL;
    auto &atlas = *static_cast<ResidentAtlasWriter *>(writer);
    if (!model->labelCount && !width && !height)
        return atlas.api->publish(atlas.channel, nullptr) ? 0 : EIO;
    return atlas.push(*model, width, height, scale);
}

extern "C" __attribute__((visibility("default"))) void ready_resident_atlas_end_v1(void *writer)
{
    delete static_cast<ResidentAtlasWriter *>(writer);
}

// The control and synchronous request buffer are owned by the main thread.
// The session takes a private copy and emits generation-tagged lifecycle events.
extern "C" __attribute__((visibility("default"))) int ready_resident_linux_qt_hud_v1(
    void *control, const char *generation, const void *bytes, size_t count)
{
    if (!control || !generation || std::strlen(generation) != 36 || count > 256 * 1024 ||
        (count && !bytes) || !QCoreApplication::instance() ||
        QThread::currentThread() != QCoreApplication::instance()->thread()) return EINVAL;
    auto &port = *static_cast<ResidentControl *>(control);
    try {
        return port.hud ? port.hud(generation, QByteArray(static_cast<const char *>(bytes), qsizetype(count))) : ENOTSUP;
    } catch (...) { return EIO; }
}

extern "C" __attribute__((visibility("default"))) int ready_resident_linux_stats_v1(
    void *control, const char *generation, const char *path, const char *layers, int sensors)
{
    if (!control || !generation || std::strlen(generation) != 36 || !path || path[0] != '/' ||
        !layers || layers[0] != '/' || !QCoreApplication::instance() ||
        QThread::currentThread() != QCoreApplication::instance()->thread()) return EINVAL;
    auto &port = *static_cast<ResidentControl *>(control);
    try { return port.bindStats ? port.bindStats(generation, path, layers, sensors != 0) : ENOTSUP; }
    catch (...) { return EIO; }
}

extern "C" __attribute__((visibility("default"))) int ready_resident_linux_stream_v1(
    void *control, const char *generation, void *layer, uint32_t rate, uint32_t chroma)
{
    if (!control || !generation || std::strlen(generation) != 36 || !QCoreApplication::instance() ||
        QThread::currentThread() != QCoreApplication::instance()->thread()) return EINVAL;
    auto &port = *static_cast<ResidentControl *>(control);
    try { return port.bindStream ? port.bindStream(generation, layer, rate, chroma) : ENOTSUP; }
    catch (...) { return EIO; }
}

extern "C" __attribute__((visibility("default"))) int ready_resident_linux_start_v1(
    void *control, const char *generation, const void *bytes, size_t count)
{
    if (!control || !generation || std::strlen(generation) != 36 || !bytes || !count || count > 1024 * 1024 ||
        !QCoreApplication::instance() || QThread::currentThread() != QCoreApplication::instance()->thread()) return EINVAL;
    try {
        auto &port = *static_cast<ResidentControl *>(control);
        if (!port.launchLinux) return ENODEV;
        return port.launchLinux(generation, QByteArray::fromRawData(static_cast<const char *>(bytes), qsizetype(count)), nullptr);
    } catch (...) { return EINVAL; }
}

// A diagnostic plan cannot supply the live service pipes. The SDK-verified
// lease enters synchronously through the launcher and is never serialized.
extern "C" __attribute__((visibility("default"))) int ready_resident_linux_steam_start_v1(
    void *control, const char *generation, const void *bytes, size_t count,
    const void *payload, size_t size, int health, int lifetime)
{
    if (!control || !generation || std::strlen(generation) != 36 || !bytes || !count || count > 1024 * 1024 ||
        !payload || !size || size > 65536 || health < 0 || lifetime < 0 ||
        !QCoreApplication::instance() || QThread::currentThread() != QCoreApplication::instance()->thread()) return EINVAL;
    try {
        auto &port = *static_cast<ResidentControl *>(control);
        if (!port.launchLinux) return ENODEV;
        const ReadyLinuxTitle::SteamLink link{
            QByteArray::fromRawData(static_cast<const char *>(payload), qsizetype(size)), health, lifetime};
        return port.launchLinux(generation, QByteArray::fromRawData(static_cast<const char *>(bytes), qsizetype(count)), &link);
    } catch (...) { return EINVAL; }
}

extern "C" __attribute__((visibility("default"))) void ready_resident_linux_stop_v1(
    void *control, const char *generation)
{
    if (!control || !generation || std::strlen(generation) != 36 || !QCoreApplication::instance() ||
        QThread::currentThread() != QCoreApplication::instance()->thread()) return;
    auto &port = *static_cast<ResidentControl *>(control);
    if (port.stopLinux) port.stopLinux(generation);
}

// Synchronous on the Cocoa/Qt main thread. The caller retains the client
// buffer only through this call. A null buffer ends the matching launch.
extern "C" __attribute__((visibility("default"))) int ready_resident_linux_frame_v1(
    void *control, const char *generation, const void *bytes, uint32_t width,
    uint32_t height, uint32_t stride, uint32_t format)
{
    if (!control || !generation || std::strlen(generation) != 36 || !QCoreApplication::instance() ||
        QThread::currentThread() != QCoreApplication::instance()->thread()) return 0;
    try {
        auto &port = *static_cast<ResidentControl *>(control);
        if (!port.present) return 0;
        if (!bytes) return port.present(generation, {});
        if (!width || !height || width > 8192 || height > 8192 || stride < width * 4 ||
            uint64_t(stride) * height > 64 * 1024 * 1024 || (format != 1 && format != 2)) return 0;
        const auto layout = format == 1 ? QImage::Format_RGB32 : QImage::Format_RGBX8888;
        QImage copy = QImage(static_cast<const uchar *>(bytes), int(width), int(height), stride, layout).copy();
        return !copy.isNull() && port.present(generation, copy);
    } catch (...) { return 0; }
}
#endif

#ifdef READY_RESIDENT_DISPLAY_MODULE
#include "ReadyLinuxFamily.inc"
#endif

static int run_display_library(int argc, char **argv, const char *dataRoot = nullptr,
                               ReadyResidentModelOpen openModel = nullptr,
                               ReadyResidentModelClose closeModel = nullptr,
                               const ReadyResidentDisplayClient *client = nullptr)
{
    ready_native_vulkan_environment();
    try {
        // A Vulkan driver can fragment the high address space. Reserve the
        // window without booting Linux. The guest starts after Qt draws.
        if (openModel && qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST") == 1 &&
            !qEnvironmentVariableIsEmpty("READY_DISPLAY_LIBRARY_LINUX_GUEST_TEST")) {
            ReadyLinuxSession::reserve(argv[0]);
            if (qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_LAYOUT_ONLY") == 1) return 0;
        }
        QGuiApplication app(argc, argv);
        app.setQuitOnLastWindowClosed(false);
        // QQuickRenderControl has no window swap loop to advance animations.
        // Tick the thread-local driver on the same clock as the cursor.
        QAnimationDriver animations;
        animations.install();
        QEventLoop embeddedLoop;
        const auto leave = [&](int status) {
            if (client) embeddedLoop.exit(status);
            else app.exit(status);
        };
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
        struct ModelOwner {
            void *handle = nullptr;
            ReadyResidentModelClose close;
            ~ModelOwner() { if (handle && close) close(handle); }
        } projection{nullptr, closeModel};
        std::unique_ptr<char, decltype(&std::free)> model(nullptr, std::free);
        if (openModel) {
            model.reset(openModel(dataRoot, &projection.handle));
            if (!model || !projection.handle) throw std::runtime_error("read resident library");
            setenv("READY_DISPLAY_LIBRARY_MODEL", model.get(), 1);
        }
        Runtime runtime;
        const auto cardOwner = qgetenv("READY_SHARED_OWNER");
        const bool monitorOnly = runtime.monitorOnly = client && cardOwner.startsWith('/') && qEnvironmentVariableIsEmpty("READY_DISPLAY_LIBRARY_STREAM");
        // Keep the original in-process ownership of OpenPCI, the LKL
        // kernel and Vulkan instance. Only monitor I/O changes threads.
        runtime.open();
        ReadyLinuxSession::DisplayWindow linuxWindow;
        if (client) linuxWindow.prepare();
        // Only the optional native game HUD needs a QML engine here.
        // The external library has its own process and graphics device.
        QQmlEngine qml;
        qml.globalObject().setProperty("readyLanguage", QString::fromUtf8(qgetenv("READY_LANGUAGE")));  // ReadyStrings.js
        const QString screenshot = qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCREENSHOT");
        // The driver can deliver a flip event from an earlier output after
        // link recovery. Its swapchain must outlive the reader for that event.
        constexpr unsigned maxRetiredOutputs = 4;
        std::vector<std::unique_ptr<Output>> retiredOutputs;
        retiredOutputs.reserve(maxRetiredOutputs);
        auto output = std::make_unique<Output>(runtime, screenshot);
        output->client = client;
        // Discover the actual adapter once per acquisition. Use the same
        // Linux owner even when this launch has no monitor or game yet.
        char inventory[192] = {};
        if (runtime.sensorProfile && runtime.sensorProfile(inventory, sizeof(inventory))) {
            output->notify(QByteArray("gpu-sensors ") + inventory);
            if (qEnvironmentVariableIntValue("READY_HUD_VERIFY") == 1)
                std::fprintf(stderr, "READY_GPU_INVENTORY %s\n", inventory);
        }
        std::optional<DisplaySettings> requestedSettings, rollbackSettings;
        qint64 configurationDeadline = 0;
        std::unique_ptr<Scene> scene;
        // The helper watches the model's directory, including atomic replaces.
        QElapsedTimer clock;
        clock.start();
        constexpr qint64 receiverSearchMs = 5500;
        constexpr qint64 linkSettleMs = 12000;
        qint64 lastLink = -1000, lastFrame = 0, firstFrame = 0, lockedAt = 0, firstLock = 0;
        qint64 nextOutputProbe = 0;
        qint64 outputStartedAt = 0;
        qint64 candidateDeadline = receiverSearchMs;
        bool visible = false;
        bool testedLoss = false;
        int compositionPhase = -1;
        bool checkCompositionSignal = false;
        bool screenshotRecorded = false;
        bool firstPresentAllowed = false;
        ReadyDisplayLink link;
        ReadyDrmEvents events;
        unsigned recoveryCount = 0;
        const char *duration = std::getenv("READY_DISPLAY_LIBRARY_SECONDS");
        const int runSeconds = duration ? std::max(5, std::atoi(duration)) : 0;
        const bool simulateLoss = qEnvironmentVariableIsSet("READY_DISPLAY_LIBRARY_TEST_LINK_LOSS");
        const bool cycleComposition = qEnvironmentVariableIsSet("READY_DISPLAY_LIBRARY_COMPOSITION_CYCLE");
        const bool skipEmptyCard = qEnvironmentVariableIsSet("READY_DISPLAY_LIBRARY_SKIP_EMPTY_CARD");
        const bool transferTest = (openModel || client) &&
            qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST") == 1;
        const bool embeddedTest = client && transferTest &&
            qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_EMBEDDED_PROBE") == 1;
        const bool offscreenTest = (openModel || embeddedTest) && transferTest &&
            qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST") == 1;
        const bool localLibrary = client && qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LOCAL") == 1;
        const bool macOnly = localLibrary && !qEnvironmentVariableIsEmpty("READY_DISPLAY_LIBRARY_STREAM");
        bool deferredMonitor = localLibrary && !macOnly && !offscreenTest && !monitorOnly;
        const QString guestFixture = openModel && transferTest ?
            qEnvironmentVariable("READY_DISPLAY_LIBRARY_LINUX_GUEST_TEST") : QString();
        QJsonArray titleTests;
        const QString testInputs = openModel && offscreenTest ?
            qEnvironmentVariable("READY_DISPLAY_LIBRARY_LINUX_TITLE_TEST") : QString();
        if (!testInputs.isEmpty()) {
            QFile testFile(testInputs);
            if (!guestFixture.isEmpty() || !testFile.open(QIODevice::ReadOnly) || testFile.size() > 1024 * 1024 ||
                (titleTests = QJsonDocument::fromJson(testFile.readAll()).array()).isEmpty())
                throw std::invalid_argument("invalid Linux title test");
        }
        const bool acceptsLinux = (client || !testInputs.isEmpty()) && ReadyLinuxSession::packaged();
        if (client || acceptsLinux || (!guestFixture.isEmpty() && qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_D3D_TEST")))
            output->linuxFeatures = std::make_unique<ReadyLinuxFeatures>();
        // Qt owns these transitions. Leave the loop running until all
        // Wine threads have returned and retired their queue callbacks.
        enum class LinuxOutput { Active, SurfaceLost, DeviceLost };
        LinuxOutput linuxOutput = LinuxOutput::Active;
        bool drainingLinux = false;
        const auto testLost = !testInputs.isEmpty() && simulateLoss ?
            qgetenv("READY_DISPLAY_LIBRARY_LINUX_LOSS_GENERATION") : QByteArray();
        std::unique_ptr<ReadyLinuxSession> guest;
        unsigned returnedAt = 0;
        bool embeddedIdle = false;
        bool stopRequested = false;
        const auto startLinux = [&](const QByteArray &generation, const QByteArray &request,
                                    const ReadyLinuxTitle::SteamLink *link = nullptr) {
            if (!acceptsLinux || stopRequested || linuxOutput != LinuxOutput::Active || (!scene && !monitorOnly) || (!visible && !offscreenTest && !macOnly) ||
                !output->linuxFeatures) return ENODEV;
            if (guest) return EBUSY;
            auto title = std::make_unique<ReadyLinuxTitle>(generation, request,
                QDir(QCoreApplication::applicationDirPath() + "/.."), link);
            ReadyLinuxTransfer gpu{output->device, output->resolve, output->render, output->family, {}};
            if (output->hudQueue) gpu.hudSubmit = &output->hudLock;
            if (output->selection) {
                gpu.encoderRead = &output->encoderRead;
                gpu.encoderFamily = output->computeFamily;
            }
            INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &gpu.memory);
            // immediate: the output can show a frame before the refresh. The Mac stream
            // can (no display sync) and so can another owner's monitor (ReadyPortPresent
            // falls back to the next refresh by itself); this owner's KMS says so.
            bool immediate = output->stream || monitorOnly;
            if (output->stream && (!output->streamContext || output->streamGeneration != generation)) return ENODEV;
            const auto policy = ready_presentation_policy();
            // requestImmediate: VSync forced off for the game (D3D translators), by the mode chosen in the
            // settings or by the game's own Ready switch. Automatic leaves VSync to the game.
            if (policy.mode) title->requestImmediate = policy.mode == READY_MODE_IMMEDIATE;
            const bool probe = title->requestImmediate || (!policy.mode && ready_low_latency_mode());
            auto scanout = output->stream ? ReadyLinuxVulkan::Scanout{} : monitorOnly ? output->portScanout() :
                output->linuxScanout(probe, immediate);
            if (!output->stream && !monitorOnly && probe)
                std::fprintf(stderr, "READY_LINUX_KMS vsync-request=off immediate-supported=%d\n", immediate);
            guest = std::make_unique<ReadyLinuxSession>(std::move(title), gpu, runtime.binding.instance,
                runtime.binding.get_instance_proc_addr, runtime.binding.physical_device, output->linuxFeatures.get(),
                output->stream ? output->streamExtent : output->extent,
                output->stream ? output->streamHz * 1000 : output->refreshMilliHz,
                [&scene, &output, &linuxOutput, nativeLayout = bool(scanout)](VkImage image, VkFormat format, VkExtent2D size) -> VkResult {
                    // A queued callback runs outside the timer's exception
                    // boundary. Feed the failure back to the same owner.
                    try {
                        // WSI has submitted all guest waits. Stamp the game
                        // queue before any Mailbox choice, encode or HUD work.
                        if (image) output->markTitleQueue();
                        if (output->port) return image ? output->presentPort(image, size) : VK_SUCCESS;
                        if (output->stream) {
                            if (!image) return output->streamContext
                                ? output->offer(image, format, size) : VK_SUCCESS;
                            if (!output->streamContext || linuxOutput != LinuxOutput::Active) return VK_ERROR_SURFACE_LOST_KHR;
                            return output->accepted(output->offer(image, format, size),
                                                    image, size);
                        }
                        return output->accepted(scene->presentLinuxTexture(image, format, size,
                            linuxOutput != LinuxOutput::Active, nativeLayout), image, size);
                    } catch (const OutputUnavailable &) {
                        linuxOutput = LinuxOutput::SurfaceLost;
                        return VK_ERROR_SURFACE_LOST_KHR;
                    } catch (const VulkanFailure &error) {
                        linuxOutput = error.code == VK_ERROR_SURFACE_LOST_KHR || error.code == VK_ERROR_OUT_OF_DATE_KHR
                            ? LinuxOutput::SurfaceLost : LinuxOutput::DeviceLost;
                        return error.code;
                    }
                }, [&output, generation] { output->notify("linux-first-frame " + generation); },
                !testInputs.isEmpty(), embeddedTest && offscreenTest, scanout, immediate, monitorOnly);
            embeddedIdle = false;
            return 0;
        };
        auto finishLinux = [&](int failure) {
            if (!guest || guest->generation().isEmpty()) return;
            const auto generation = guest->generation();
            const int status = failure ? failure : guest->status();
            const auto frames = guest->frames();
            if (scene) scene->endHUD();
            guest.reset();
            output->closeStream();
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-title pid=%d status=%d frames=%u\n", getpid(), status, frames);
            output->notify("linux-exit " + generation + " " + QByteArray::number(status));
        };
        const auto testTransfer = [&] {
            ReadyLinuxTransfer probe{output->device, output->resolve, output->render, output->family, {}};
            INST(vkGetPhysicalDeviceMemoryProperties)(runtime.binding.physical_device, &probe.memory);
            uint32_t word = 0;
            const VkResult status = probe.roundTrip(0x52445931, word);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-transfer pid=%d gpu=%04x:%04x status=%d readback=%08x frame=%u offscreen=%d\n",
                getpid(), runtime.backend.vendor_id, runtime.backend.device_id, int(status), word, scene->frames(), offscreenTest);
            check(status, "Linux bridge GPU readback");
            if (!guestFixture.isEmpty()) {
                VkPhysicalDeviceProperties adapter{};
                INST(vkGetPhysicalDeviceProperties)(runtime.binding.physical_device, &adapter);
                guest = std::make_unique<ReadyLinuxSession>(guestFixture, probe, adapter,
                    runtime.binding.instance, runtime.binding.get_instance_proc_addr, runtime.binding.physical_device,
                    output->extent, output->refreshMilliHz, output->linuxFeatures.get(),
                    [&scene](VkImage image, VkFormat format, VkExtent2D size) {
                        return scene->presentLinuxTexture(image, format, size);
                    }, [&scene](bool open) { scene->setOverlayWanted(open); });
            }
        };
        if (transferTest) {
            const auto links = runtime.monitors(true);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-outputs count=%zu offscreen=%d\n", links.size(), offscreenTest);
            for (const auto &link : links) Runtime::reportLink("linux-probe", link);
        }
        if (monitorOnly) output->startPort();
        else if (offscreenTest || macOnly) {
            output->start(true);
            scene = std::make_unique<Scene>(runtime, *output, qml);
        }
        const auto stopLinuxOutput = [&](LinuxOutput reason) {
            if (!guest || guest->generation().isEmpty()) return false;
            linuxOutput = reason;
            drainingLinux = true;
            if (visible) output->notify("unavailable");
            visible = false;
            if (!guest->finished()) guest->cancel();
            return true;
        };
        bool retirePending = false;
        const auto replaceOutput = [&] {
            linuxOutput = LinuxOutput::Active;
            if (visible) output->notify("unavailable");
            visible = false;
            if (scene && !offscreenTest && !retirePending) {
                // QRhi destruction waits on the device. Drain it on the I/O
                // worker before letting Cocoa tear down the old scene.
                retirePending = true;
                return;
            }
            retirePending = false;
            lastLink = clock.elapsed();
            nextOutputProbe = lastLink + std::min<qint64>(5000, 750 * recoveryCount);
            lastFrame = firstFrame = 0;
            firstPresentAllowed = false;
            link = {};
            events = {};
            scene.reset();
            screenshotRecorded |= output->screenshotSaved;
            auto nextOutput = std::make_unique<Output>(runtime, screenshotRecorded ? QString() : screenshot);
            nextOutput->settings = output->settings;
            if (client || acceptsLinux) nextOutput->linuxFeatures = std::make_unique<ReadyLinuxFeatures>();
            nextOutput->client = client;
            if (output->queuedDisplayWork) {
                if (retiredOutputs.size() == maxRetiredOutputs) {
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY retired output limit reached\n");
                    output->notify("unavailable");
                    leave(1);
                    return;
                }
                // Reset the DRM connector for the next modeset while keeping
                // the old event payloads valid for the restarted reader.
                output->stopDrmEvents();
                retiredOutputs.push_back(std::move(output));
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY retired output count=%zu\n", retiredOutputs.size());
            }
            output = std::move(nextOutput);
            if (offscreenTest) {
                returnedAt = 0;
                output->start(true);
                scene = std::make_unique<Scene>(runtime, *output, qml);
            }
        };
        const auto recover = [&](const char *why) {
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY recover-output count=%u reason=%s\n", ++recoveryCount, why);
            if (stopLinuxOutput(LinuxOutput::SurfaceLost)) return;
            if (guest) {
                // Standalone diagnostics have no session cancellation port.
                guest.reset();
                leave(1);
                return;
            }
            replaceOutput();
        };
        const auto rejectConfiguration = [&] {
            output->settings = *rollbackSettings;
            rollbackSettings.reset();
            output->notify("configuration-rejected");
            replaceOutput();
        };
        const auto fail = [&](const char *reason) {
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY error=%s\n", reason);
            if (stopLinuxOutput(LinuxOutput::DeviceLost)) return;
            output->notify("unavailable");
            leave(1);
        };
        const std::function<void(const QByteArray &)> dispatch = [&](const QByteArray &line) {
            if (line == "quit") { stopRequested = true; return; }
            if (client && line == "start-output") { deferredMonitor = false; return; }
            if (line.startsWith("interface-scale ")) {
                const auto value = line.mid(16).toDouble();
                if (!readyInterfaceScale(value)) return;
                if (requestedSettings) requestedSettings->scale = value;
                if (rollbackSettings) rollbackSettings->scale = value;
                if (output) output->settings.scale = value;
                if (scene) scene->setScale(value);
                return;
            }
            if (client && line.startsWith("configure-output ")) {
                const auto wanted = wantedSettings(line.mid(17));
                if (!wanted || requestedSettings || rollbackSettings || guest || offscreenTest || monitorOnly) {
                    output->notify("configuration-rejected");
                    return;
                }
                // Queue on the owner. Never mutate worker inputs while a
                // connector query, modeset or first presentation is pending.
                requestedSettings = *wanted;
                return;
            }
            if (scene) scene->input(line);
        };
        ResidentControl control;
        struct Registration {
            const ReadyResidentDisplayClient *client;
            ~Registration() {
                if (client) client->connect(client->owner, nullptr, nullptr);
            }
        } registration{client};
        if (client) {
            control.send = std::make_shared<std::function<void(const QByteArray &)>>(dispatch);
            control.hud = [&](const QByteArray &id, const QByteArray &bytes) {
                if (!guest || guest->generation() != id || guest->finished() || stopRequested ||
                    !scene || !output || !output->titleCounters || linuxOutput != LinuxOutput::Active) return int(ENODEV);
                return scene->updateHUD(bytes) ? 0 : int(ENOTSUP);
            };
            control.bindStats = [&](const QByteArray &id, const char *path, const char *layers, bool sensors) {
                if (!guest || guest->generation() != id || guest->finished() || stopRequested) return int(ENODEV);
                return output->startCounters(path, layers, sensors);
            };
            control.bindStream = [&](const QByteArray &id, void *layer, uint32_t rate, uint32_t chroma) {
                if (layer && (guest || stopRequested)) return int(EBUSY);
                return output->bindStream(id, layer, rate, chroma);
            };
            control.launchLinux = [&](const QByteArray &id, const QByteArray &json, const ReadyLinuxTitle::SteamLink *link) {
                try {
                    const int rc = startLinux(id, json, link);
                    if (rc && !guest && output->streamGeneration == id) output->closeStream();
                    return rc;
                } catch (...) {
                    if (!guest && output->streamGeneration == id) output->closeStream();
                    throw;
                }
            };
            control.stopLinux = [&](const QByteArray &id) {
                if (guest && guest->generation() == id) guest->cancel();
            };
            control.present = [&](const QByteArray &generation, const QImage &frame) {
                return visible && scene && !guest && !stopRequested && scene->setLinuxFrame(generation, frame);
            };
            client->connect(client->owner, &control,
                [](void *control, const char *text) {
                    if (!text) return;
                    const std::weak_ptr<std::function<void(const QByteArray &)>> send =
                        static_cast<const ResidentControl *>(control)->send;
                    const QByteArray line(text);
                    QMetaObject::invokeMethod(QCoreApplication::instance(), [send, line] {
                        if (auto active = send.lock()) (*active)(line);
                    }, Qt::QueuedConnection);
                });
        }
        QByteArray buffered;
        bool oversizedInput = false;
        std::unique_ptr<QSocketNotifier> input;
        if (!client) {
            const int flags = fcntl(STDIN_FILENO, F_GETFL);
            if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0)
                throw std::runtime_error("configure display control input");
            input = std::make_unique<QSocketNotifier>(STDIN_FILENO, QSocketNotifier::Read);
        }
        const auto readInput = [&] {
            if (!input || !input->isEnabled()) return;
            char bytes[4096];
            const ssize_t count = read(STDIN_FILENO, bytes, sizeof(bytes));
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
            if (count <= 0) {
                input->setEnabled(false);
                stopRequested = true;
                return;
            }
            buffered.append(bytes, count);
            for (qsizetype end; (end = buffered.indexOf('\n')) >= 0;) {
                if (!oversizedInput && size_t(end) <= ready::library::kControlPayload) dispatch(buffered.first(end));
                oversizedInput = false;
                buffered.remove(0, end + 1);
            }
            if (size_t(buffered.size()) > ready::library::kControlPayload || oversizedInput) {
                oversizedInput = true;
                buffered.clear();
            }
        };
        if (input) QObject::connect(input.get(), &QSocketNotifier::activated, &app, readInput);

        struct DisplayReply {
            enum Kind { Receivers, Retry, Configured, Presented, Link, Bound, Drained } kind;
            std::vector<ready_display_state> states{};
            ready_display_state state{};
            bool drm = false;
            int kmsStatus = 0;
        };
        // Declare after all the resources used by the worker. Commands must
        // finish before their output, instance or OpenPCI owner is destroyed.
        ReadyDisplayIO<DisplayReply> io;
        qint64 ioStarted = 0;
        bool stalled = false;
        const auto launchIO = [&](auto work) {
            ioStarted = clock.elapsed();
            if (!io.start(std::move(work))) throw std::logic_error("display operation overlap");
        };
        ReadyFrameClock cadence;
        uint32_t activeRate = 0;
        const bool frameStats = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
        const int redrawSeconds = frameStats ? std::clamp(qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_REDRAW_SECONDS"), 0, 60) : 0;
        qint64 statsStart = 0;
        unsigned statsTicks = 0;
        unsigned statsFrames = 0;
        const auto tick = [&] {
            try {
                if (animations.isRunning()) animations.advance();
                // Drain commands on the display tick as well. A resident
                // session can keep rendering even when the host notifier
                // misses a wake-up for the launcher pipe.
                readInput();
                std::optional<DisplayReply> response;
                const auto now = clock.elapsed();
                if (io.busy()) {
                    if (!io.finished()) {
                        if (now - ioStarted >= 2500 && !stalled) {
                            stalled = true;
                            std::fprintf(stderr, "READY_DISPLAY_LIBRARY slow driver operation, waiting off main thread\n");
                            if (visible) {
                                visible = false;
                                output->notify("unavailable");
                            }
                        }
                        return;
                    }
                    if (stalled && firstFrame) link.stall(now);
                    stalled = false;
                    response = io.take();
                }
                if (scene) scene->serviceOverlay();
                if (scene && scene->libraryUnavailable() && !guest && !retirePending) {
                    // The helper exhausted its restart budget. Keep a running
                    // title alive and report UI failure separately from Vulkan.
                    std::fprintf(stderr, "READY_LIBRARY_PROCESS unavailable=permanent\n");
                    output->notify("unavailable");
                    leave(1);
                    return;
                }
                if (retirePending) {
                    if (response && response->kind == DisplayReply::Drained) {
                        replaceOutput();
                    } else {
                        launchIO([target = output.get()] {
                            std::lock_guard guard(target->hudLock);
                            const auto wait = target->proc<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
                            const auto status = wait(target->device);
                            std::fprintf(stderr, "READY_DISPLAY_LIBRARY output drain=%d\n", status);
                            return DisplayReply{DisplayReply::Drained};
                        });
                    }
                    return;
                }
                if (stopRequested && !guest) { leave(0); return; }
                if (deferredMonitor) return;
                if (requestedSettings && !stopRequested && !guest) {
                    const auto wanted = *requestedSettings;
                    requestedSettings.reset();
                    if (visible && scene && wanted.mode == output->settings.mode && wanted.connector == output->settings.connector) {
                        output->settings.scale = wanted.scale;
                        if (scene) scene->setScale(wanted.scale);
                        output->notify("configuration-applied");
                    } else if (retiredOutputs.size() + 2 > maxRetiredOutputs) {
                        output->notify("configuration-rejected");
                    } else {
                        rollbackSettings = output->settings;
                        configurationDeadline = now + 20000;
                        output->settings = wanted;
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY configuring output in place pid=%d\n", getpid());
                        replaceOutput();
                        return;
                    }
                }
                if (rollbackSettings && now >= configurationDeadline) {
                    rejectConfiguration();
                    return;
                }
                if (!testedLoss && !testLost.isEmpty() && guest && guest->generation() == testLost && guest->finished()) {
                    testedLoss = true;
                    recover("test surface retired after guest exit");
                }
                if (linuxOutput != LinuxOutput::Active) {
                    if (!drainingLinux) {
                        if (linuxOutput == LinuxOutput::DeviceLost) fail("Linux presentation failed");
                        else recover("Linux surface unavailable");
                        return;
                    }
                    if (!guest->finished()) return;
                    finishLinux(-ENODEV);
                    drainingLinux = false;
                    if (linuxOutput == LinuxOutput::DeviceLost) { leave(1); return; }
                    replaceOutput();
                    return;
                }
                if (guest && guest->finished()) {
                    if (guest->generation().isEmpty()) {
                        guest->verify();
                        guest.reset();
                    } else finishLinux(0);
                    returnedAt = scene ? scene->frames() : 0;
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-resume frame=%u\n", returnedAt);
                }
                if (monitorOnly) {
                    // Without a monitor the title starts all the same. It is seen once there is one.
                    if (!visible && (output->portMode() || now >= 8000)) {
                        visible = true;
                        output->notify("linux-mode " + QByteArray::number(output->extent.width) + " " +
                            QByteArray::number(output->extent.height) + " " + QByteArray::number(output->refreshMilliHz));
                        output->notify("visible");
                    }
                    return;
                }
                if (macOnly && !offscreenTest) {
                    if (!visible) {
                        visible = true;
                        output->notify("linux-mode " + QByteArray::number(output->streamExtent.width) + " " +
                            QByteArray::number(output->streamExtent.height) + " " + QByteArray::number(output->streamHz * 1000));
                        output->notify("mac-ready");
                    }
                    return;
                }
                if (offscreenTest) {
                    if (guest && output->stream) return;
                    if (!scene->presentingLinux() && !scene->draw(true)) {
                        if (scene->waitingForLibrary()) return;
                        throw std::runtime_error("offscreen library stalled");
                    }
                    if (scene->frames() == 1) {
                        testTransfer();
                        if (testedLoss) std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-resume frame=1 offscreen=1\n");
                    }
                    if (embeddedTest) {
                        // Only the debug AppKit client launches these plans.
                        // No physical display lock or fullscreen notification.
                        if (!guest && !embeddedIdle && scene->frames() >= returnedAt + 5) {
                            embeddedIdle = true;
                            output->notify("linux-mode " + QByteArray::number(output->extent.width) + " " +
                                QByteArray::number(output->extent.height) + " 60000");
                            output->notify("linux-offscreen-ready");
                        }
                        if (!guest && runSeconds && now > runSeconds * 1000LL) leave(1);
                        return;
                    }
                    if (!guest && !titleTests.isEmpty() && scene->frames() >= returnedAt + 5) {
                        const auto entry = titleTests.takeAt(0).toObject();
                        if (startLinux(entry["generation"].toString().toLatin1(), QJsonDocument(entry).toJson(QJsonDocument::Compact)))
                            throw std::runtime_error("resident Linux title start rejected");
                    }
                    if (!guest && titleTests.isEmpty() && scene->frames() >= std::max(120u, returnedAt + 5)) {
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY offscreen frames-rendered=%u\n", scene->frames());
                        leave(0);
                    }
                    return;
                }
                // Poll once per tick. No display driver query or future wait on
                // Cocoa, and no Qt rendering into a target being configured.
                if (response) {
                    auto &reply = *response;
                    lastLink = now;
                    if (reply.kind == DisplayReply::Receivers) {
                        const auto it = std::find_if(reply.states.begin(), reply.states.end(),
                            [&](const auto &state) { return outputAvailable(state, reply.drm); });
                        const bool found = it != reply.states.end();
                        if (link.stableReceiver(found ? it->id : 0, found, now, reply.drm)) {
                            candidateDeadline = now + receiverSearchMs + linkSettleMs;
                            launchIO([target = output.get(), states = std::move(reply.states), drm = reply.drm] {
                                if (!target->connect(states, drm)) return DisplayReply{DisplayReply::Retry};
                                target->start();
                                return DisplayReply{DisplayReply::Configured};
                            });
                            return;
                        }
                    } else if (reply.kind == DisplayReply::Retry) {
                        link = {};
                        nextOutputProbe = now + 1000;
                    } else if (reply.kind == DisplayReply::Configured) {
                        scene = std::make_unique<Scene>(runtime, *output, qml);
                        if (cycleComposition) scene->setSyntheticGameActive(false);
                        outputStartedAt = now;
                        lastLink = now - 550;
                    } else if (reply.kind == DisplayReply::Presented) {
                        scene->finishFrame(false, true);
                        firstFrame = lastFrame = now;
                        // KMS reads cached properties after the first commit.
                        // Preserve the training delay only for direct AUX reads.
                        if (!output->drmEvents && output->displayPort && runtime.backend.vendor_id == READY_DIRECT_VULKAN_NVIDIA_VENDOR) {
                            nextOutputProbe = now + 3000;
                            candidateDeadline = nextOutputProbe + linkSettleMs;
                        }
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY first submission complete\n");
                    } else if (reply.kind == DisplayReply::Bound) {
                        // A slow bind invalidated the last lock samples. Let
                        // the receiver settle again before capturing input.
                        if (!link.attached()) return;
                        if (!firstLock && transferTest) testTransfer();
                        if (!firstLock) firstLock = now;
                        lockedAt = now;
                        visible = true;
                        output->notify(output->capabilities);
                        output->notify("visible");
                        if (rollbackSettings) {
                            rollbackSettings.reset();
                            output->notify("configuration-applied");
                        }
                        if (client) {
                            const auto size = output->stream ? output->streamExtent : output->extent;
                            const auto refresh = output->stream ? output->streamHz * 1000 : output->refreshMilliHz;
                            output->notify("linux-mode " + QByteArray::number(size.width) + " " +
                                QByteArray::number(size.height) + " " + QByteArray::number(refresh));
                        }
                    } else if (reply.kind == DisplayReply::Link) {
                        const auto &state = reply.state;
                        const bool awake = reply.drm ? reply.kmsStatus > 0 : ready_display_receiver_awake(&state);
                        const bool locked = reply.drm ? reply.kmsStatus == 2 : awake && state.signal == 1 && state.locked == 1;
                        if (!firstFrame) {
                            firstPresentAllowed = awake;
                            if (!awake && now - outputStartedAt >= linkSettleMs)
                                throw OutputUnavailable("receiver disappeared before modeset");
                        } else {
                            const bool wasSuspended = link.suspended();
                            const auto action = link.sample(now, awake, locked);
                            if (wasSuspended == locked) {
                                if (reply.drm)
                                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY DRM %s status=%d\n",
                                                 locked ? "recovered" : "suspended", reply.kmsStatus);
                                else Runtime::reportLink(locked ? "recovered" : "suspended", state);
                            }
                            if (action == ReadyDisplayLink::Action::Hide && visible) {
                                visible = false;
                                output->notify("unavailable");
                                if (stopLinuxOutput(LinuxOutput::SurfaceLost)) return;
                            }
                            if (action == ReadyDisplayLink::Action::Reconnect) throw OutputUnavailable("receiver needs a fresh mode");
                            if (locked && wasSuspended) output->libraryNeedsFrame = true;
                            if (action == ReadyDisplayLink::Action::Show && !visible) {
                                launchIO([target = output.get()] {
                                    target->reportCompression("stable");
                                    return DisplayReply{DisplayReply::Bound};
                                });
                                return;
                            }
                        }
                    }
                }
                if (skipEmptyCard && !firstLock && now >= candidateDeadline) {
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY candidate GPU did not acquire a stable display link\n");
                    leave(2);
                    return;
                }
                unsigned generation = 0;
                const bool observeDrm = (scene ? output->drmEvents : output->canObserveDrm()) &&
                    runtime.kmsGeneration(&generation) == 0;
                const bool refresh = observeDrm && events.observe(generation, now);
                if (observeDrm && events.settling() && !refresh) return;
                // Hotplug drives normal operation. Occasional cached checks also
                // cover drivers that change link-status without notifying DRM.
                const int interval = link.checkIntervalMs(observeDrm, firstFrame != 0);
                if (now >= nextOutputProbe && (refresh || now - lastLink >= interval)) {
                    if (refresh) {
                        events.consumed();
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY DRM refresh generation=%u\n", generation);
                    }
                    lastLink = now;
                    if (!scene) {
                        launchIO([&runtime, target = output.get(), observeDrm, refresh] {
                            DisplayReply result{DisplayReply::Receivers};
                            if (observeDrm) {
                                result.states.resize(16);
                                const int count = runtime.kmsConnectors(result.states.data(), 16, refresh);
                                if (count < 0 || count > 16) return DisplayReply{DisplayReply::Retry};
                                result.states.resize(count);
                                if (target->useDrmInventory(result.states)) {
                                    runtime.askReceivers(result.states);
                                    result.drm = true;
                                    return result;
                                }
                            }
                            result.states = runtime.monitors(false);
                            // Do not bombard a sleeping DP sink with VCP requests.
                            // AUX already reports lane alignment and link status.
                            if (!result.states.empty() && std::none_of(result.states.begin(), result.states.end(),
                                [](const auto &s) { return s.kind == READY_DISPLAY_KIND_DISPLAYPORT; }))
                                result.states = runtime.monitors(true);
                            return result;
                        });
                    } else {
                        launchIO([target = output.get(), log = !visible && !link.suspended(), submitted = firstFrame != 0, refresh] {
                            DisplayReply result{DisplayReply::Link};
                            if (target->drmEvents) {
                                result.drm = true;
                                result.kmsStatus = target->runtime.outputStatus(&target->libraryKms, target->connectorName.constData(), refresh);
                                if (log || refresh)
                                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY DRM connector=%s scanout=%d refresh=%d\n",
                                        target->connectorName.constData(), result.kmsStatus, refresh);
                                return result;
                            }
                            if (submitted && !target->compressionSampled) {
                                target->compressionSampled = true;
                                target->reportCompression("post-modeset");
                            }
                            result.state = target->sampleLink("receiver", log);
                            return result;
                        });
                    }
                    return;
                }
                if (runSeconds && !firstLock && now > 55000) throw std::runtime_error("monitor did not lock");
                if (runSeconds && firstLock && !guest && (!returnedAt || scene->frames() > returnedAt) &&
                    now > firstLock + runSeconds * 1000LL) { leave(0); return; }
                if (simulateLoss && visible && !testedLoss && now - lockedAt > 2500) {
                    testedLoss = true;
                    throw OutputUnavailable("synthetic link-loss test");
                }
                if (cycleComposition && visible && scene) {
                    const int phase = std::min(4, int((now - lockedAt) / 1700));
                    if (phase != compositionPhase) {
                        compositionPhase = phase;
                        scene->setSyntheticGameActive(phase % 2 == 1);
                        checkCompositionSignal = true;
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY composition-cycle phase=%d game=%d\n",
                                     phase, phase % 2);
                    }
                }
                if (link.suspended() || now < nextOutputProbe || (firstFrame && !visible)) return;
                if (scene && !firstFrame && firstPresentAllowed) {
                    if (scene->draw(true, false, true)) {
                        launchIO([target = output.get()] {
                            target->flip(0, false);
                            return DisplayReply{DisplayReply::Presented};
                        });
                    } else if (!scene->waitingForLibrary() && now - outputStartedAt >= linkSettleMs) {
                        throw OutputUnavailable("monitor image acquisition timed out");
                    }
                    return;
                }
                if (output->stream && guest) return;
                // A static library is already latched on the monitor. Only
                // explicit capture/lifecycle diagnostics need repeating frames.
                const bool diagnosticRefresh = (transferTest || runSeconds ||
                    (!screenshot.isEmpty() && !output->screenshotSaved)) && now - lastFrame >= 250;
                if (scene && firstFrame && !scene->ownsLinuxScanout() &&
                    scene->draw(output->libraryNeedsFrame || diagnosticRefresh ||
                                (redrawSeconds && now - lockedAt < redrawSeconds * 1000LL))) {
                    if (std::exchange(output->libraryNeedsFrame, false))
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY library-frame-presented=%u\n", scene->frames());
                    if (checkCompositionSignal) {
                        const auto link = runtime.link("composition-cycle", true, output->linkID);
                        if (!link.connected || link.signal != 1 || link.locked != 1)
                            throw std::runtime_error("monitor lost lock during composition handoff");
                        checkCompositionSignal = false;
                    }
                    lastFrame = now;
                    if (!firstFrame) firstFrame = now;
                    if (scene->frames() == 20 || scene->frames() % 120 == 0)
                        std::fprintf(stderr, "READY_DISPLAY_LIBRARY frames-presented=%u\n", scene->frames());
                }
            } catch (const OutputUnavailable &error) {
                if (rollbackSettings) rejectConfiguration();
                else recover(error.what());
            } catch (const VulkanFailure &error) {
                if (rollbackSettings && error.code != VK_ERROR_DEVICE_LOST)
                    rejectConfiguration();
                else if (error.code == VK_ERROR_SURFACE_LOST_KHR || error.code == VK_ERROR_OUT_OF_DATE_KHR)
                    recover(error.what());
                else
                    fail(error.what());
            } catch (const std::exception &error) {
                if (rollbackSettings) rejectConfiguration();
                else fail(error.what());
            }
        };
        QTimer timer;
        timer.setTimerType(Qt::PreciseTimer);
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, &app, [&] {
            tick();
            // The serial worker can still be writing mode data until the
            // scene is bound. Never consult its output during discovery.
            const bool presenting = scene && visible && !link.suspended();
            const uint32_t refresh = presenting ? output->refreshMilliHz : 0;
            const qint64 now = clock.nsecsElapsed();
            if (refresh != activeRate) {
                activeRate = refresh;
                statsStart = 0;
                if (refresh)
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY frame-clock target_millihz=%u\n",
                                 ReadyFrameClock::rate(refresh));
            }
            if (frameStats && presenting && (!statsStart || now - statsStart >= 1000000000LL)) {
                const auto renderNs = scene->takeRenderNs();
                const auto presentNs = scene->takePresentNs();
                if (statsStart) {
                    const auto elapsed = now - statsStart;
                    const auto count = scene->frames() - statsFrames;
                    std::fprintf(stderr, "READY_DISPLAY_LIBRARY cadence target_millihz=%u frames=%u elapsed_us=%lld fps=%.2f ticks=%u render_us=%lld present_us=%lld\n",
                        ReadyFrameClock::rate(refresh), count, static_cast<long long>(elapsed / 1000),
                        double(count) * 1.0e9 / double(elapsed),
                        statsTicks, static_cast<long long>(renderNs / 1000), static_cast<long long>(presentNs / 1000));
                }
                statsTicks = 0;
                statsStart = now;
                statsFrames = scene->frames();
            }
            ++statsTicks;
            timer.start(cadence.nextDelayMs(clock.nsecsElapsed(), refresh));
        });
        timer.start(0);
        int code = client ? embeddedLoop.exec() : app.exec();
        timer.stop();
        finishLinux(-ENODEV);
        guest.reset();
        control = {};
        if (!code && !screenshot.isEmpty() && !screenshotRecorded && !output->screenshotSaved) {
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY error=requested screenshot was not captured\n");
            code = 1;
        }
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY shutdown frames=%u status=%d\n", scene ? scene->frames() : 0, code);
        scene.reset();
        return code;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY error=%s\n", error.what());
        std::puts("READY_DISPLAY_LIBRARY unavailable");
        return 1;
    }
}

#ifdef READY_RESIDENT_DISPLAY_MODULE
// The library when another process owns the card. Ready has no GPU, kernel or
// monitor here: it starts the owner with the library's client, passes input on
// and receives actions. READY_LIBRARY_OWNER and READY_LIBRARY_OWNER_BACKEND name
// the owner's program and driver.
static int run_direct_library(int argc, char **argv, const ReadyResidentDisplayClient *client)
try {
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QEventLoop loop;
    const auto notify = [&](const QByteArray &message) {
        client->receive(client->owner, QByteArray("READY_DISPLAY_LIBRARY " + message).constData());
    };
    DisplaySettings settings;
    if (!readyInterfaceScale(settings.scale)) settings.scale = 1;
    std::optional<DisplaySettings> former; // while the owner is asked for another mode
    QJsonArray offered;
    std::unique_ptr<ReadyLibraryProcess> library;
    bool visible = false, quitting = false, drawing = true;
    QTimer deadline;
    deadline.setSingleShot(true);
    // The owner sets the mode for every program. The library and a game stay.
    const auto answer = [&](bool applied) {
        if (!former) return;
        deadline.stop();
        if (!applied) {
            settings = *former;
            library->setScale(settings.scale);
        }
        former.reset();
        notify(applied ? "configuration-applied" : "configuration-rejected");
    };
    const auto start = [&] {
        qputenv("READY_DISPLAY_CONNECTOR", settings.connector.toUtf8());
        qputenv("READY_DISPLAY_MODE", settings.mode);
        library = std::make_unique<ReadyLibraryProcess>(nullptr, QSize(), 60000, settings.scale, [&](const QByteArray &message) {
            if (message.startsWith("configured ")) return answer(message == "configured 0");
            if (message.startsWith("display-capabilities "))
                offered = QJsonDocument::fromJson(message.mid(21)).object().value("modes").toArray();
            notify(message);
        }, [&] {
            if (quitting || !library) return;
            if (library->unavailable()) {
                notify("unavailable");
                loop.exit(1);
            } else if (!library->waiting() && drawing) {
                if (std::exchange(visible, true)) return;
                notify("visible");
            } else if (library->waiting()) visible = false;
        }, [](const QString &, bool) {});
        library->configure(drawing, false, true, false);
    };
    QObject::connect(&deadline, &QTimer::timeout, &loop, [&] { answer(false); });
    ResidentControl control;
    control.send = std::make_shared<std::function<void(const QByteArray &)>>([&](const QByteArray &line) {
        if (quitting) return;
        if (line == "quit") {
            quitting = true;
            loop.exit(0);
        } else if (line == "library 0" || line == "library 1") {
            drawing = line == "library 1";
            if (library) library->configure(drawing, false, true, false);
        } else if (line.startsWith("interface-scale ")) {
            const auto value = line.mid(16).toDouble();
            if (!readyInterfaceScale(value)) return;
            settings.scale = value;
            if (former) former->scale = value;
            if (library) library->setScale(value);
        } else if (line.startsWith("configure-output ")) {
            const auto wanted = wantedSettings(line.mid(17));
            if (!wanted || former || !library || wanted->connector.contains(QLatin1Char(' '))) return notify("configuration-rejected");
            if (wanted->mode == settings.mode && wanted->connector == settings.connector) {
                settings = *wanted;
                library->setScale(settings.scale);
                return notify("configuration-applied");
            }
            // 119.880 is one exact rate, 120 the first one that rounds to it. No mode is the output's own.
            uint32_t mode[3] = {};
            auto name = wanted->mode;
            if (!name.contains('.'))
                for (const auto &entry : offered) {
                    const auto parts = entry.toString().toLatin1().split('@');
                    if (parts.size() == 2 && name == parts[0] + "@" + QByteArray::number(qRound(parts[1].toDouble()))) { name = entry.toString().toLatin1(); break; }
                }
            if (double hertz = 0; !name.isEmpty()) {
                if (std::sscanf(name.constData(), "%ux%u@%lf", &mode[0], &mode[1], &hertz) != 3) return notify("configuration-rejected");
                mode[2] = uint32_t(std::lround(hertz * 1000));
            }
            former = settings;
            settings = *wanted;
            deadline.start(20000);
            library->setScale(settings.scale);
            library->setOutput(settings.connector.toUtf8(), mode[0], mode[1], mode[2]);
        } else if (library && library->session(line)) { // a game beside the library, and the menu over it
        } else if (library && ReadyLibraryProcess::accepts(line)) library->input(line);
    });
    client->connect(client->owner, &control, [](void *context, const char *text) {
        if (!text) return;
        const std::weak_ptr<std::function<void(const QByteArray &)>> send = static_cast<const ResidentControl *>(context)->send;
        QMetaObject::invokeMethod(QCoreApplication::instance(), [send, line = QByteArray(text)] {
            if (auto active = send.lock()) (*active)(line);
        }, Qt::QueuedConnection);
    });
    start();
    const int status = loop.exec();
    quitting = true;
    deadline.stop();
    library.reset();
    // Whoever comes next opens the same card. Stay until its owner has released it.
    QTimer gone;
    QObject::connect(&gone, &QTimer::timeout, &loop, [&] {
        if (!ready::library::OwnerChannel::children()) loop.exit();
    });
    gone.start(50);
    loop.exec();
    client->connect(client->owner, nullptr, nullptr);
    return status;
} catch (const std::exception &error) {
    std::fprintf(stderr, "READY_DISPLAY_LIBRARY direct error=%s\n", error.what());
    return 1;
}

static void residentQtMessage(QtMsgType, const QMessageLogContext &context, const QString &message)
{
    const QByteArray text = message.toUtf8();
    if (context.category && std::strcmp(context.category, "default"))
        std::fprintf(stderr, "%s: %s\n", context.category, text.constData());
    else
        std::fprintf(stderr, "%s\n", text.constData());
}

// The provisioned executable configures the address layout before loading us.
extern "C" __attribute__((visibility("default"))) int ready_resident_display_run(int argc, char **argv, const char *dataRoot,
                                                                         ReadyResidentModelOpen openModel,
                                                                         ReadyResidentModelClose closeModel)
{
    // Explicit, bounded diagnostic. No Qt scene, store model or Vulkan device.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--kms-modetest")) continue;
        if (i + 2 >= argc) return 64;
        char *end = nullptr;
        const long seconds = std::strtol(argv[i + 2], &end, 10);
        if (!end || *end || seconds < 1 || seconds > 900) return 64;
        const char *path = std::getenv("READY_DISPLAY_LIBRARY_BACKEND");
        if (!path) return 1;
        void *gpu = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!gpu) { std::fprintf(stderr, "READY_MODETEST %s\n", dlerror()); return 1; }
        using Probe = int (*)(const char *, unsigned);
        auto probe = reinterpret_cast<Probe>(dlsym(gpu, "ready_kms_modetest_v1"));
        return probe ? probe(argv[i + 1], unsigned(seconds)) : 1;
    }
    qInstallMessageHandler(residentQtMessage);
    return run_display_library(argc, argv, dataRoot, openModel, closeModel);
}
extern "C" __attribute__((visibility("default"))) int ready_resident_display_embed_v2(
    const char *executable, const char *model, const ReadyResidentDisplayClient *client)
{
    if (!executable || !model || !client || !client->receive || !client->connect || QCoreApplication::instance()) return 1;
    // The host keeps this module mapped. Qt can still log plugin unloads from
    // its static destructors, after the macOS logger's cached state is gone.
    qInstallMessageHandler(residentQtMessage);
    // Qt keeps argv until the instance is destroyed. QApplication is in the main
    // (AppKit) process, so its nested Qt event loop drives the external scene.
    QByteArray program(executable);
    char *arguments[] = {program.data(), nullptr};
    setenv("READY_DISPLAY_LIBRARY_MODEL", model, 1);
    if (!qEnvironmentVariableIsEmpty("READY_LIBRARY_OWNER")) return run_direct_library(1, arguments, client);
    return run_display_library(1, arguments, nullptr, nullptr, nullptr, client);
}
#else
int main(int argc, char **argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, nullptr, _IONBF, 0);
    const int host = ready_prepare_windows_host(argv[0], const_cast<const char *const *>(argv));
    if (host) {
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY host-layout=%d\n", host);
        return 1;
    }
    return run_display_library(argc, argv);
}
#endif
