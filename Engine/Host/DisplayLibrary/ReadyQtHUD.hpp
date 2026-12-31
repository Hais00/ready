// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <rhi/qrhi_platform.h>
#include <mutex>

// Small transparent scene, separate from the library and game image.
// QML mutations and polish stay on the GUI thread. Qt's scene graph sync
// requires a short GUI rendezvous. Rendering, offscreen fence waits and
// publication run on a private graphics queue of the same VkDevice.
class ReadyQtHUD final : public QObject {
    struct Slot {
        std::unique_ptr<QRhiTexture> color;
        std::unique_ptr<QRhiRenderBuffer> depth;
        std::unique_ptr<QRhiRenderPassDescriptor> pass;
        std::unique_ptr<QRhiTextureRenderTarget> target;
        VkSemaphore timeline{};
        uint64_t reusable = 0;
        ReadyHUDImage image{};
    };
    Output &out;
    QVulkanInstance instance;
    QQuickRenderControl control;
    QQuickWindow window{&control};
    std::unique_ptr<QQuickItem> root;
    QThread thread;
    QObject worker;
    Slot pool[2];
    int current = -1;
    bool busy = false, failed = false, visible = false, fresh = false;
    unsigned submitted = 0, uploaded = 0, skipped = 0, painted = 0;
    uint64_t generation = 0, guiNs = 0, longestNs = 0, drawNs = 0;

    template<typename F> void sync(F task) {
        QMetaObject::invokeMethod(&worker, std::move(task), Qt::BlockingQueuedConnection);
    }

    bool completed(const Slot &slot) const {
        if (!slot.reusable) return true;
        uint64_t value = 0;
        return out.proc<PFN_vkGetSemaphoreCounterValue>("vkGetSemaphoreCounterValue")(
            out.device, slot.timeline, &value) == VK_SUCCESS && value >= slot.reusable;
    }

