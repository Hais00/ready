// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "../../LinuxWine/bridge/ReadyLinuxResident.h"
#include "../../LinuxWine/bridge/ReadyLinuxTransfer.hpp"
#include "../../LinuxWine/vulkan/ReadyLinuxVulkan.hpp"
#include "ReadyLinuxTitle.h"
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QEvent>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>
#include <unistd.h>

// The Qt thread is the sole Vulkan queue owner. The guest worker may
// call back from multiple emulated Linux threads.
class ReadyLinuxQueueOwner : public QObject {
    struct Request {
        ReadyLinuxVulkan::QueueWork work;
        int32_t result = VK_ERROR_DEVICE_LOST;
        bool done = false;
    };
    std::mutex lock;
    std::condition_variable changed;
    bool closing = false;
    std::vector<Request *> requests;

    static int wakeEvent()
    {
        static const int type = QEvent::registerEventType();
        return type;
    }

    // One wake per pending batch. Only the type crosses the Qt event
    // queue. The mutex publishes every request and its eventual result.
    void customEvent(QEvent *event) override
    {
        if (event->type() != wakeEvent()) {
            QObject::customEvent(event);
            return;
        }
        std::vector<Request *> pending;
        {
            std::lock_guard<std::mutex> guard(lock);
            pending.swap(requests);
        }
        for (auto *request : pending) {
            try { request->result = request->work(); }
            catch (...) { request->result = VK_ERROR_DEVICE_LOST; }
        }
        {
            std::lock_guard<std::mutex> guard(lock);
            for (auto *request : pending) request->done = true;
        }
        changed.notify_all();
    }

protected:
    int32_t onOwner(ReadyLinuxVulkan::QueueWork work)
    {
        if (QThread::currentThread() == thread()) return work();
        std::unique_lock<std::mutex> guard(lock);
        if (closing) return VK_ERROR_DEVICE_LOST;
        Request request{std::move(work)};
        std::unique_ptr<QEvent> wake;
        if (requests.empty()) {
            const int type = wakeEvent();
            if (type < 0) return VK_ERROR_INITIALIZATION_FAILED;
            wake = std::make_unique<QEvent>(static_cast<QEvent::Type>(type));
        }
        requests.push_back(&request);
        if (wake) QCoreApplication::postEvent(this, wake.release());
        changed.wait(guard, [&request] { return request.done; });
        return request.result;
    }

    // Do not wait on a queued Qt callback after dispatch has stopped.
    void closeQueue()
    {
        {
            std::lock_guard<std::mutex> guard(lock);
            closing = true;
            for (auto *request : requests) request->done = true;
            requests.clear();
        }
        changed.notify_all();
    }
};

// One session per title.
class ReadyLinuxSession final : public ReadyLinuxQueueOwner {
    const ReadyLinuxTransfer gpu;
    const VkPhysicalDeviceProperties adapter;
    std::unique_ptr<ReadyLinuxTitle> title;
    QTemporaryDir home;
    struct Window {
        using Open = void *(*)(const char *, uint32_t, uint32_t, uint32_t);
        using Set = void (*)(void *, int);
        void *view = nullptr;
        Set set = nullptr;
        ~Window() { if (view) set(view, -1); }
    } window;
    std::unique_ptr<ReadyLinuxVulkan> vulkan;
    std::function<std::unique_ptr<ReadyLinuxVulkan>(uint64_t)> makeDevice;
    std::mutex childLock;
    std::map<uint64_t, std::unique_ptr<ReadyLinuxVulkan>> childDevices;
    uint64_t presentingProcess = 0;
    QByteArray rootPath, winePath, homePath, titlePath;
    std::thread worker;
    static constexpr int running = std::numeric_limits<int>::min();
    std::atomic<int> result{running};
    unsigned transfers = 0;
    unsigned queries = 0;
    unsigned presented = 0;
    bool timeClient = false;
    bool overlayTested = false;
    bool resumed = false;
    int direct3D = 0;
    bool mappingLifetime = false;
    std::array<std::chrono::steady_clock::time_point, 120> presentedAt{};

