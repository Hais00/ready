// SPDX-License-Identifier: GPL-3.0-only
// A separate PE. Reuse the native probe's setup and transfer helpers while
// keeping its own main and the original probe executable independent.
#define main ready_native_upload_probe_main
#include "../../Host/DirectVulkan/tests/vulkan-uploads.cpp"
#undef main

int main(int argc, char **argv)
{
    logFile = argc > 1 ? std::fopen(argv[1], "w") : stdout;
    if (!logFile) return 2;
    std::setvbuf(logFile, nullptr, _IONBF, 0);
    auto loader = LoadLibraryW(L"vulkan-1.dll");
    REQUIRE(loader);
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
    REQUIRE(gipa);
    setup();

    VkSemaphore semaphores[2]{};
    VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    CHECK(D(CreateSemaphore)(device, &create, nullptr, &semaphores[0]));
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    create.pNext = &type;
    CHECK(D(CreateSemaphore)(device, &create, nullptr, &semaphores[1]));
    {
        Buffer src(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, 4 * MiB);
        Buffer dst(VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, 4 * MiB);
        begin(secondary);
        const VkBufferCopy region{8192, 0, 4096};
        D(CmdCopyBuffer)(secondary, src.buffer, dst.buffer, 1, &region);
        CHECK(D(EndCommandBuffer)(secondary));
        begin(primary);
        D(CmdExecuteCommands)(primary, 1, &secondary);
        end();

        // The driver must receive the full 64-bit ticket at index one, even
        // though the first semaphore is binary. Replay after each fence.
        const VkPipelineStageFlags stages[] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
        for (unsigned round = 0; round < 3; ++round) {
            std::memset(src.map + region.srcOffset, 0x45 + round, region.size);
            std::memset(dst.map, 0, region.size);
            const uint64_t values[] = {0, (uint64_t(1) << 40) + round + 1};
            VkTimelineSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            signal.signalSemaphoreValueCount = 2;
            signal.pSignalSemaphoreValues = values;
            VkTimelineSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            wait.waitSemaphoreValueCount = 2;
            wait.pWaitSemaphoreValues = values;
            VkSubmitInfo batch[] = {{VK_STRUCTURE_TYPE_SUBMIT_INFO, &signal}, {VK_STRUCTURE_TYPE_SUBMIT_INFO, &wait}};
            batch[0].signalSemaphoreCount = 2;
            batch[0].pSignalSemaphores = semaphores;
            batch[1].waitSemaphoreCount = 2;
            batch[1].pWaitSemaphores = semaphores;
            batch[1].pWaitDstStageMask = stages;
            batch[1].commandBufferCount = 1;
            batch[1].pCommandBuffers = &primary;
            CHECK(D(QueueSubmit)(queue, 2, batch, fence));
            CHECK(D(WaitForFences)(device, 1, &fence, VK_TRUE, 15000000000ULL));
            CHECK(D(ResetFences)(device, 1, &fence));
            uint64_t actual = 0;
            CHECK(D(GetSemaphoreCounterValue)(device, semaphores[1], &actual));
            REQUIRE(actual == values[1]);
            verify(src.map + region.srcOffset, dst.map, region.size);
        }
    }
    for (auto semaphore : semaphores) D(DestroySemaphore)(device, semaphore, nullptr);
    D(DestroyFence)(device, fence, nullptr);
    D(DestroyCommandPool)(device, pool, nullptr);
    D(DestroyDevice)(device, nullptr);
    I(DestroyInstance)(instance, nullptr);
    std::fprintf(logFile, "PASS legacy timeline %zu-bit %zu bytes\n", sizeof(void *) * 8, compared);
    return 0;
}