    bool target(Slot &slot, QSize size, qreal scale) {
        auto *rhi = control.rhi();
        if (!slot.target || slot.target->pixelSize() != size) {
            window.setRenderTarget({});
            slot.target.reset();
            slot.pass.reset();
            slot.depth.reset();
            slot.color.reset(rhi->newTexture(QRhiTexture::BGRA8, size, 1,
                QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
            slot.depth.reset(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size, 1));
            if (!slot.color || !slot.color->create() || !slot.depth || !slot.depth->create()) return false;
            const QRhiTextureRenderTargetDescription desc(QRhiColorAttachment(slot.color.get()), slot.depth.get());
            slot.target.reset(rhi->newTextureRenderTarget(desc));
            if (!slot.target) return false;
            slot.pass.reset(slot.target->newCompatibleRenderPassDescriptor());
            if (!slot.pass) return false;
            slot.target->setRenderPassDescriptor(slot.pass.get());
            if (!slot.target->create()) return false;
        }
        auto t = QQuickRenderTarget::fromRhiRenderTarget(slot.target.get());
        t.setDevicePixelRatio(scale);
        window.setRenderTarget(t);
        return true;
    }

    // A timeline belongs to a single image. The producer signals odd
    // values. A consumer which copies the texture signals the next even
    // value. Never recycle a slot until that GPU read is complete.
    bool finish(Slot &slot, ReadyHUDImage &image) {
        control.render();
        control.endFrame();
        const auto texture = slot.color->nativeTexture();
        if (!texture.object || texture.layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
        image.image = reinterpret_cast<VkImage>(texture.object);
        image.layout = VkImageLayout(texture.layout);
        image.timeline = slot.timeline;
        image.ready = slot.image.ready + 2;
        if (!slot.image.ready) image.ready = 1;
        VkTimelineSemaphoreSubmitInfo point{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        point.signalSemaphoreValueCount = 1;
        point.pSignalSemaphoreValues = &image.ready;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &point};
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &image.timeline;
        return out.proc<PFN_vkQueueSubmit>("vkQueueSubmit")(out.hudQueue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
    }

public:
    explicit ReadyQtHUD(Output &output) : out(output) {}
    bool start(QQmlEngine &qml, const QString &path) {
        if (!out.hudQueue || !out.runtime.paintHUD || !out.linuxFeatures || !out.linuxFeatures->v12.timelineSemaphore)
            return false;
        instance.setFlags(QVulkanInstance::NoDebugOutputRedirect | QVulkanInstance::NoPortabilityDrivers);
        instance.setApiVersion(QVersionNumber(1, 3));
        instance.setVkInstance(out.runtime.binding.instance);
        if (!instance.create()) return false;
        window.setColor(Qt::transparent);
        window.setVulkanInstance(&instance);
        window.setGraphicsDevice(QQuickGraphicsDevice::fromDeviceObjects(out.runtime.binding.physical_device,
                                  out.device, int(out.family), int(out.hudQueueIndex)));
        QQmlComponent component(&qml, QUrl::fromLocalFile(path));
        root.reset(qobject_cast<QQuickItem *>(component.create()));
        if (!root) return false;
        root->setParentItem(window.contentItem());
        root->setProperty("playing", true);
        for (auto &slot : pool) {
            VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
            if (out.proc<PFN_vkCreateSemaphore>("vkCreateSemaphore")(out.device, &create, nullptr, &slot.timeline))
                return false;
        }
        thread.setObjectName("Ready Qt HUD");
        control.prepareThread(&thread);
        worker.moveToThread(&thread);
        thread.start();
        bool initialized = false;
        sync([&] {
            if (!control.initialize() || !control.rhi() || control.rhi()->backend() != QRhi::Vulkan) return;
            const auto *handles = static_cast<const QRhiVulkanNativeHandles *>(control.rhi()->nativeHandles());
            initialized = handles && handles->dev == out.device && handles->gfxQueue == out.hudQueue;
        });
        std::fprintf(stderr, "READY_QT_HUD init=%d queue=%u targets=2 same_device=%d\n",
                     int(initialized), out.hudQueueIndex, int(initialized));
        return initialized;
    }

    ~ReadyQtHUD() override {
        if (thread.isRunning()) {
            auto *gui = QThread::currentThread();
            sync([&, gui] {
                std::lock_guard guard(out.hudLock);
                // Only teardown may wait for the consumers.
                out.proc<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(out.render);
                out.proc<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(out.hudQueue);
                window.setRenderTarget({});
                for (auto &slot : pool) {
                    slot.target.reset();
                    slot.pass.reset();
                    slot.depth.reset();
                    slot.color.reset();
                }
                control.invalidate();
                control.prepareThread(gui);
                worker.moveToThread(gui);
            });
            thread.quit();
            thread.wait();
        }
        for (auto &slot : pool) if (slot.timeline)
            out.proc<PFN_vkDestroySemaphore>("vkDestroySemaphore")(out.device, slot.timeline, nullptr);
        std::fprintf(stderr, "READY_QT_HUD updates=%u uploads=%u paints=%u skipped=%u failed=%d gui_us=%llu max_us=%llu worker_us=%llu\n",
            submitted, uploaded, painted, skipped, int(failed), (unsigned long long)(guiNs / 1000),
            (unsigned long long)(longestNs / 1000), (unsigned long long)(drawNs / 1000));
    }

    void hide() { ++generation; visible = false; fresh = false; }
    bool active() const { return visible && !failed; }

    bool update(const QByteArray &bytes, qreal scale) {
        if (failed) return false;
        if (busy) { ++skipped; return true; }
        const int next = current == 0 ? 1 : 0;
        if (!completed(pool[next])) { ++skipped; return true; }
        const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto model = QJsonDocument::fromJson(bytes).object();
        auto osd = model["osd"].toObject();
        const double w = osd["width"].toDouble(), h = osd["height"].toDouble();
        if (model["schema"].toInt() != 1 || !(w > 0 && h > 0 && w <= 2048 && h <= 2048) ||
            !readyInterfaceScale(scale) || osd["labels"].toArray().isEmpty()) return false;
        const QSize size(int(std::ceil(w * scale)), int(std::ceil(h * scale)));
        if (size.width() > 2048 || size.height() > 2048 || size.width() * size.height() > 1024 * 1024)
            return false;
        const int margin = int(std::round(std::clamp(osd["margin"].toDouble(), 0., 128.) * scale));
        ReadyHUDImage image{};
        image.width = uint32_t(size.width());
        image.height = uint32_t(size.height());
        image.x = osd["left"].toBool() ? margin : int(out.extent.width) - size.width() - margin;
        image.y = osd["top"].toBool() ? margin : int(out.extent.height) - size.height() - margin;
        osd["margin"] = 0;
        osd["top"] = true;
        osd["left"] = true;
        model["osd"] = osd;
        window.resize(int(w), int(h));
        root->setSize(QSizeF(w, h));
        root->setProperty("performance", model.toVariantMap());
        control.polishItems();
        bool ok = false;
        sync([&] {
            if (!target(pool[next], size, scale)) return;
            control.beginFrame();
            if (!control.rhi()->isRecordingFrame()) return;
            control.sync();
            ok = true;
        });
        if (!ok) { failed = true; return false; }
        busy = true;
        ++submitted;
        const uint64_t tag = generation;
        QMetaObject::invokeMethod(&worker, [this, next, image, tag]() mutable {
            const auto stamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            bool success = false;
            {
                std::lock_guard guard(out.hudLock);
                success = finish(pool[next], image);
            }
            const auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - stamp;
            QMetaObject::invokeMethod(this, [this, next, image, tag, elapsed, success] {
                busy = false;
                drawNs += elapsed;
                if (!success) { failed = true; return; }
                pool[next].image = image;
                pool[next].reusable = image.ready;
                if (tag != generation) return;
                current = next;
                fresh = visible = true;
            }, Qt::QueuedConnection);
        }, Qt::QueuedConnection);
        const auto elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        guiNs += elapsed;
        longestNs = std::max<uint64_t>(longestNs, elapsed);
        return true;
    }

    VkResult paint(ReadyNativePresentLayers *layers, VkQueue queue, uint32_t index) {
        auto &slot = pool[current];
        bool copied = false;
        auto *candidate = fresh && completed(slot) ? &slot.image : nullptr;
        const auto result = out.runtime.paintHUD(layers, queue, index, candidate, &copied);
        if (!result) ++painted;
        if (copied) {
            slot.reusable = slot.image.ready + 1;
            fresh = false;
            if (++uploaded == 1) std::fprintf(stderr,
                "READY_QT_HUD first=%ux%u gpu_copy=1 full_frame=0 composition=0\n",
                slot.image.width, slot.image.height);
        }
        return result;
    }
};
