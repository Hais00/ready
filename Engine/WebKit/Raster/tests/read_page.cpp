// SPDX-License-Identifier: GPL-3.0-only
// Test-only reader. Import a page in the library role, read its actual
// pixels on an independent VkDevice, then return it to the writer.
#include "RecorderDevice.h"
#include "ReadyPagePort.h"
#include <cstdio>
#include <dlfcn.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    auto *replies = fdopen(dup(STDOUT_FILENO), "wb");
    if (!replies || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    try {
        Gpu gpu(argv[1], argv[2]);
        const auto device = gpu.device.device;
        ReadyPagePort port{READY_PAGE_VERSION, sizeof(port)};
        auto open = reinterpret_cast<ReadyOpenPagePort>(dlsym(gpu.client, READY_PAGE_PORT_SYMBOL));
        auto copy = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(gpu.GetDeviceProcAddr(device, "vkCmdCopyImageToBuffer"));
        if (!copy || !open || open(&port)) fail("page reader unavailable");
        const auto done = gpu.timeline();
        const auto commands = gpu.commands(gpu.compute);
        uint64_t request[2], counter = 0;
        while (std::fread(request, sizeof(request), 1, stdin)) {
            const uint64_t stream = request[0];
            ReadyPagePicture picture{};
            ReadyScanoutImage borrowed{};
            if (port.take(stream, &picture) || picture.serial != request[1] ||
                !picture.width || !picture.height || picture.width > 4096 || picture.height > 2560)
                fail("unexpected picture");
            if (port.lend(stream, &gpu.device, picture.buffer, &borrowed)) fail("import refused");
            Buffer output = gpu.buffer(VkDeviceSize(picture.width) * picture.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Gpu::forReading);
            gpu.begin(commands);
            gpu.barrier(commands, borrowed.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                        VK_QUEUE_FAMILY_EXTERNAL, gpu.compute.family);
            const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {picture.width, picture.height, 1}};
            copy(commands, borrowed.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, output.buffer, 1, &region);
            gpu.barrier(commands, borrowed.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_NONE, 0,
                        gpu.compute.family, VK_QUEUE_FAMILY_EXTERNAL);
            gpu.barrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
            good(gpu.EndCommandBuffer(commands), "record copy");
            gpu.submit(gpu.compute, commands, done, ++counter);
            gpu.reached(done, counter);
            gpu.read(output);
            gpu.DestroyImage(device, borrowed.image, nullptr);
            gpu.FreeMemory(device, borrowed.memory, nullptr);
            if (port.leave(stream)) fail("return image");
            const uint32_t size = uint32_t(output.size);
            if (!std::fwrite(&size, sizeof(size), 1, replies) || !std::fwrite(output.map, size, 1, replies) || std::fflush(replies))
                fail("write pixels");
            gpu.destroy(output);
        }
        gpu.DestroySemaphore(device, done, nullptr);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "RASTER_READER %s\n", error.what());
        return 1;
    }
}
