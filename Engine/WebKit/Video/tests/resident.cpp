// SPDX-License-Identifier: GPL-3.0-only
// Test-only reader. Track the allocations of this device, retain every
// returned frame across further decodes, then close both decoders before
// asking for pixels. No real owner, monitor or card may be used here.
#include "ReadyResidentDecoder.h"
#include "WebVideoProtocol.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <atomic>
#include <thread>

namespace {
PFN_vkGetDeviceProcAddr resolve;
PFN_vkCreateBuffer create;
PFN_vkDestroyBuffer destroy;
PFN_vkAllocateMemory allocate;
PFN_vkBindBufferMemory bind;
PFN_vkMapMemory mapMemory;
PFN_vkWaitSemaphores waitTimeline;
PFN_vkWaitForFences waitFences;
PFN_vkCmdCopyImageToBuffer copy;
std::atomic<unsigned> waits{}, transfers{};

VkResult VKAPI_CALL timelineWait(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
    ++waits;
    return waitTimeline(device, info, timeout);
}
VkResult VKAPI_CALL fenceWait(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
    ++waits;
    return waitFences(device, count, fences, all, timeout);
}
void VKAPI_CALL transfer(VkCommandBuffer command, VkImage image, VkImageLayout layout, VkBuffer destination,
                         uint32_t count, const VkBufferImageCopy *regions)
{
    ++transfers;
    copy(command, image, layout, destination, count, regions);
}
struct Shape {
    VkDeviceSize size;
    VkBufferUsageFlags usage;
    VkDeviceMemory memory{};
};
struct Allocation { uint32_t type; bool mapped; };
std::map<VkBuffer, Shape> shapes;
std::map<VkDeviceMemory, Allocation> allocations;

VkResult VKAPI_CALL createBuffer(VkDevice d, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *out)
{
    const auto rc = create(d, info, a, out);
    if (!rc) shapes[*out] = {info->size, info->usage};
    return rc;
}
void VKAPI_CALL destroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    shapes.erase(b);
    destroy(d, b, a);
}
VkResult VKAPI_CALL allocateMemory(VkDevice d, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
    const auto rc = allocate(d, info, a, out);
    if (!rc) allocations[*out] = {info->memoryTypeIndex, false};
    return rc;
}
VkResult VKAPI_CALL bindMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset)
{
    const auto rc = bind(d, b, m, offset);
    if (!rc) shapes.at(b).memory = m;
    return rc;
}
VkResult VKAPI_CALL mapped(VkDevice d, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
    allocations.at(m).mapped = true;
    return mapMemory(d, m, offset, size, flags, out);
}
PFN_vkVoidFunction VKAPI_CALL track(VkDevice device, const char *name)
{
    const auto fn = resolve(device, name);
#define REPLACE(vkName, original, tracked) if (!std::strcmp(name, #vkName)) { original = reinterpret_cast<PFN_##vkName>(fn); return reinterpret_cast<PFN_vkVoidFunction>(tracked); }
    REPLACE(vkCreateBuffer, create, createBuffer)
    REPLACE(vkDestroyBuffer, destroy, destroyBuffer)
    REPLACE(vkAllocateMemory, allocate, allocateMemory)
    REPLACE(vkBindBufferMemory, bind, bindMemory)
    REPLACE(vkMapMemory, mapMemory, mapped)
    REPLACE(vkWaitForFences, waitFences, fenceWait)
    REPLACE(vkCmdCopyImageToBuffer, copy, transfer)
#undef REPLACE
    return fn;
}
}

