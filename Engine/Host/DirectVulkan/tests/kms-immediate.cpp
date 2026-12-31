// SPDX-License-Identifier: GPL-3.0-only
// CPU-only presenter test. Use the private state to model a real page
// handoff without importing any physical framebuffer or opening a device.
#include "../ReadyKmsSwapchain.cpp"
#include <cassert>
#include <cstring>
#include <future>

namespace {
std::promise<void> entered, resume, vblank, finishBlank;
int signalsChecked = 0;
int immediateStatus = 0, immediateCount = 0, normalCount = 0, closes = 0;
unsigned submitCount = 0;
bool expectHUD = false;
VkResult submit(VkQueue, uint32_t n, const VkSubmitInfo *info, VkFence fence)
{
    ++submitCount;
    if (expectHUD) {
        assert(n == 1 && info->commandBufferCount == 1);
        assert(info->pCommandBuffers[0] == reinterpret_cast<VkCommandBuffer>(33));
        assert(!info->waitSemaphoreCount);
        assert(info->signalSemaphoreCount == 1 && fence == reinterpret_cast<VkFence>(55));
    } else assert(!info->commandBufferCount && !fence);
    return VK_SUCCESS;
}
VkResult exportFd(VkDevice, const VkSemaphoreGetFdInfoKHR *, int *fd)
{
    *fd = 17;
    return VK_SUCCESS;
}
PFN_vkVoidFunction resolve(VkDevice, const char *name)
{
    if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(submit);
    if (!std::strcmp(name, "vkGetSemaphoreFdKHR")) return reinterpret_cast<PFN_vkVoidFunction>(exportFd);
    return nullptr;
}
int immediate(const ReadyKmsOutput *, uint32_t fb, int fence)
{
    assert(fb && fence == 17);
    ++immediateCount;
    if (fb == 4) {
        entered.set_value();
        resume.get_future().wait();
    }
    return immediateStatus;
}
}