    const bool frameTrace = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_FRAME_TRACE") == 1;
    std::chrono::steady_clock::time_point firstPresentation{};

    void recordPresent(uint64_t process = 0)
    {
        if (frameTrace && title) {
            const auto now = std::chrono::steady_clock::now();
            if (!presented) firstPresentation = now;
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now - firstPresentation).count();
            std::fprintf(stderr, "READY_LINUX_FRAME owner=%d renderer=%u frame=%u elapsed_us=%lld\n",
                         getpid(), process ? uint32_t(process >> 32) : unsigned(getpid()), presented + 1, (long long)us);
        }
        // Only the private test surface measures owner completions. No guest
        // time source and no assumptions about physical scanout or refresh.
        if ((window.view || timeClient) && presented < presentedAt.size())
            presentedAt[presented] = std::chrono::steady_clock::now();
        ++presented;
        if ((window.view || timeClient) && presented == presentedAt.size()) {
            std::array<int64_t, 119> deltas;
            using namespace std::chrono;
            for (size_t i = 0; i < deltas.size(); ++i)
                deltas[i] = duration_cast<microseconds>(presentedAt[i + 1] - presentedAt[i]).count();
            const auto elapsed = duration_cast<microseconds>(presentedAt.back() - presentedAt.front()).count();
            std::sort(deltas.begin(), deltas.end());
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-timing intervals=%zu elapsed_us=%lld p50_us=%lld p90_us=%lld max_us=%lld\n",
                         deltas.size(), (long long)elapsed, (long long)deltas[59], (long long)deltas[107],
                         (long long)deltas.back());
        }
    }

    static int32_t dispatch(void *context, ReadyLinuxMessage *message)
    {
        auto &self = *static_cast<ReadyLinuxSession *>(context);
        if (self.title) return VK_ERROR_FEATURE_NOT_PRESENT;
        return self.onOwner([&self, message] { return self.transfer(*message); });
    }

    static int32_t dispatchVulkan(void *context, ReadyLinuxMessage *message, const ReadyLinuxMemory *memory)
    {
        auto &self = *static_cast<ReadyLinuxSession *>(context);
        return self.vulkan ? self.vulkan->dispatch(*message, *memory) : VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    static int32_t dispatchChild(void *context, uint64_t process, ReadyLinuxMessage *message,
                                 const ReadyLinuxMemory *memory) noexcept
    {
        auto &self = *static_cast<ReadyLinuxSession *>(context);
        if (!self.title || !self.makeDevice || !process || self.title->cancelled()) return VK_ERROR_DEVICE_LOST;
        try {
            ReadyLinuxVulkan *table;
            {
                std::lock_guard<std::mutex> guard(self.childLock);
                auto found = self.childDevices.find(process);
                if (found == self.childDevices.end()) {
                    found = self.childDevices.emplace(process, self.makeDevice(process)).first;
                    std::fprintf(stderr, "READY_LINUX_GRAPHICS owner=%d child=%u linux=%u\n", getpid(),
                                 uint32_t(process >> 32), uint32_t(process));
                }
                table = found->second.get();
            }
            // A wait can release the table lock. Never hold the process
            // registry lock while executing a Vulkan command.
            return table->dispatch(*message, *memory);
        } catch (...) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }

    int32_t transfer(ReadyLinuxMessage &message)
    {
        if (message.operation == READY_LINUX_DEVICE) {
            message.vendor = adapter.vendorID;
            message.device = adapter.deviceID;
            message.apiVersion = adapter.apiVersion;
            std::snprintf(message.name, sizeof(message.name), "%s", adapter.deviceName);
            ++queries;
            return VK_SUCCESS;
        } else if (message.operation == READY_LINUX_TRANSFER) {
            const uint32_t input = message.value;
            message.value = 0;
            const auto status = gpu.roundTrip(input, message.value);
            if (status == VK_SUCCESS) ++transfers;
            return status;
        }
        return VK_ERROR_VALIDATION_FAILED_EXT;
    }

    void runFixture(ReadyLinuxResidentRun enter)
    {
        std::vector<const char *> env = {"HOME=/home", "PATH=/usr/bin:/bin", "WINEPREFIX=/home/prefix",
                                         "WINE_HOST_PAGE_SIZE=4096", "WINEDEBUG=-all",
                                         "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d",
                                         READY_LINUX_WINE_CTYPE};
        if (vulkan) env.push_back("LD_LIBRARY_PATH=/game");
        if (window.view) env.push_back("WINE_OBELISK_SOCKET=/home/wsd.sock");
        const char *win[] = {"/opt/wine/bin/wine", "Z:\\game\\transfer.exe"};
        const char *elf[] = {"/game/workers"};
        const char *exitWorkers[] = {"/game/exit-workers"};
        const char *missing[] = {"/game/absent-image"};
        const auto launch = [&](const char *name, const char *const *argv, uint32_t argc, int expected) {
            const ReadyLinuxLaunch call{sizeof(call), argc, uint32_t(env.size()), 0, rootPath.constData(),
                winePath.constData(), homePath.constData(), titlePath.constData(), argv, env.data(), this, dispatch,
                vulkan ? dispatchVulkan : nullptr};
            const int status = enter(&call);
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-guest pid=%d image=%s status=%d\n", getpid(), name, status);
            return status == expected;
        };
        if (window.view) {
            const char *setup[] = {"/opt/wine/bin/wine", "reg", "add", "HKCU\\Software\\Wine\\Drivers",
                                   "/v", "Graphics", "/t", "REG_SZ", "/d", "obelisk", "/f"};
            if (!launch("window", setup, std::size(setup), 0)) { result.store(1); return; }
        }
        if (direct3D) {
            env[5] = direct3D == 12 ? "WINEDLLOVERRIDES=dxgi,d3d12,d3d12core=n;mscoree,mshtml=d;winemenubuilder.exe=d"
                                    : "WINEDLLOVERRIDES=dxgi,d3d11=n;mscoree,mshtml=d;winemenubuilder.exe=d";
            env.push_back("DXVK_CONFIG=dxgi.hideNvidiaGpu = False; dxgi.hideNvkGpu = False; dxgi.hideAmdGpu = False; dxgi.hideIntelGpu = False");
            env.push_back("DXVK_LOG_PATH=Z:\\home");
            env.push_back("DXVK_LOG_LEVEL=info");
            const char *d3d11[] = {"/opt/wine/bin/wine", "Z:\\home\\direct11.exe", "two words", "a$b"};
            const char *d3d12[] = {"/opt/wine/bin/wine", "Z:\\home\\direct12.exe"};
            if (direct3D == 12) {
                env.push_back("VKD3D_DEBUG=info");
                env.push_back("VKD3D_SHADER_CACHE_PATH=Z:\\home");
            }
            const bool ok = direct3D == 12 ? launch("d3d12", d3d12, std::size(d3d12), 0)
                                           : launch("d3d11", d3d11, std::size(d3d11), 0);
            for (const auto &name : QDir(home.path()).entryList({"direct11_*.log", "direct12_*.log"}, QDir::Files)) {
                QFile log(home.filePath(name));
                if (log.open(QIODevice::ReadOnly)) {
                    if (log.size() > 16384) log.seek(log.size() - 16384);
                    for (const auto &line : log.readAll().split('\n')) {
                        if (line.contains("DXVK:") || line.contains("Device:") || line.startsWith("err:") ||
                            line.startsWith("warn:"))
                            std::fprintf(stderr, "READY_LINUX_D3D %.256s\n", line.constData());
                    }
                }
            }
            result.store(ok ? 0 : 1);
            return;
        }
        const char *triangle[] = {"/opt/wine/bin/wine", window.view ? "Z:\\game\\present.exe" : "Z:\\game\\triangle.exe"};
        const char *mapping[] = {"/game/mapping-lifetime"};
        if (mappingLifetime && !launch("mapping-lifetime", mapping, 1, 0)) { result.store(1); return; }
        const bool ok = vulkan ? launch("triangle", triangle, 2, 39) :
            launch("win64", win, 2, 37) && launch("linux-workers", elf, 1, 38) &&
            launch("exit-workers", exitWorkers, 1, 0) &&
            launch("missing", missing, 1, -ENOEXEC) && launch("win64-again", win, 2, 37);
        result.store(ok ? 0 : 1);
    }

public:
    static void *load(const QDir &contents)
    {
        const auto runtime = contents.filePath("Resources/ReadySupport/LinuxWine");
        const auto module = contents.filePath("Frameworks/libReadyLinuxResident.dylib");
        QFile receipt(runtime + "/runtime.json");
        QFile file(module);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (getpagesize() != 4096 || !receipt.open(QIODevice::ReadOnly) ||
            QFileInfo(module).isSymLink() || !file.open(QIODevice::ReadOnly) || !hash.addData(&file))
            throw std::runtime_error("invalid Linux probe or runtime");
        const auto record = QJsonDocument::fromJson(receipt.readAll()).object()["residentModule"].toObject();
        if (record["signedSHA256"].toString().toLatin1() != hash.result().toHex() ||
            record["resident"].toObject()["abi"].toInt() != 2)
            throw std::runtime_error("Linux resident module receipt mismatch");
        // LKD has process-lifetime state and atexit handlers. Never dlclose it.
        static void *handle = dlopen(QFile::encodeName(module).constData(), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
        if (!handle) throw std::runtime_error("Linux resident module unavailable");
        return handle;
    }

    static bool packaged()
    {
        const QDir contents(QCoreApplication::applicationDirPath() + "/..");
        return QFileInfo(contents.filePath("Frameworks/libReadyLinuxResident.dylib")).isFile() &&
               QFileInfo(contents.filePath("Resources/ReadySupport/LinuxWine/vulkan/libvulkan.so.1")).isFile();
    }

    class DisplayWindow {
        ReadyLinuxDisplayWindow held = nullptr;
    public:
        DisplayWindow() = default;
        DisplayWindow(const DisplayWindow &) = delete;
        DisplayWindow &operator=(const DisplayWindow &) = delete;
        void prepare() noexcept {
            // A late macOS mapping can split the Linux range before a
            // later launch. Keep only the inaccessible address reservation.
            // Failure of an optional module must leave the library available.
            int status = -ENOTSUP;
            try {
                if (!ReadyLinuxSession::packaged()) return;
                const QDir contents(QCoreApplication::applicationDirPath() + "/..");
                auto fn = reinterpret_cast<ReadyLinuxDisplayWindow>(
                    dlsym(ReadyLinuxSession::load(contents), "ready_linux_display_window_v1"));
                if (fn && !(status = fn(1))) held = fn;
            } catch (...) { status = -EIO; }
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-address hold=%d status=%d\n", held != nullptr, status);
        }
        ~DisplayWindow() {
            if (held) std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-address hold=0 status=%d\n", held(0));
        }
    };

    static void reserve(const char *executable)
    {
        const QDir contents(QFileInfo(QFile::decodeName(executable)).canonicalPath() + "/..");
        auto prepare = reinterpret_cast<ReadyLinuxResidentReserve>(dlsym(load(contents), "ready_linux_guest_reserve_v2"));
        if (!prepare) throw std::runtime_error("Linux guest reservation entry point unavailable");
        if (const int status = prepare())
            throw std::runtime_error("Linux guest address range unavailable, status " + std::to_string(status));
    }

    ReadyLinuxSession(const QString &fixture, const ReadyLinuxTransfer &transfer, const VkPhysicalDeviceProperties &properties,
                    VkInstance instance, PFN_vkGetInstanceProcAddr resolve, VkPhysicalDevice physical,
                    VkExtent2D extent, uint32_t refresh, const ReadyLinuxFeatures *features, ReadyLinuxVulkan::Present frame,
                    std::function<void(bool)> overlay)
        : gpu(transfer), adapter(properties)
    {
        const QDir contents(QCoreApplication::applicationDirPath() + "/..");
        const auto runtime = contents.filePath("Resources/ReadySupport/LinuxWine");
        if (!home.isValid() || !QDir::isAbsolutePath(fixture) ||
            !QFileInfo(fixture + "/workers").isExecutable() || !QFileInfo(fixture + "/transfer.exe").isFile() ||
            QFileInfo(fixture + "/absent-image").exists())
            throw std::runtime_error("invalid Linux probe directory");
        rootPath = QFile::encodeName(runtime + "/rootfs");
        winePath = QFile::encodeName(runtime + "/wine");
        homePath = QFile::encodeName(QFileInfo(home.path()).canonicalFilePath());
        titlePath = QFile::encodeName(fixture);
        direct3D = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_D3D_TEST");
        if (direct3D) {
            const auto windows = contents.filePath("Resources/Engine/windows");
            const QString program = QStringLiteral("direct%1.exe").arg(direct3D);
            if (!features || (direct3D != 11 && direct3D != 12) ||
                !QFile::copy(fixture + "/" + program, home.filePath(program)) ||
                !QFile::copy(windows + "/dxvk/x64/dxgi.dll", home.filePath("dxgi.dll")) ||
                (direct3D == 11 && !QFile::copy(windows + "/dxvk/x64/d3d11.dll", home.filePath("d3d11.dll"))) ||
                (direct3D == 12 && (!QFile::copy(windows + "/vkd3d-proton/x64/d3d12.dll", home.filePath("d3d12.dll")) ||
                                    !QFile::copy(windows + "/vkd3d-proton/x64/d3d12core.dll", home.filePath("d3d12core.dll")))))
                throw std::runtime_error("unavailable Linux Direct3D fixture");
        }
        if (qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_VULKAN_TEST") == 1) {
            mappingLifetime = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_MAP_TEST") == 1;
            if (mappingLifetime && (direct3D || !QFileInfo(fixture + "/mapping-lifetime").isExecutable()))
                throw std::runtime_error("invalid Vulkan memory fixture");
            if (!QFileInfo(fixture + "/triangle.exe").isFile() || !QFileInfo(fixture + "/libvulkan.so.1").isFile())
                throw std::runtime_error("missing Vulkan guest fixtures");
            ReadyLinuxVulkan::Present show;
            if (qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_LINUX_PRESENT_TEST") == 1) {
                if (!QFileInfo(fixture + "/present.exe").isFile()) throw std::runtime_error("missing WSI fixture");
                auto open = reinterpret_cast<Window::Open>(dlsym(RTLD_DEFAULT, "ready_resident_linux_window_open_v1"));
                window.set = reinterpret_cast<Window::Set>(dlsym(RTLD_DEFAULT, "ready_resident_linux_window_state_v1"));
                if (!open || !window.set || !(window.view = open(homePath.constData(), extent.width, extent.height,
                                                                  refresh ? (refresh + 500) / 1000 : 60)))
                    throw std::runtime_error("Linux input endpoint unavailable");
                show = [this, frame, overlay](VkImage image, VkFormat format, VkExtent2D size) {
                    if (image && (presented == 30 || presented == 90)) {
                        const bool showMenu = presented == 30;
                        overlay(showMenu);
                        window.set(window.view, int(showMenu));
                    }
                    auto status = frame(image, format, size);
                    if (status == VK_SUCCESS && image) {
                        if (!presented) window.set(window.view, 0);
                        recordPresent();
                        if (presented == 31) overlayTested = true;
                        if (presented == 91) resumed = true;
                    }
                    return status;
                };
            }
            vulkan = std::make_unique<ReadyLinuxVulkan>(instance, resolve, physical, gpu,
                [this](ReadyLinuxVulkan::QueueWork work) { return onOwner(std::move(work)); }, std::move(show), features);
        }
        const auto enter = reinterpret_cast<ReadyLinuxResidentRun>(dlsym(load(contents), "ready_linux_guest_v2"));
        if (!enter) throw std::runtime_error("Linux resident module unavailable");
        worker = std::thread([this, enter] { runFixture(enter); });
    }

    // The launcher owns the WSD endpoint. The worker locks the Linux home. A diagnostic
    // session can supply the same request directly with a private test window.
    ReadyLinuxSession(std::unique_ptr<ReadyLinuxTitle> launch, const ReadyLinuxTransfer &transfer,
                      VkInstance instance, PFN_vkGetInstanceProcAddr resolve, VkPhysicalDevice physical,
                      const ReadyLinuxFeatures *features, VkExtent2D extent, uint32_t refresh,
                      ReadyLinuxVulkan::Present frame, std::function<void()> firstFrame, bool testWindow = false,
                      bool timeEmbedded = false, ReadyLinuxVulkan::Scanout scanout = {}, bool immediate = false,
                      bool planeFormat = false)
        : gpu(transfer), adapter{}, title(std::move(launch)), timeClient(timeEmbedded)
    {
        if (!features || !title) throw std::invalid_argument("missing resident graphics profile");
        const QDir contents(QCoreApplication::applicationDirPath() + "/..");
        const auto runtime = contents.filePath("Resources/ReadySupport/LinuxWine");
        rootPath = QFile::encodeName(runtime + "/rootfs");
        winePath = QFile::encodeName(runtime + "/wine");
        auto module = load(contents);
        const auto enter = reinterpret_cast<ReadyLinuxResidentRun>(dlsym(module, "ready_linux_guest_v2"));
        const auto release = reinterpret_cast<ReadyLinuxResidentReserve>(dlsym(module, "ready_linux_guest_release_v2"));
        if (!enter || !release) throw std::runtime_error("incomplete Linux resident module");
        if (testWindow) {
            auto open = reinterpret_cast<Window::Open>(dlsym(RTLD_DEFAULT, "ready_resident_linux_window_open_v1"));
            window.set = reinterpret_cast<Window::Set>(dlsym(RTLD_DEFAULT, "ready_resident_linux_window_state_v1"));
            if (!open || !window.set || !(window.view = open(title->socketPath().constData(), extent.width, extent.height,
                                                               refresh ? (refresh + 500) / 1000 : 60)))
                throw std::runtime_error("resident test window unavailable");
        }
        const auto snapshot = reinterpret_cast<ReadyLinuxSnapshot>(dlsym(module, "ready_linux_child_snapshot_v1"));
        const auto alive = reinterpret_cast<ReadyLinuxChildAlive>(dlsym(module, "ready_linux_child_alive_v1"));
        const auto guard = reinterpret_cast<ReadyLinuxGuard>(dlsym(module, "ready_linux_mapping_guard_v1"));
        title->directDisplay = bool(scanout);
        const auto alias = ready_linux_default_on("READY_DISPLAY_LIBRARY_LINUX_ALIAS")
            ? reinterpret_cast<ReadyLinuxVulkan::Alias>(dlsym(module, "ready_linux_alias_v1")) : nullptr;
        std::fprintf(stderr, "READY_LINUX_ROUTE alias=%d kms=%d immediate=%d\n",
                     int(alias != nullptr), int(bool(scanout)), int(immediate));
        makeDevice = [this, instance, resolve, physical, frame, firstFrame, features, snapshot, alive, guard, alias, scanout, immediate, planeFormat](uint64_t process) {
            return std::make_unique<ReadyLinuxVulkan>(instance, resolve, physical, gpu,
                [this](ReadyLinuxVulkan::QueueWork work) { return onOwner(std::move(work)); },
                [this, frame, firstFrame, process](VkImage image, VkFormat format, VkExtent2D size) {
                    if (image && title->cancelled()) return VK_ERROR_SURFACE_LOST_KHR;
                    if (!image && presentingProcess != process) return VK_SUCCESS;
                    const auto status = frame(image, format, size);
                    if (!status && image) {
                        presentingProcess = process;
                        recordPresent(process);
                        if (presented == 1) {
                            if (window.view) window.set(window.view, 0);
                            firstFrame();
                        }
                    }
                    return status;
                }, features, process ? snapshot : nullptr, [this, process, alive] {
                    return title->cancelled() || (process && alive && !alive());
                }, guard, process ? nullptr : alias, scanout, immediate, planeFormat);
        };
        vulkan = makeDevice(0);
        worker = std::thread([this, enter, release] {
            ReadyLinuxLaunch call{};
            call.size = sizeof(call);
            call.root = rootPath.constData();
            call.wine = winePath.constData();
            call.context = this;
            call.dispatch = dispatch;
            call.vulkan = dispatchVulkan;
            int status;
            try {
                status = title->run(enter, call, [](void *context) -> int {
                    return static_cast<ReadyLinuxSession *>(context)->title->cancelled();
                }, dispatchChild);
            } catch (...) { status = -EIO; }
            const int released = release();
            std::fprintf(stderr, "READY_LINUX_TITLE pid=%d status=%d release=%d\n", getpid(), status, released);
            result.store(released ? released : status);
        });
    }

    ~ReadyLinuxSession() override
    {
        if (!finished()) cancel();
        closeQueue();
        worker.join();
        if (title && vulkan && frameTrace) {
            const auto stats = vulkan->statistics();
            std::fprintf(stderr, "READY_LINUX_DIRECT owner=%d draws=%u submits=%u presents=%u outstanding=%u failures=%u\n",
                         getpid(), stats.draws, stats.submits, stats.presented, stats.outstanding, stats.failures);
        }
        for (const auto &entry : childDevices) {
            const auto stats = entry.second->statistics();
            std::fprintf(stderr, "READY_LINUX_GRAPHICS child=%u draws=%u submits=%u presents=%u outstanding=%u failures=%u\n",
                         uint32_t(entry.first >> 32), stats.draws, stats.submits, stats.presented, stats.outstanding, stats.failures);
        }
        childDevices.clear();
        vulkan.reset();
    }

    bool finished() const { return result.load() != running; }
    void cancel() { if (title) title->cancel(); }
    QByteArray generation() const { return title ? title->generation : QByteArray{}; }
    int status() const { return result.load(); }
    unsigned frames() const { return presented; }

    void verify() const
    {
        uint32_t word = 0;
        if (vulkan) {
            auto stats = vulkan->statistics();
            std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-vulkan draws=%u submits=%u maps=%u allocations=%u outstanding=%u failures=%u\n",
                stats.draws, stats.submits, stats.reads, stats.allocations, stats.outstanding, stats.failures);
            const unsigned extra = mappingLifetime ? 8 : 0;
            const bool incomplete = direct3D ? (!stats.submits || !stats.allocations || !window.view)
                : (stats.draws != 120 || stats.submits != 120 + extra || stats.reads != 120 + extra ||
                   stats.allocations != 2 + extra);
            if (incomplete || stats.outstanding || stats.failures)
                throw std::runtime_error("incomplete Linux Vulkan draw sequence");
            if (window.view) {
                if (stats.presented != 120 || presented != 120 || !overlayTested || !resumed)
                    throw std::runtime_error("incomplete Vulkan presentation");
                std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-wsi presents=%u overlay=1 resumed=1\n", presented);
            }
        }
        if (result.load() || (!vulkan && (queries != 6 || transfers != 6)) ||
            gpu.roundTrip(0x52445932, word) != VK_SUCCESS || word != 0x52445932)
            throw std::runtime_error("Linux guest return or owner queue check failed");
        std::fprintf(stderr, "READY_DISPLAY_LIBRARY linux-return pid=%d gpu=%04x:%04x queries=%u transfers=%u readback=%08x\n",
                     getpid(), adapter.vendorID, adapter.deviceID, queries, transfers, word);
    }
};