int main(int argc, char **argv)
{
    if (argc != 3 || !std::getenv("MOCK_VIDEO_ICD") || !std::getenv("RASTER_TEST_ICD")) return 2;
    try {
        Gpu gpu(argv[1], argv[2], true);
        // UVD advertises H.264 and HEVC but no result-status queries.
        if (std::getenv("TEST_NO_STATUS"))
            for (const auto &lane : gpu.decoders) if (lane.status) fail("unexpected result queries");
        const bool direct = std::getenv("TEST_DIRECT");
        if (direct && !gpu.samplePlanes) fail("driver did not negotiate plane sampling");
        waitTimeline = gpu.WaitSemaphores;
        gpu.WaitSemaphores = timelineWait;
        resolve = gpu.device.device_proc;
        gpu.device.device_proc = track;
        VkPhysicalDeviceMemoryProperties memory;
        gpu.GetPhysicalDeviceMemoryProperties(gpu.device.physical, &memory);
        using Frame = std::shared_ptr<ReadyResidentFrame>;
        std::vector<std::pair<Frame, Frame>> retained;
        std::atomic<bool> valid{true};
        std::thread consumer;
        struct Join { std::thread &thread; ~Join() { if (thread.joinable()) thread.join(); } } join{consumer};
        {
            ReadyResidentDecoder a(gpu), b(gpu);
            web_video::Request r;
            while (std::fread(&r, sizeof r, 1, stdin)) {
                if (!r.valid() || retained.size() >= 32) fail("test packet");
                std::vector<uint8_t> data(r.size);
                if (!std::fread(data.data(), data.size(), 1, stdin)) fail("test payload");
                const auto decode = [&](ReadyResidentDecoder &d) {
                    return d.submit(r.op, r.width, r.height, data.data(), data.size());
                };
                Frame first = decode(a);
                if (std::getenv("TEST_REFUSAL")) {
                    if (first && first->complete()) fail("unexpected decoder");
                    // Failure to create a video device must preserve compute.
                    auto commands = gpu.commands(gpu.compute);
                    auto done = gpu.timeline();
                    gpu.begin(commands);
                    good(gpu.EndCommandBuffer(commands), "empty submission");
                    gpu.submit(gpu.compute, commands, done, 1);
                    gpu.reached(done, 1);
                    gpu.DestroySemaphore(gpu.device.device, done, nullptr);
                    return 0;
                }
                Frame second = decode(b);
                if (!first || !second || !first->ready || !second->ready || first->ready == second->ready ||
                    !first->value || !second->value) fail("independent stream timelines");
                if (!retained.empty() && (retained.back().first->ready != first->ready ||
                    retained.back().first->value > first->value)) fail("timeline went backwards");
                if (retained.size() < 4 && waits) fail("CPU wait before four submissions");
                if (direct && transfers) fail("decoded image copied instead of sampled");
                if (!direct && !transfers) fail("expected device-local transfer");
                for (const auto &frame : {first, second}) {
                    if (frame->byteCount != r.decodedBytes() || frame->width != r.width || frame->height != r.height ||
                        frame->p010 != web_video::p010(r.op) || frame->pitch != r.width * (frame->p010 ? 2 : 1) ||
                        frame->chromaOffset != frame->pitch * r.height) fail("wrong shape");
                    if (direct) {
                        if (frame->buffer || !frame->luma || !frame->chroma || first->luma == second->luma) fail("missing planes");
                        continue;
                    }
                    if (frame->luma || frame->chroma || !frame->buffer || first->buffer == second->buffer) fail("missing storage");
                    const auto &shape = shapes.at(frame->buffer);
                    const auto &allocation = allocations.at(shape.memory);
                    const auto required = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    if ((shape.usage & required) != required || allocation.mapped || shape.size != aligned(r.decodedBytes(), size_t(4)) ||
                        !(memory.memoryTypes[allocation.type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) fail("not resident");
                }
                retained.emplace_back(first, second);
                if (retained.size() == 4) {
                    consumer = std::thread([first, second, &valid] {
                        if (!first->complete() || !second->complete()) valid = false;
                    });
                }
            }
        }
        if (consumer.joinable()) consumer.join();
        if (retained.empty() || !valid) fail("empty or incomplete stream");
        for (auto &[a, b] : retained) {
            uint32_t size = uint32_t(a->byteCount);
            std::vector<uint8_t> first(size), second(size);
            if (!a->complete() || !b->complete() || a->readback(first.data(), size - 1) || !a->readback(first.data(), size) ||
                !b->readback(second.data(), size) || first != second) fail("expired picture");
            if (!std::fwrite(&size, sizeof size, 1, stdout) || !std::fwrite(first.data(), size, 1, stdout)) fail("reply");
            a.reset();
            b.reset();
        }
        if (!shapes.empty()) fail("retained buffers");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "RESIDENT_TEST %s\n", error.what());
        return 1;
    }
}
