// SPDX-License-Identifier: GPL-3.0-only
// Build present-painter.cpp with -DREADY_HUD_HANDOFF and
// ReadyNativePresentLayers.cpp on macOS. No DRM device is opened.
#include "../ReadyNativePresentLayers.h"
#include "../ReadyKmsSwapchain.h"
#include <cassert>
#include <memory>
#include <unistd.h>

struct ReadyKmsSwapchain { ReadyKmsHUD hud{}; };

extern "C" void ready_kms_attach_hud(ReadyKmsSwapchain *chain, ReadyKmsHUD hud)
{
    chain->hud = hud;
}

namespace {
// Our offscreen image rests in COLOR_ATTACHMENT_OPTIMAL instead of a
// WSI presentation layout. Keep every access mask and all buffer barriers.
void VKAPI_CALL offscreenBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                VkDependencyFlags flags, uint32_t mc, const VkMemoryBarrier *m,
                                uint32_t bc, const VkBufferMemoryBarrier *b, uint32_t count,
                                const VkImageMemoryBarrier *images)
{
    VkImageMemoryBarrier image{};
    if (count) {
        assert(count == 1);
        image = *images;
        if (image.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) image.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (image.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) image.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        images = &image;
    }
    vkCmdPipelineBarrier(cmd, src, dst, flags, mc, m, bc, b, count, images);
}

PFN_vkVoidFunction VKAPI_CALL offscreenResolve(VkDevice device, const char *name)
{
    if (!std::strcmp(name, "vkCmdPipelineBarrier")) return reinterpret_cast<PFN_vkVoidFunction>(offscreenBarrier);
    return vkGetDeviceProcAddr(device, name);
}

void handoffTest(Fixture &f, ReadyPresentPainter &atlas)
{
    char dir[] = "/tmp/ready-test-hud-XXXXXX";
    if (!mkdtemp(dir)) throw std::runtime_error("make temporary HUD directory");
    const auto key = std::string(dir) + "/model";
    auto *api = ready_native_hud_publisher_v1();
    auto *writer = api->begin(key.c_str());
    assert(writer);
    std::unique_ptr<ReadyNativePresentLayers, decltype(&ready_native_present_layers_destroy)> layers(
        ready_native_present_layers_create(key.c_str(), f.device, offscreenResolve, &f.memory,
            {}, VK_FORMAT_B8G8R8A8_UNORM, extent, f.family, &f.image, 1), ready_native_present_layers_destroy);
    assert(layers);
    ReadyKmsSwapchain target{};
    ready_native_bind_hud_v1(layers.get(), &target);
    auto &hud = target.hud;
    assert(hud.record && hud.submitted);
    const auto paint = [&] {
        VkFence finished{};
        const auto cmd = hud.record(hud.context, 0, &finished);
        assert(cmd && finished);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkQueueSubmit(f.queue, 1, &submit, finished));
        hud.submitted(hud.context);
        check(vkWaitForFences(f.device, 1, &finished, VK_TRUE, UINT64_MAX));
    };
    VkFence fence{};
    assert(!hud.record(hud.context, 0, &fence));
    alignas(4) uint8_t alpha[] = {255, 0, 0, 0};
    const ReadyHUDItem glyph{0, 0, 2, 2, 0xffff0000, READY_HUD_GLYPH, 0, 0};
    ReadyHUDScene scene{4, 3, 2, 2, &glyph, 1, alpha, sizeof(alpha)};
    for (unsigned i = 0; i < 10; ++i) {
        if (i == 4) scene.x += 8;
        if (i == 7) {
            api->end(writer);
            assert(!hud.record(hud.context, 0, &fence));
            writer = api->begin(key.c_str());
            assert(writer);
            std::swap(alpha[0], alpha[1]); // New producer, same atlas length.
        }
        assert(api->publish(writer, &scene));
        assert(!hud.record(hud.context, 1, &fence));
        // Both existing entry points must leave game waits untouched.
        const uint32_t index = 0;
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.swapchainCount = 1;
        info.pImageIndices = &index;
        VkSemaphore signal{};
        check(ready_native_present_layers_submit(layers.get(), f.queue, &info, &signal));
        assert(!signal);
        check(ready_native_present_layers_paint(layers.get(), f.queue, 0));
        f.draw(atlas, {{scene.x + (i >= 7), scene.y, 1, 1, {0,0,255,255}}}, i+1, false, false, nullptr, 0, paint);
    }
    api->end(writer);
    assert(!hud.record(hud.context, 0, &fence));
    layers.reset();
    assert(!rmdir(dir));
    std::puts("Native ARM/Linux HUD handoff, same-size atlas replacement and cached commands passed");
}
} // namespace