int main()
{
    ReadyKmsOutput output{};
    output.submit = [](void *, uint32_t fb, int fence, int *done) {
        assert(fb && fence == 17);
        ++normalCount;
        *done = 21;
        return 0;
    };
    output.wait_fence = [](int fd, uint64_t) { assert(fd == 21); return 1; };
    output.close_fd = [](int fd) { assert(fd == 17 || fd == 21); ++closes; };
    output.close_framebuffer = [](void *, uint32_t) { return 0; };
    // Auto on the Linux KMS game chain gets the tested asynchronous
    // policy. A synchronous preference and a two-image chain still win.
    for (const char *key : {"READY_PRESENT_MODE", "READY_SWAPCHAIN_IMAGES", "READY_RENDER_QUEUE",
                            "READY_FRAMES_IN_FLIGHT", "READY_PRESENT_ASYNC", "READY_LINUX_KMS_PIPELINE",
                            "READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC"}) unsetenv(key);
    {
        const auto defaults = ready_linux_kms_policy();
        assert(!defaults.mode && defaults.images == 4 && defaults.queue == 1 &&
               defaults.flight == 3 && defaults.async_mode == READY_ASYNC_ON);
        assert(ready_linux_defer_scanout(defaults, 4) && !ready_linux_defer_scanout(defaults, 2));
        ReadyKmsPresenter host(output);
        ReadyKmsSwapchain target(host, {}, {}, {}, nullptr, resolve);
        target.frames.resize(4);
        ready_kms_swapchain_configure(&target, nullptr);
        assert(!target.synchronous && !target.immediate && target.flightLimit == 3);
        ready_kms_swapchain_set_immediate(&target, immediate);
        assert(host.worker);
        setenv("READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC", "0", 1);
        assert(!ready_linux_defer_scanout(ready_linux_kms_policy(), 4));
        unsetenv("READY_DISPLAY_LIBRARY_LINUX_KMS_ASYNC");
        setenv("READY_PRESENT_ASYNC", "off", 1);
        assert(!ready_linux_defer_scanout(ready_linux_kms_policy(), 4));
        unsetenv("READY_PRESENT_ASYNC");
        setenv("READY_FRAMES_IN_FLIGHT", "1", 1);
        assert(!ready_linux_defer_scanout(ready_linux_kms_policy(), 4));
        unsetenv("READY_FRAMES_IN_FLIGHT");
        setenv("READY_PRESENT_MODE", "fifo", 1);
        setenv("READY_RENDER_QUEUE", "2", 1);
        const auto mixed = ready_linux_kms_policy();
        assert(mixed.mode == READY_MODE_FIFO && mixed.queue == 2 && mixed.images == 4 &&
               mixed.flight == 3 && mixed.async_mode == READY_ASYNC_ON);
        unsetenv("READY_PRESENT_MODE");
        unsetenv("READY_RENDER_QUEUE");
        assert(ready_presentation_policy().images == 0);
    }
    ReadyKmsPresenter presenter(output);
    ReadyKmsSwapchain game(presenter, {}, {}, {}, nullptr, resolve);
    ReadyKmsSwapchain library(presenter, {}, {}, {}, nullptr, resolve);
    for (auto *chain : {&game, &library}) {
        chain->frames.resize(3);
        for (unsigned i = 0; i < 3; ++i) chain->frames[i].framebuffer = i + 1;
    }
    const auto flip = [&](ReadyKmsSwapchain &chain, uint32_t i) {
        return ready_kms_swapchain_present_selected(&chain, {}, i);
    };
    unsigned flips = 0;
    auto observed = [](void *p, uint64_t start, uint64_t end) {
        assert(start && end >= start);
        ++*static_cast<unsigned *>(p);
    };
    ready_kms_observe(&game, &flips, observed);
    ready_kms_swapchain_set_immediate(&game, immediate);
    assert(flip(game, 0) == VK_SUCCESS && normalCount == 1 && !immediateCount);
    assert(flip(game, 1) == VK_SUCCESS && immediateCount == 1 && normalCount == 1);
    assert(closes == 3 && presenter.completion < 0 && !presenter.pending.frame);
    assert(game.frames[0].state == FrameState::available && game.frames[1].state == FrameState::visible);
    assert(flip(library, 0) == VK_SUCCESS && flip(library, 1) == VK_SUCCESS);
    assert(flip(game, 2) == VK_SUCCESS && normalCount == 4 && immediateCount == 1);
    immediateStatus = READY_KMS_UNSUPPORTED;
    assert(flip(game, 0) == VK_SUCCESS && normalCount == 5 && immediateCount == 2);
    assert(flip(game, 1) == VK_SUCCESS && normalCount == 6 && immediateCount == 2);
    ready_kms_swapchain_set_immediate(&game, immediate);
    immediateStatus = -5;
    assert(flip(game, 2) == VK_ERROR_SURFACE_LOST_KHR && normalCount == 6 && immediateCount == 3);
    assert(game.frames[1].state == FrameState::visible && game.frames[2].state == FrameState::available);
    assert(flips == 5); // library flips and errors don't count, fallback counts once
    // A real blocking immediate commit must not block acquisition of the
    // spare image. Neither visible nor pending can be recycled early.
    setenv("READY_LINUX_KMS_PIPELINE", "1", 1);
    ReadyKmsPresenter asynchronous(output);
    ReadyKmsSwapchain chain(asynchronous, {}, {}, {}, nullptr, resolve);
    chain.frames.resize(3);
    for (unsigned i = 0; i < 3; ++i) chain.frames[i].framebuffer = i + 2;
    immediateStatus = 0;
    ready_kms_swapchain_set_immediate(&chain, immediate);
    assert(asynchronous.worker && flip(chain, 0) == VK_SUCCESS && flip(chain, 1) == VK_SUCCESS);
    assert(asynchronous.dispatched == 0);
    ready_kms_observe(&chain, &flips, observed);
    chain.flight = std::make_unique<ReadyKmsFlight>(Clock::now() - std::chrono::seconds(21));
    const int prior = closes;
    chain.frames[2].state = FrameState::acquired;
    assert(ready_kms_swapchain_present(&chain, {}, 2) == VK_SUCCESS);
    assert(entered.get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    assert(closes == prior && chain.frames[2].state == FrameState::pending);
    assert(chain.frames[1].state == FrameState::visible);
    uint32_t spare = UINT32_MAX;
    assert(ready_kms_swapchain_acquire(&chain, 0, &spare) == VK_SUCCESS && spare == 0);
    assert(ready_kms_swapchain_acquire(&chain, 0, &spare) == VK_NOT_READY);
    assert(ready_kms_swapchain_acquire(&chain, 1000000, &spare) == VK_TIMEOUT);
    assert(flips == 5);
    resume.set_value();
    assert(ready_kms_swapchain_complete(&chain) == VK_SUCCESS && closes == prior + 1);
    assert(flips == 6);
    ready_kms_observe(&chain, nullptr, nullptr);
    assert(chain.frames[1].state == FrameState::available && chain.frames[2].state == FrameState::visible);
    assert(asynchronous.dispatched == 1 && asynchronous.completed == 1);
    immediateStatus = READY_KMS_BUSY;
    const auto normal = normalCount;
    assert(ready_kms_swapchain_present(&chain, {}, 0) == VK_SUCCESS);
    assert(ready_kms_swapchain_complete(&chain) == VK_SUCCESS && normalCount == normal + 1);
    assert(chain.immediate && closes == prior + 3);
    immediateStatus = READY_KMS_UNSUPPORTED;
    assert(flip(chain, 1) == VK_SUCCESS && normalCount == normal + 2);
    assert(!chain.immediate && closes == prior + 5);
    immediateStatus = 0;
    ready_kms_swapchain_set_immediate(&chain, immediate);
    assert(flip(chain, 0) == VK_SUCCESS);
    immediateStatus = -5;
    assert(flip(chain, 1) == VK_ERROR_SURFACE_LOST_KHR && asynchronous.failedImmediate);
    assert(ready_kms_swapchain_acquire(&chain, 0, &spare) == VK_ERROR_SURFACE_LOST_KHR);
    assert(chain.frames[0].state == FrameState::visible && closes == prior + 7);
    {
        ReadyKmsTiming timing(Clock::now() - std::chrono::seconds(21));
        output.wait_fence = [](int fd, uint64_t) { assert(fd == 17); ++signalsChecked; return 1; };
        immediateStatus = 0;
        for (int i = 0; i < 8; ++i) assert(!timing.measure(immediate, output, 1, 17));
        assert(signalsChecked == 4 && closes == prior + 7);
    }


    // The Linux owner consumed the game's waits earlier. The HUD joins the
    // single KMS submit.
    {
        output.wait_fence = [](int fd, uint64_t) { assert(fd == 21); return 1; };
        ReadyKmsPresenter host(output);
        ReadyKmsSwapchain target(host, {}, {}, {}, nullptr, resolve);
        target.frames.resize(2);
        target.frames[0].framebuffer = 11;
        target.frames[1].framebuffer = 12;
        unsigned recorded = 0;
        ready_kms_attach_hud(&target, {&recorded,
            [](void *, uint32_t index, VkFence *finished) -> VkCommandBuffer {
                if (index != 0) return VK_NULL_HANDLE;
                *finished = reinterpret_cast<VkFence>(55);
                return reinterpret_cast<VkCommandBuffer>(33);
            },
            [](void *count) { ++*static_cast<unsigned *>(count); }
        });
        expectHUD = true;
        const auto first = submitCount;
        target.frames[0].state = FrameState::acquired;
        assert(ready_kms_swapchain_present(&target, {}, 0) == VK_SUCCESS);
        assert(submitCount == first + 1 && recorded == 1);
        expectHUD = false;
        assert(flip(target, 1) == VK_SUCCESS);
        assert(submitCount == first + 2 && recorded == 1);
        expectHUD = true;
        assert(flip(target, 0) == VK_SUCCESS);
        assert(submitCount == first + 3 && recorded == 2);
        expectHUD = false;
    }

    // Hold one irrevocable flip. Of the next two, only the newest may
    // reach the driver. The dropped frame is reusable after its input fence.
    setenv("READY_PRESENT_MODE", "mailbox", 1);
    setenv("READY_FRAMES_IN_FLIGHT", "3", 1);
    setenv("READY_PRESENT_ASYNC", "on", 1);
    output.submit = [](void *, uint32_t fb, int in, int *out) {
        assert(in == 17 && fb != 3);
        *out = 100 + int(fb);
        return 0;
    };
    output.wait_fence = [](int fd, uint64_t) {
        if (fd == 102) {
            vblank.set_value();
            finishBlank.get_future().wait();
        }
        return 1;
    };
    output.close_fd = [](int) {};
    ReadyKmsPresenter mailbox(output);
    ReadyKmsSwapchain slots(mailbox, {}, {}, {}, nullptr, resolve);
    slots.frames.resize(4);
    for (unsigned i = 0; i < 4; ++i) slots.frames[i].framebuffer = i + 1;
    ready_kms_swapchain_configure(&slots, nullptr);
    assert(slots.mailbox && flip(slots, 0) == VK_SUCCESS);
    auto send = [&](unsigned expected) {
        uint32_t index;
        assert(ready_kms_swapchain_acquire(&slots, 0, &index) == VK_SUCCESS && index == expected);
        assert(ready_kms_swapchain_present(&slots, {}, index) == VK_SUCCESS);
    };
    send(1);
    assert(vblank.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    send(2);
    send(3);
    assert(slots.frames[2].state == FrameState::available);
    finishBlank.set_value();
    assert(ready_kms_swapchain_complete(&slots) == VK_SUCCESS);
    assert(mailbox.mailboxSubmitted == 3 && mailbox.mailboxCompleted == 2 && mailbox.mailboxReplaced == 1);
    assert(slots.frames[3].state == FrameState::visible);
    // Two images or a depth of one cannot pipeline a mailbox replacement.
    ReadyKmsSwapchain pair(mailbox, {}, {}, {}, nullptr, resolve);
    pair.frames.resize(2);
    ready_kms_swapchain_configure(&pair, nullptr);
    assert(!pair.mailbox);
    setenv("READY_FRAMES_IN_FLIGHT", "1", 1);
    pair.frames.resize(3);
    ready_kms_swapchain_configure(&pair, nullptr);
    assert(!pair.mailbox && pair.synchronous);
    assert(ready_kms_swapchain_acquire(&pair, 0, &spare) == VK_SUCCESS);
    assert(ready_kms_swapchain_acquire(&pair, 0, &spare) == VK_NOT_READY);
    ready_kms_swapchain_release_image(&pair, spare);
    setenv("READY_SWAPCHAIN_IMAGES", "-3", 1);
    setenv("READY_RENDER_QUEUE", "9", 1);
    const auto invalid = ready_presentation_policy();
    assert(!invalid.images && !invalid.queue);
}
