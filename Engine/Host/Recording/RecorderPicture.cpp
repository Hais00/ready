// SPDX-License-Identifier: GPL-3.0-only
#include "RecorderPicture.h"
#include "RecorderShader.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
constexpr VkPipelineStageFlags2 anything = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

struct Job { // as in nv12.comp
    int32_t from[2], at[2], size[2], shown[2], coded[2], pitch, chroma;
};

// The picture's part of the file: the same shape, in the middle, even.
Job job(const RecorderPlanes &p, uint32_t width, uint32_t height)
{
    uint32_t w = p.width, h = p.height;
    if (width != w || height != h) {
        const double ratio = std::min(double(w) / width, double(h) / height);
        w = std::clamp(uint32_t(std::lround(width * ratio / 2)) * 2, 2u, p.width);
        h = std::clamp(uint32_t(std::lround(height * ratio / 2)) * 2, 2u, p.height);
    }
    const auto middle = [](uint32_t room, uint32_t part) { return int32_t((room - part) / 4 * 2); };
    return {{int32_t(width), int32_t(height)}, {middle(p.width, w), middle(p.height, h)}, {int32_t(w), int32_t(h)},
            {int32_t(p.width), int32_t(p.height)}, {int32_t(p.codedWidth), int32_t(p.codedHeight)}, int32_t(p.pitch / 4),
            int32_t(VkDeviceSize(p.pitch) / 4 * p.rows)};
}
}

RecorderPictures::RecorderPictures(Gpu &g, RecorderEncoder &e, bool copy) : gpu(g), encoder(e), copying(copy), taps(g.copy ? g.copy : g.compute)
{
    const VkDevice device = gpu.device.device;
    written = gpu.timeline();
    tapped = gpu.timeline();
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    const VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bindings};
    good(gpu.CreateDescriptorSetLayout(device, &set, nullptr, &setLayout), "descriptor layout");
    const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Job)};
    const VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &setLayout, 1, &constants};
    good(gpu.CreatePipelineLayout(device, &layout, nullptr, &pipelineLayout), "pipeline layout");
    const VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(ready_nv12_comp), ready_nv12_comp};
    VkShaderModule module;
    good(gpu.CreateShaderModule(device, &code, nullptr, &module), "conversion shader");
    const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main"}, pipelineLayout};
    const VkResult built = gpu.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    gpu.DestroyShaderModule(device, module, nullptr);
    good(built, "conversion pipeline");
    constexpr uint32_t count = RecorderEncoder::slots;
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, count}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count}};
    const VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, count, 2, sizes};
    good(gpu.CreateDescriptorPool(device, &pool, nullptr, &setPool), "descriptor pool");
    std::vector<VkDescriptorSetLayout> layouts(count, setLayout);
    const VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, setPool, count, layouts.data()};
    good(gpu.AllocateDescriptorSets(device, &allocation, sets), "descriptor sets");
    for (unsigned s = 0; s < count; ++s) {
        planes[s] = gpu.buffer(encoder.planes.bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, encoder.planes.place);
        converting[s] = gpu.commands(gpu.compute);
        const VkDescriptorBufferInfo whole{planes[s].buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[s], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        write.pBufferInfo = &whole;
        gpu.UpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    for (auto &c : tapping) c = gpu.commands(taps);
    encoder.attach(planes);
}

RecorderPictures::~RecorderPictures()
{
    const VkDevice device = gpu.device.device;
    gpu.DeviceWaitIdle(device);
    forget();
    for (auto &c : copied) gpu.destroy(c);
    for (auto &p : planes) gpu.destroy(p);
    if (setPool) gpu.DestroyDescriptorPool(device, setPool, nullptr);
    if (pipeline) gpu.DestroyPipeline(device, pipeline, nullptr);
    if (pipelineLayout) gpu.DestroyPipelineLayout(device, pipelineLayout, nullptr);
    if (setLayout) gpu.DestroyDescriptorSetLayout(device, setLayout, nullptr);
    if (written) gpu.DestroySemaphore(device, written, nullptr);
    if (tapped) gpu.DestroySemaphore(device, tapped, nullptr);
}

void RecorderPictures::drop(Lent &one)
{
    const VkDevice device = gpu.device.device;
    if (one.view) gpu.DestroyImageView(device, one.view, nullptr);
    if (one.scanout.image) gpu.DestroyImage(device, one.scanout.image, nullptr);
    if (one.scanout.memory) gpu.FreeMemory(device, one.scanout.memory, nullptr);
}

void RecorderPictures::forget()
{
    // take() returns after the card has finished with a lent image.
    for (auto &one : lent) drop(one.second);
    lent.clear();
}

RecorderPictures::Lent *RecorderPictures::borrow(uint32_t image)
{
    const uint64_t now = uptime();
    // Of a program that went away, or behind the menu: its memory must not stay in use.
    for (auto one = lent.begin(); one != lent.end();) {
        if (one->first == image || now - one->second.used < 1000000000) { ++one; continue; }
        drop(one->second);
        one = lent.erase(one);
    }
    const auto known = lent.find(image);
    if (known != lent.end()) { known->second.used = now; return &known->second; }
    Lent made{.used = now};
    if (const int status = gpu.port.lend(gpu.port.context, &gpu.device, image, &made.scanout)) {
        if (status == -116) return nullptr;
        fail("read the picture on the monitor (status " + std::to_string(status) + ")");
    }
    const VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, made.scanout.image, VK_IMAGE_VIEW_TYPE_2D,
                                     VK_FORMAT_B8G8R8A8_UNORM, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (const VkResult result = gpu.CreateImageView(gpu.device.device, &view, nullptr, &made.view)) {
        drop(made);
        good(result, "view the picture on the monitor");
    }
    return &(lent[image] = made);
}

void RecorderPictures::ready()
{
    // On one queue a copy would wait for the conversions before it, with the picture held.
    if (copying) gpu.reached(written, taps.queue == gpu.compute.queue ? value : copiedUntil[turn]);
}

void RecorderPictures::convert(VkCommandBuffer commands, unsigned slot, VkImageView from, uint32_t width, uint32_t height)
{
    const VkDescriptorImageInfo picture{VK_NULL_HANDLE, from, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[slot], 0, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &picture};
    gpu.UpdateDescriptorSets(gpu.device.device, 1, &write, 0, nullptr);
    const Job work = job(encoder.planes, width, height);
    gpu.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    gpu.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &sets[slot], 0, nullptr);
    gpu.CmdPushConstants(commands, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(work), &work);
    gpu.CmdDispatch(commands, (encoder.planes.codedWidth + 31) / 32, (encoder.planes.codedHeight + 15) / 16, 1);
    gpu.barrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, anything | VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_HOST_READ_BIT);
}

