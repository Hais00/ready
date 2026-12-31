// SPDX-License-Identifier: GPL-3.0-only
// Exercise the real resident scene in a private executable. No system
// catalog, title, display connection or external window. Only the separate
// hardware build can load the OpenPCI backend, with an explicit argument.
#define READY_LIBRARY_PROCESS_TEST 1
#define READY_RESIDENT_DISPLAY_MODULE 1
#include "../DisplayLibrary.cpp"
#include <sys/socket.h>
#ifdef READY_LIBRARY_GPU_TEST
#undef slots // opci_dma_stats::slots is a counter, not a Qt keyword
#include "ready_openpci.h"
#include "ready_dma_policy.h"
#endif

namespace {
void ensure(bool ok, const char *why)
{
    if (!ok) throw std::runtime_error(why);
}

void cpuInstance(Runtime &runtime)
{
    void *lib = dlopen(setting("QT_VULKAN_LIB"), RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    ensure(lib, "Vulkan loader");
    auto &binding = runtime.binding;
    binding.get_instance_proc_addr = symbol<PFN_vkGetInstanceProcAddr>(lib, "vkGetInstanceProcAddr");
    auto create = reinterpret_cast<PFN_vkCreateInstance>(binding.get_instance_proc_addr(nullptr, "vkCreateInstance"));
    ensure(create, "create instance entry");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    check(create(&info, nullptr, &binding.instance), "create CPU Vulkan instance");
    binding.destroy_instance = INST(vkDestroyInstance);
    uint32_t count = 1;
    check(INST(vkEnumeratePhysicalDevices)(binding.instance, &count, &binding.physical_device), "one CPU ICD");
    ensure(count == 1, "expected one CPU ICD");
    VkPhysicalDeviceProperties properties{};
    INST(vkGetPhysicalDeviceProperties)(binding.physical_device, &properties);
    ensure(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU, "a CPU Vulkan ICD is mandatory");
}

void waitFor(std::function<bool()> ready, const char *reason, int timeout = 12000)
{
    if (ready()) return;
    QEventLoop loop;
    QTimer limit, tick;
    std::exception_ptr error;
    bool ok = false;
    QObject::connect(&limit, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&tick, &QTimer::timeout, &loop, [&] {
        try {
            if ((ok = ready())) loop.quit();
        } catch (...) {
            error = std::current_exception();
            loop.quit();
        }
    });
    tick.start(16); // emulate the display cadence in this synthetic target
    limit.start(timeout);
    loop.exec();
    if (error) std::rethrow_exception(error);
    ensure(ok, reason);
}

void idle(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
}

struct ReadyLibraryProcessTest {
    struct Stream {
        ready::library::OwnerChannel channel;
        std::unique_ptr<QSocketNotifier> wake;
        ReadyLibraryPresenter plane;
        uint64_t first = 0, last = 0, newest = 0;
        unsigned accepted = 0;
        bool failed = false;

        Stream(Scene &scene, unsigned role) : plane(scene.window.contentItem())
        {
            const auto directory = QCoreApplication::applicationDirPath();
            ready::library::SpawnOptions args;
            args.executable = QFile::encodeName(directory + "/ReadySurfaceProducer").toStdString();
            args.arguments = {std::to_string(role)};
            args.environment = {"PATH=/usr/bin:/bin", "HOME=" + qgetenv("HOME").toStdString(),
                                "TMPDIR=" + qgetenv("TMPDIR").toStdString()};
            args.width = args.height = 64;
            args.refreshMilliHz = 120000;
            std::string error;
            channel = ready::library::OwnerChannel::spawn(args, error);
            ensure(bool(channel), "enroll independent Vulkan producer");
            plane.setZ(-1);
            plane.setSize(QSizeF(scene.window.width() / 2., scene.window.height()));
            plane.setX(role * plane.width());
            wake = std::make_unique<QSocketNotifier>(channel.eventFd(), QSocketNotifier::Read);
            QObject::connect(wake.get(), &QSocketNotifier::activated, wake.get(), [this] {
                std::vector<ready::library::ControlMessage> messages;
                if (!channel.pump(messages)) {
                    wake->setEnabled(false);
                    failed = true;
                }
                for (const auto &message : messages) {
                    const auto range = QByteArray::fromStdString(message.data).split(' ');
                    if (message.kind != 2 || range.size() != 2 || first) { failed = true; break; }
                    first = range[0].toULongLong();
                    last = range[1].toULongLong();
                    if (!first || last <= first) failed = true;
                }
            });
        }

        void start()
        {
            ensure(channel.sendControl({1, "start"}) == ready::library::SendResult::accepted, "start Vulkan producer");
        }

        bool update()
        {
            ensure(!failed, "producer disconnected early");
            if (auto lease = channel.acquireLatest()) {
                const auto f = lease.view();
                ensure(f.sequence > newest && f.sequence == f.revision && f.sequence <= 120, "stale producer frame");
                newest = f.sequence;
                ++accepted;
                plane.updateFrame({f.pixels, f.size, f.width, f.height, f.stride, f.sequence});
                ensure(plane.hasFrame(), "missing producer plane");
                return true;
            }
            return false;
        }
    };

    static void streams(Scene &scene)
    {
        // The owner retains both Vulkan texture items. Each process runs
        // its own unmodified CPU ICD, records and submits its own triangles
        // and publishes finished pixel data. The Qt menu is a third client.
        auto &menu = *scene.library;
        scene.overlayWanted = false;
        scene.showLinuxOverlay();
        Stream a(scene, 0), b(scene, 1);
        const auto startedAt = scene.frames();
        a.start();
        b.start();
        bool opened = false, composited = false, closed = false;
        uint64_t atMenuA = 0, atMenuB = 0;
        const int pitch = int(scene.output.extent.width) * 4;
        const int center = int(scene.output.extent.height) / 2 * pitch;
        waitFor([&] {
            const bool left = a.update(), right = b.update();
            if (!a.newest || !b.newest) return false;
            if (!opened && a.newest >= 8 && b.newest >= 8) {
                scene.overlayWanted = true;
                scene.showLinuxOverlay();
                scene.input("focus 1");
                opened = true;
            }
            menu.consume();
            if (menu.unavailable()) throw std::runtime_error("UI lost during dual rendering");
            if (!left && !right && !scene.dirty)
                return closed && a.last && b.last && a.newest == 120 && b.newest == 120;
            if (!scene.draw(true)) return false;
            if (opened && !composited && scene.plane->isVisible()) {
                auto combined = pixels(scene);
                // The Home and Browse tab labels are in the upper-left
                // header. Neither synthetic triangle has neutral highlights.
                unsigned chromePixels = 0;
                for (int y = 16; y < 82; ++y) {
                    for (int x = 24; x < std::min(pitch / 4, 360); ++x) {
                        const int at = y * pitch + x * 4;
                        if (uint8_t(combined[at]) > 100 && uint8_t(combined[at + 1]) > 100 &&
                            uint8_t(combined[at + 2]) > 100) ++chromePixels;
                    }
                }
                if (chromePixels > 40) {
                    atMenuA = a.newest;
                    atMenuB = b.newest;
                    composited = true;
                }
            }
            if (composited && !closed && a.newest > atMenuA && b.newest > atMenuB) {
                scene.overlayWanted = false;
                scene.showLinuxOverlay();
                closed = true;
            }
            return closed && a.last && b.last && a.newest == 120 && b.newest == 120;
        }, "two animated Vulkan surfaces with a live menu");
        ensure(!scene.plane->isVisible() && scene.draw(true), "remove Qt plane");
        auto result = pixels(scene);
        const int l = center + pitch / 4, r = center + 3 * pitch / 4;
        ensure(uint8_t(result[l]) < 8 && uint8_t(result[l+1]) > 245 && uint8_t(result[l+2]) < 8 &&
               uint8_t(result[r]) < 8 && uint8_t(result[r+1]) > 245 && uint8_t(result[r+2]) > 245,
               "expected a green and a cyan triangle");
        ensure(std::min(a.last, b.last) > std::max(a.first, b.first), "no producer overlap");
        std::printf("LIBRARY_STREAMS produced_a=%llu produced_b=%llu accepted_a=%u accepted_b=%u "
                    "overlap_ns=%llu composed=%u menu_a=%llu menu_b=%llu upload_bytes=%llu\n",
                    a.newest, b.newest, a.accepted, b.accepted, std::min(a.last, b.last) - std::max(a.first, b.first),
                    scene.frames() - startedAt, atMenuA, atMenuB,
                    a.plane.uploadStats().bytes + b.plane.uploadStats().bytes);
    }

    // Read back only our own offscreen synthetic QRhi target. The test
    // doesn't capture a display, external surface, or any app window.
    static QByteArray pixels(Scene &scene)
    {
        auto &out = scene.output;
        auto *rhi = scene.control.rhi();
        QSize size(int(out.extent.width), int(out.extent.height));
        std::unique_ptr<QRhiTexture> image(rhi->newTexture(QRhiTexture::RGBA8, size, 1,
                                             QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        ensure(image && image->createFrom({quint64(out.testTarget), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}),
               "import synthetic test target");
        QRhiCommandBuffer *cb = nullptr;
        ensure(rhi->beginOffscreenFrame(&cb) == QRhi::FrameOpSuccess, "begin synthetic readback");
        auto *updates = rhi->nextResourceUpdateBatch();
        QRhiReadbackResult result;
        updates->readBackTexture(QRhiReadbackDescription(image.get()), &result);
        cb->resourceUpdate(updates);
        ensure(rhi->endOffscreenFrame() == QRhi::FrameOpSuccess && result.pixelSize == size &&
               result.data.size() == size.width() * size.height() * 4, "incomplete synthetic readback");
        return result.data;
    }

    static void run(Scene &scene)
    {
        auto &client = *scene.library;
        auto &out = scene.output;
        const int width = int(out.extent.width), height = int(out.extent.height);
        auto received = [&] {
            client.consume();
            ensure(!client.unavailable(), "library restart budget exhausted");
            return !client.waiting() && scene.plane->isVisible() && client.consumed && !client.watchdog.isActive();
        };
        auto present = [&] {
            ensure(scene.draw(true), "offscreen draw");
            return pixels(scene);
        };
        scene.input("focus 1");
        scene.input("controller right");
        scene.input("controller activate");
        ensure(!scene.draw(true), "must not present before the first image");
        waitFor(received, "no initial Qt frame");
        ensure(scene.currentPage == "library", "initial scene state");
        const auto initial = present();
        ensure(scene.plane->uploadStats().bytes == uint64_t(width) * height * 4, "first UI upload");
        ensure(client.rate == 60000, "invalid target cadence");

        // During a static page, ordinary ticks must not incur another
        // upload or a Vulkan presentation. Let entrance animations settle.
        QElapsedTimer quiet;
        quiet.start();
        unsigned quietFrames = scene.frames();
        uint64_t quietBytes = scene.plane->uploadStats().bytes;
        waitFor([&] {
            if (scene.draw(false)) {
                quiet.restart();
                quietFrames = scene.frames();
                quietBytes = scene.plane->uploadStats().bytes;
            }
            return quiet.elapsed() >= 350;
        }, "static library kept rendering", 5000);
        ensure(!client.unavailable() && scene.frames() == quietFrames && scene.plane->uploadStats().bytes == quietBytes,
               "static page upload");
        std::printf("LIBRARY_STATIC idle_ms=%lld frames=%u bytes=%llu\n", quiet.elapsed(),
                    scene.frames() - quietFrames, scene.plane->uploadStats().bytes - quietBytes);

        // One CPU image with two bands and a translucent UI. Sample
        // both sides before and after the menu to detect stale opaque frames.
        QImage game(width, height, QImage::Format_RGB32);
        game.fill(QColor(241, 32, 4));
        for (int y = 0; y < height; ++y)
            std::fill_n(reinterpret_cast<QRgb *>(game.scanLine(y)) + width / 2, width / 2, qRgb(7, 33, 224));
        const QByteArray id("synthetic-generation");
        ensure(scene.setLinuxFrame(id, game), "set client surfaces");
        ensure(!scene.setLinuxFrame("old-generation", game), "old generation accepted");
        auto cleanGame = present();
        const int left = (height / 2 * width + width / 4) * 4;
        const int right = (height / 2 * width + width * 3 / 4) * 4;
        ensure(uint8_t(cleanGame[left]) >= 235 && uint8_t(cleanGame[right + 2]) >= 220 &&
               cleanGame != initial, "unexpected game colors");

        // Without a menu the title needs no new client image.
        const auto hidden = client.consumed;
        const auto before = scene.plane->uploadStats();
        scene.input("model reload");
        scene.input("performance reload");
        scene.input("controller-maps {\"fixture\":\"" + QByteArray(96 * 1024, 'x') + "\"}");
        for (int i = 0; i < 128; ++i) scene.input("mouse 1 -1");
        idle(1200); // include a diagnostics interval while the client is suspended
        client.consume();
        ensure(!scene.plane->isVisible() && client.consumed == hidden &&
               !client.channel.wantsWrite() && client.pending.empty() &&
               scene.plane->uploadStats().bytes == before.bytes, "work while the client is suspended");
        scene.setOverlayWanted(true);
        waitFor(received, "Linux menu");
        ensure(client.failures == 0, "controller state lost before overlay");
        auto menu = present();
        ensure(menu != cleanGame && menu != initial, "menu did not change composited pixels");
        scene.setOverlayWanted(false);
        ensure(present() == cleanGame, "stale overlay after return");
        ensure(scene.setLinuxFrame(id, {}), "clear client surfaces");
        scene.setScale(1.25);
        waitFor(received, "no up-to-date frame after scale");
        ensure(present() != cleanGame, "stale frame after game release");

        // Tear down the real transport without signaling any process. The
        // owner must recover with a fresh channel, GPU and output unchanged.
        const VkDevice original = out.device;
        const int fd = client.channel.eventFd();
        ensure(fd >= 0 && !shutdown(fd, SHUT_WR), "request channel shutdown");
        waitFor([&] { return client.failures == 1 && received(); }, "new client did not recover");
        ensure(original == out.device && present() != cleanGame, "device replaced across client restart");
        const auto after = scene.plane->uploadStats();
        ensure(after.full >= 2 && client.failures == 1, "UI cache generation");
        std::printf("LIBRARY_SCENE width=%d height=%d frames=%u resets=%u upload_bytes=%llu full=%llu partial=%llu "
                    "hidden_upload_bytes=0 bands=2 stale=0 cadence=%u\n", width, height, scene.frames(),
                    client.failures, after.bytes, after.full, after.partial, client.rate);
        streams(scene);
    }
};

#ifdef READY_LIBRARY_GPU_TEST
#include "library_device.hpp"
#endif

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
#ifdef READY_LIBRARY_GPU_TEST
    LibraryDevice device;
#endif
    try {
#ifdef READY_LIBRARY_GPU_TEST
        ensure(argc == 2, "explicit test mode required");
        const bool hardware = !std::strcmp(argv[1], "--offscreen-owner");
        const bool preflight = !std::strcmp(argv[1], "--preflight");
        ensure(preflight || hardware || !std::strcmp(argv[1], "--cpu"), "invalid test mode");
        if (preflight || hardware) device.preflight();
        if (preflight) return 0;
#else
        ensure(argc == 1, "no arguments expected");
#endif
        QGuiApplication app(argc, argv);
        app.setQuitOnLastWindowClosed(false);
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
        Runtime runtime;
#ifdef READY_LIBRARY_GPU_TEST
        if (hardware) device.open(runtime);
        else
#endif
        cpuInstance(runtime);
        QQmlEngine qml;
        Output output(runtime, {});
        output.start(true);
#ifdef READY_LIBRARY_GPU_TEST
        if (hardware) device.bounded(1);
#endif
        {
            Scene scene(runtime, output, qml);
            ReadyLibraryProcessTest::run(scene);
#ifdef READY_LIBRARY_GPU_TEST
            if (hardware) device.bounded(2);
#endif
        }
        // A second launch can be abandoned while enrollment is in progress.
        // An orphaned admission must shut down via EOF on its own.
        { Scene pending(runtime, output, qml); }
        idle(500);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "LIBRARY_SCENE error=%s\n", error.what());
        return 1;
    }
}