bool RecorderPictures::take(const ReadyScanoutShown &shown, unsigned slot, const std::function<bool()> &release)
{
    const uint64_t from = uptime();
    const Lent *one = borrow(shown.image);
    if (!one) { release(); return false; } // its program took all its images back
    const VkImage picture = one->scanout.image;
    // The program released it to the outside, and it goes back there unchanged.
    const auto own = [&](VkCommandBuffer commands, const Lane &lane, VkPipelineStageFlags2 stage, VkAccessFlags2 access, bool in) {
        gpu.barrier(commands, picture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, in ? VK_PIPELINE_STAGE_2_NONE : stage, 0,
                    in ? stage : VK_PIPELINE_STAGE_2_NONE, in ? access : 0, in ? VK_QUEUE_FAMILY_EXTERNAL : lane.family,
                    in ? lane.family : VK_QUEUE_FAMILY_EXTERNAL);
    };
    VkCommandBuffer commands = converting[slot];
    if (!copying) {
        gpu.begin(commands);
        own(commands, gpu.compute, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, true);
        convert(commands, slot, one->view, shown.width, shown.height);
        own(commands, gpu.compute, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0, false);
        encoder.prepare(commands, slot);
        good(gpu.EndCommandBuffer(commands), "record a conversion");
        gpu.submit(gpu.compute, commands, written, ++value);
        gpu.reached(written, value);
        held = uptime() - from;
        const bool kept = release();
        late = kept ? 0 : late + 1;
        if (late == 3) {
            // The card has more to do than this fits beside: hold the picture for a copy only.
            std::fprintf(stderr, "READY_RECORDER tap=copy conversion_us=%llu\n", held / 1000);
            copying = true;
        }
        return kept;
    }
    if (copiedSize.width != shown.width || copiedSize.height != shown.height) {
        gpu.reached(written, value);
        for (auto &c : copied) {
            gpu.destroy(c);
            VkImageCreateInfo info{};
            info.format = VK_FORMAT_B8G8R8A8_UNORM;
            info.extent = {shown.width, shown.height, 1};
            info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            c = gpu.image(info, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_VIEW_TYPE_2D);
        }
        copiedSize = {shown.width, shown.height};
    }
    const unsigned at = turn;
    const VkCommandBuffer tap = tapping[at];
    gpu.begin(tap);
    own(tap, taps, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, true);
    gpu.barrier(tap, copied[at].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageCopy whole{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {shown.width, shown.height, 1}};
    gpu.CmdCopyImage(tap, picture, VK_IMAGE_LAYOUT_GENERAL, copied[at].image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    own(tap, taps, VK_PIPELINE_STAGE_2_COPY_BIT, 0, false);
    good(gpu.EndCommandBuffer(tap), "record a copy");
    gpu.submit(taps, tap, tapped, ++tapCount);
    gpu.reached(tapped, tapCount);
    held = uptime() - from;
    if (!release()) return false;

    turn = (turn + 1) % copies;
    gpu.begin(commands);
    gpu.barrier(commands, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    convert(commands, slot, copied[at].view, shown.width, shown.height);
    encoder.prepare(commands, slot);
    good(gpu.EndCommandBuffer(commands), "record a conversion");
    gpu.submit(gpu.compute, commands, written, ++value, tapped, tapCount);
    copiedUntil[at] = value;
    return true;
}
