// SPDX-License-Identifier: GPL-3.0-only
// One ReadyGPUOwner client per active WebKit viewport. The device paints
// into an image that the library can sample, without reading the page back.
#include "RecorderDevice.h"
#include "ReadyPagePort.h"
#include "RasterShader.h"
#include "ResidentShader.h"
#include "PlanesShader.h"
#include <condition_variable>
#include <thread>
#include <sys/socket.h>
#include "ResidentFrames.h"
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <unistd.h>

namespace {
struct Request {
    uint32_t width, height, size;
};
struct Command {
    float x, y, width, height;
    float clipX, clipY, clipWidth, clipHeight;
    float rx, ry;
    uint32_t argb, imageWidth, imageHeight, reserved[3];
};
struct Reply { uint64_t stream, serial; };
struct Job { uint32_t width, height, columns, table, color; };
static_assert(std::endian::native == std::endian::little && sizeof(Request) == 12 && sizeof(Command) == 64 &&
              sizeof(Reply) == 16 && sizeof(Job) == 20);

bool receive(void *address, size_t size, bool allowEnd = false)
{
    size_t n = 0;
    while (n < size) {
        const ssize_t got = read(STDIN_FILENO, static_cast<uint8_t *>(address) + n, size - n);
        if (got < 0 && errno == EINTR) continue;
        if (!got && !n && allowEnd) return false;
        if (got <= 0) fail("truncated packet");
        n += size_t(got);
    }
    return true;
}

bool sendBytes(int fd, const void *address, size_t count)
{
    size_t n = 0;
    while (n < count) {
        const ssize_t sent = write(fd, static_cast<const uint8_t *>(address) + n, count - n);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return false;
        n += size_t(sent);
    }
    return true;
}

bool sendData(int fd, std::span<const uint8_t> data)
{
    const auto count = uint32_t(data.size());
    return sendBytes(fd, &count, sizeof(count)) && sendBytes(fd, data.data(), count);
}

// Only pipelined clients assign IDs. A control acknowledgement can pass
// an outstanding draw, but bytes from two replies must never interleave.
class Replies {
    int fd;
    std::mutex lock;
    bool ok = true;

    bool answer(uint64_t id, std::span<const uint8_t> bytes, bool sized)
    {
        const std::lock_guard guard(lock);
        ok = ok && (!id || sendBytes(fd, &id, sizeof(id))) &&
             ((sized || id) ? sendData(fd, bytes) : sendBytes(fd, bytes.data(), bytes.size()));
        return ok;
    }
public:
    explicit Replies(int descriptor) : fd(descriptor) { }
    bool draw(uint64_t id, Reply reply)
    {
        return answer(id, {reinterpret_cast<const uint8_t *>(&reply), sizeof(reply)}, false);
    }
    bool control(uint64_t id, std::span<const uint8_t> bytes) { return answer(id, bytes, true); }
};

using Pictures = std::array<std::shared_ptr<const ReadyResidentFrame>, ResidentFrames::slots>;

// The shader reads the original packet followed by a compact index. Every
// tile has one range of offsets into the packet, in the original paint order.
// Validate all offsets before the GPU sees the packet, including hidden draws.
struct Scene {
    static constexpr uint32_t tile = 16, maxReferences = 1u << 20;
    struct Area {
        uint32_t left, right, top, bottom, offset;
        template<class F> void visit(uint32_t columns, F f) const
        {
            for (auto y = top; y < bottom; ++y)
                for (auto x = left; x < right; ++x) f(y * columns + x);
        }
    };
    Job job;
    std::vector<uint32_t> words;
    std::vector<Area> areas;
    std::vector<uint32_t> cursor;
    Pictures video{};

    void reference(size_t offset, const Command &c, const ResidentFrames *frames)
    {
        if (!frames || words.size() - offset < 4 || !c.imageWidth || c.argb != 0xffffffffu)
            fail("invalid resident image");
        ResidentFrames::Token token;
        std::memcpy(token.data(), words.data() + offset, sizeof(token));
        const auto picture = frames->find(token);
        const uint32_t transfer = c.reserved[1];
        const bool p010 = (transfer >= 6 && transfer <= 9) || transfer == 11;
        if (!picture || picture->width != c.imageWidth || picture->height != c.imageHeight || picture->p010 != p010)
            fail("stale or mismatched resident image");
        size_t slot = 0;
        while (slot < video.size() && video[slot] && video[slot] != picture) ++slot;
        if (slot == video.size()) fail("too many resident images in one frame");
        // The helper alone determines descriptor and strides. The input
        // token is never interpreted as an address or sent to the GPU.
        video[slot] = picture;
        words[offset] = uint32_t(slot);
        words[offset + 1] = picture->pitch;
        words[offset + 2] = picture->chromaOffset;
        words[offset + 3] = picture->luma ? 1u : 0u;
    }

    void readFrame(const Request &r)
    {
        if (!r.width || r.width > 4096 || !r.height || r.height > 2560 || r.size < sizeof(Command) ||
            r.size > (80u << 20) || r.size % 4) fail("invalid frame size");
        job = {r.width, r.height, (r.width + tile - 1) / tile, r.size / 4, 0};
        words.resize(job.table);
        receive(words.data(), r.size);
    }

    void index(const ResidentFrames *frames)
    {
        video.fill({});
        const uint32_t tiles = job.columns * ((job.height + tile - 1) / tile);
        cursor.assign(tiles, 0);
        areas.clear();
        uint32_t count = 0, references = 0;
        for (size_t offset = 0; offset < words.size();) {
            Command c;
            if (++count > 65536 || (words.size() - offset) * 4 < sizeof c) fail("invalid command length");
            std::memcpy(&c, words.data() + offset, sizeof c);
            for (float v : {c.x, c.y, c.width, c.height, c.clipX, c.clipY, c.clipWidth, c.clipHeight, c.rx, c.ry})
                if (!std::isfinite(v) || std::abs(v) > 67108864.0f) fail("unsupported coordinate");
            if (c.width <= 0 || c.height <= 0 || c.clipWidth < 0 || c.clipHeight < 0 ||
                c.rx < 0 || c.ry < 0 || c.rx > c.width / 2 || c.ry > c.height / 2 ||
                (!c.imageWidth != !c.imageHeight) || c.reserved[0] > 1 ||
                (c.reserved[0] && c.imageWidth && !(c.reserved[1] == 3 && c.imageWidth == 1 && c.imageHeight == 1)) ||
                c.reserved[1] > (frames ? 13u : 3u) || c.reserved[2])
                fail("unsupported command");
            const uint32_t command = uint32_t(offset);
            offset += sizeof c / 4;
            const uint64_t pixels = uint64_t(c.imageWidth) * c.imageHeight;
            const bool resident = c.reserved[1] >= 4;
            if (resident) reference(offset, c, frames);
            const bool linear = c.reserved[1] == 3;
            const bool p010 = c.reserved[1] == 1 || c.reserved[1] == 2;
            if (linear && (!pixels || c.imageWidth > 8192 || c.imageHeight > 8192 || c.argb != 0xffffffffu))
                fail("invalid linear RGBA image");
            if (p010 && (!pixels || c.imageWidth > 4096 || c.imageHeight > 2560 || ((c.imageWidth | c.imageHeight) & 1)
                         || c.argb != 0xffffffffu)) fail("invalid P010");
            const auto payload = resident ? 4 : p010 ? pixels / 4 * 3 : linear ? pixels * 2 : pixels;
            if (payload > words.size() - offset) fail("invalid image extent");
            offset += payload;
            float left = std::max({0.f, c.x, c.clipX}), top = std::max({0.f, c.y, c.clipY});
            float right = std::min({float(job.width), c.x + c.width, c.clipX + c.clipWidth});
            float bottom = std::min({float(job.height), c.y + c.height, c.clipY + c.clipHeight});
            if (left >= right || top >= bottom || (!c.reserved[0] && !(c.argb >> 24))) continue;
            if (p010 || c.reserved[1] == 6 || c.reserved[1] == 7 || c.reserved[1] >= 12)
                job.color = 1; // HDR always takes precedence over SDR layers.
            if ((linear || resident) && !job.color) job.color = 4;
            const Area area{uint32_t(left / tile), uint32_t(std::ceil(right / tile)),
                            uint32_t(top / tile), uint32_t(std::ceil(bottom / tile)), command};
            references += (area.right - area.left) * (area.bottom - area.top);
            if (references > maxReferences) fail("page exceeds tile budget");
            area.visit(job.columns, [&](uint32_t t) {
                if (++cursor[t] > 4096) fail("tile exceeds layer budget");
            });
            areas.push_back(area);
        }
        uint32_t next = job.table + tiles + 1;
        words.resize(next + references);
        for (uint32_t t = 0; t < tiles; ++t) {
            words[job.table + t] = next;
            const uint32_t n = cursor[t];
            cursor[t] = next;
            next += n;
        }
        words[job.table + tiles] = next;
        for (const auto &area : areas)
            area.visit(job.columns, [&](uint32_t t) { words[cursor[t]++] = area.offset; });
    }
};

class Painter {
    Gpu &gpu;
    const bool resident;
    ReadyPagePort port{READY_PAGE_VERSION, sizeof(port)};
    ReadyPagePort standard{}, extended{READY_PAGE_VERSION, sizeof(extended)};
    ReadyPagePort wideSDR{READY_PAGE_VERSION, sizeof(wideSDR)};
    uint32_t previousColor = 0;
    bool tenBit = false;
    ReadyScanoutImage images[READY_PAGE_IMAGES]{};
    uint64_t stream = 0, serial = 0, submitted = 0;
    uint32_t width = 0, height = 0, busy = 0;
    static constexpr uint32_t depth = 3;
    static constexpr uint32_t noTarget = READY_PAGE_IMAGES;
    struct Slot {
        Buffer upload, scene, page;
        VkCommandBuffer commands{};
        VkDescriptorSet set{};
        VkQueryPool timestamps{};
        Pictures pictures{};
        uint64_t id{}, value{}, sentAt{};
        uint32_t target = noTarget;
        uint32_t concurrent{}, direct{}, stored{};
    } slots[depth];
    VkSemaphore done{}, copied{};
    Lane finish;
    uint64_t copies = 0;
    VkDescriptorSetLayout bindings{};
    VkDescriptorPool pool{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{}, directPipeline{};
    PFN_vkCmdCopyBuffer copy{};
    PFN_vkCmdWriteTimestamp timestamp{};
    Replies &replies;
    const bool pipelined, timed;
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    uint32_t head = 0, pending = 0, reserved = 0, deferred = 0;
    bool stopping = false, fault = false;

    void release()
    {
        if (stream) port.close(stream);
        stream = 0;
        for (auto &image : images) {
            if (image.image) gpu.DestroyImage(gpu.device.device, image.image, nullptr);
            if (image.memory) gpu.FreeMemory(gpu.device.device, image.memory, nullptr);
            image = {};
        }
        busy = 0;
        serial = 0;
        for (auto &slot : slots) gpu.destroy(slot.page);
    }

    void resize(const Job &job)
    {
        release();
        width = job.width;
        height = job.height;
        previousColor = job.color;
        auto create = [&] {
            if (port.open(&stream) || !stream) { stream = 0; return false; }
            for (uint32_t i = 0; i < READY_PAGE_IMAGES; ++i) {
                if (port.add(stream, &gpu.device, width, height, &images[i]) || images[i].buffer != i + 1 ||
                    !images[i].image || !images[i].memory) return false;
            }
            return true;
        };
        tenBit = false;
        if (previousColor) {
            port = previousColor == 4 ? wideSDR : extended;
            if (port.open) {
                tenBit = create();
                if (!tenBit) release();
            }
        }
        if (!tenBit) {
            port = standard;
            if (!create()) fail("page image unavailable");
        }
    }

    VkPipeline createPipeline(const uint32_t *source, size_t size)
    {
        const auto device = gpu.device.device;
        const VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, size, source};
        VkShaderModule module;
        good(gpu.CreateShaderModule(device, &code, nullptr, &module), "raster shader");
        const VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main"}, layout};
        VkPipeline result{};
        const VkResult built = gpu.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
        gpu.DestroyShaderModule(device, module, nullptr);
        good(built, "raster pipeline");
        return result;
    }

    void update(Slot &slot, Scene &frame)
    {
        const VkDeviceSize bytes = frame.words.size() * sizeof(uint32_t);
        if (!slot.page.buffer)
            slot.page = gpu.buffer(VkDeviceSize(width) * height * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Gpu::onCard);
        if (bytes > slot.upload.size) {
            gpu.destroy(slot.upload);
            gpu.destroy(slot.scene);
            const VkDeviceSize capacity = aligned(bytes, VkDeviceSize(256 * 1024));
            slot.upload = gpu.buffer(capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Gpu::forWriting);
            slot.scene = gpu.buffer(capacity, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Gpu::onCard);
        }
        std::memcpy(slot.upload.map, frame.words.data(), bytes);
        slot.pictures.swap(frame.video);
        const VkDescriptorBufferInfo buffers[] = {{slot.scene.buffer, 0, bytes}, {slot.page.buffer, 0, slot.page.size}};
        VkWriteDescriptorSet writes[4]{};
        for (unsigned i = 0; i < 2; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.set, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
            writes[i].pBufferInfo = &buffers[i];
        }
        std::array<VkDescriptorBufferInfo, ResidentFrames::slots> video;
        std::array<VkDescriptorImageInfo, 2 * ResidentFrames::slots> planes{};
        slot.stored = slot.direct = 0;
        if (resident) {
            video.fill(buffers[0]);
            VkDescriptorImageInfo first{};
            for (size_t i = 0; i < slot.pictures.size(); ++i) {
                const auto &picture = slot.pictures[i];
                if (!picture) break;
                if (picture->luma) {
                    first = planes[i * 2] = {nullptr, picture->luma, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    planes[i * 2 + 1] = {nullptr, picture->chroma, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    ++slot.direct;
                } else {
                    video[i] = {picture->buffer, 0, (picture->byteCount + 3) & ~VkDeviceSize(3)};
                    ++slot.stored;
                }
            }
            writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.set, 2, 0, uint32_t(video.size()),
                         VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, video.data()};
            if (slot.direct) {
                // All statically used array elements must be valid.
                for (auto &view : planes) if (!view.imageView) view = first;
                writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.set, 3, 0, uint32_t(planes.size()),
                             VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, planes.data()};
                if (!directPipeline) directPipeline = createPipeline(planesShader, sizeof(planesShader));
            }
        }
        gpu.UpdateDescriptorSets(gpu.device.device, slot.direct ? 4 : resident ? 3 : 2, writes, 0, nullptr);
    }

    // One writer reserves images while the completion thread publishes them.
    // Once a copy is deferred no later draw may take its future destination.
    uint32_t reserve()
    {
        for (uint32_t i = 0; i < READY_PAGE_IMAGES; ++i) {
            if ((busy | reserved) & (1u << i)) continue;
            reserved |= 1u << i;
            return i;
        }
        return noTarget;
    }

    void transfer(VkCommandBuffer commands, const Slot &slot)
    {
        const auto &target = images[slot.target];
        constexpr auto stage = VK_PIPELINE_STAGE_2_COPY_BIT;
        gpu.barrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    stage, VK_ACCESS_2_TRANSFER_READ_BIT);
        gpu.barrier(commands, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, 0, stage, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {width, height, 1}};
        gpu.CmdCopyBufferToImage(commands, slot.page.buffer, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        gpu.barrier(commands, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    stage, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0,
                    gpu.compute.family, VK_QUEUE_FAMILY_EXTERNAL);
    }

    void submit(Slot &slot, Scene &frame)
    {
        update(slot, frame);
        const auto commands = slot.commands;
        gpu.begin(commands);
        if (slot.timestamps) {
            gpu.CmdResetQueryPool(commands, slot.timestamps, 0, 2);
            timestamp(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, slot.timestamps, 0);
        }
        const VkBufferCopy range{0, 0, frame.words.size() * sizeof(uint32_t)};
        copy(commands, slot.upload.buffer, slot.scene.buffer, 1, &range);
        gpu.barrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        gpu.CmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, slot.direct ? directPipeline : pipeline);
        gpu.CmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &slot.set, 0, nullptr);
        Job job = frame.job;
        if (tenBit) job.color = previousColor == 4 ? 3 : 2;
        gpu.CmdPushConstants(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Job), &job);
        gpu.CmdDispatch(commands, (width + 7) / 8, (height + 7) / 8, 1);
        if (slot.timestamps) timestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, slot.timestamps, 1);
        if (slot.target != noTarget) transfer(commands, slot);
        good(gpu.EndCommandBuffer(commands), "record page");

        // Several pictures often belong to one stream. Wait on each timeline
        // once, at the largest required value, before the first shader read.
        VkSemaphore waits[ResidentFrames::slots];
        uint64_t values[ResidentFrames::slots];
        VkPipelineStageFlags stages[ResidentFrames::slots];
        uint32_t count = 0;
        for (const auto &picture : slot.pictures) {
            if (!picture) break;
            uint32_t i = 0;
            while (i < count && waits[i] != picture->ready) ++i;
            if (i == count) {
                waits[i] = picture->ready;
                stages[i] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                values[i] = 0;
                ++count;
            }
            values[i] = std::max(values[i], picture->value);
        }
        slot.value = ++submitted;
        slot.sentAt = uptime();
        gpu.submitAfter(gpu.compute, commands, done, slot.value, count, waits, values, stages);
    }

    void report(const Slot &slot, bool delayed)
    {
        double elapsed = -1;
        uint64_t times[2]{};
        if (slot.timestamps && gpu.GetQueryPoolResults(gpu.device.device, slot.timestamps, 0, 2, sizeof(times),
                times, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const uint64_t mask = UINT64_MAX >> (64 - gpu.computeTimestampBits);
            elapsed = ((times[1] - times[0]) & mask) * double(gpu.timestampPeriod) / 1e6;
        }
        std::fprintf(stderr, "READY_RASTER_TIMING id=%llu serial=%llu active=%u direct=%u stored=%u deferred=%d gpu_ms=%.3f submit_show_ms=%.3f\n",
                     (unsigned long long)slot.id, (unsigned long long)serial, slot.concurrent, slot.direct, slot.stored,
                     delayed, elapsed, double(uptime() - slot.sentAt) / 1e6);
    }

    Reply complete(Slot &slot)
    {
        const bool delayed = slot.target == noTarget;
        if (delayed) {
            // The library may hold two of its three images indefinitely. The
            // compositor still has three independent device-local work pages.
            // At this point all previous shows have returned a fresh busy mask.
            {
                const std::lock_guard guard(mutex);
                slot.target = reserve();
                if (slot.target == noTarget) fail("no free page image");
                --deferred;
            }
            gpu.begin(finishCommands);
            transfer(finishCommands, slot);
            good(gpu.EndCommandBuffer(finishCommands), "record page copy");
            gpu.submit(finish, finishCommands, copied, ++copies, done, slot.value);
            gpu.reached(copied, copies);
        } else gpu.reached(done, slot.value);
        for (const auto &picture : slot.pictures)
            if (picture && !picture->complete()) fail("decoded picture refused");
        uint32_t nextBusy = 0;
        if (port.show(stream, images[slot.target].buffer, &nextBusy)) fail("page presentation refused");
        {
            const std::lock_guard guard(mutex);
            busy = nextBusy;
            reserved &= ~(1u << slot.target);
        }
        ++serial;
        if (timed) report(slot, delayed);
        return {stream, serial};
    }

    void retire()
    {
        for (;;) {
            std::unique_lock guard(mutex);
            changed.wait(guard, [&] { return stopping || pending; });
            if (!pending) return;
            auto &slot = slots[head];
            guard.unlock();
            Reply result{};
            bool success = false;
            try {
                if (slot.value) result = complete(slot);
                slot.pictures.fill({});
                success = true;
            } catch (const std::exception &error) {
                std::fprintf(stderr, "READY_WEB_RASTER %s\n", error.what());
            }
            success = replies.draw(slot.id, result) && success;
            guard.lock();
            --pending;
            head = (head + 1) % depth;
            fault = !success;
            changed.notify_all();
            if (fault) {
                // Keep all affected picture leases through DeviceWaitIdle in
                // the destructor. Wake a blocked socket reader on disconnect.
                shutdown(STDIN_FILENO, SHUT_RD);
                while (pending) {
                    const auto id = slots[head].id;
                    --pending;
                    head = (head + 1) % depth;
                    guard.unlock();
                    replies.draw(id, {});
                    guard.lock();
                }
                return;
            }
        }
    }

    VkCommandBuffer finishCommands{};
public:
    Painter(Gpu &deviceOwner, bool withDecoder, bool async, Replies &output)
        : gpu(deviceOwner), resident(withDecoder), replies(output), pipelined(async),
          timed(std::getenv("READY_RASTER_TIMING") && !std::strcmp(std::getenv("READY_RASTER_TIMING"), "1"))
    {
        const auto open = reinterpret_cast<ReadyOpenPagePort>(dlsym(gpu.client, READY_PAGE_PORT_SYMBOL));
        if (!open || open(&port) || !port.open || !port.add || !port.show || !port.close) fail("page port unavailable");
        standard = port;
        const auto hdrPort = reinterpret_cast<ReadyOpenPagePort>(dlsym(gpu.client, "ready_page_port_hdr_v1"));
        if (!hdrPort || hdrPort(&extended) || !extended.open || !extended.add || !extended.show || !extended.close)
            extended = {};
        const auto sdrPort = reinterpret_cast<ReadyOpenPagePort>(dlsym(gpu.client, "ready_page_port_sdr10_v1"));
        if (!sdrPort || sdrPort(&wideSDR) || !wideSDR.open || !wideSDR.add || !wideSDR.show || !wideSDR.close)
            wideSDR = {};
        const auto device = gpu.device.device;
        copy = reinterpret_cast<PFN_vkCmdCopyBuffer>(gpu.GetDeviceProcAddr(device, "vkCmdCopyBuffer"));
        if (!copy) fail("missing buffer copy");
        done = gpu.timeline();
        constexpr auto stage = VK_SHADER_STAGE_COMPUTE_BIT;
        constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        constexpr auto sampled = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        const bool direct = resident && gpu.samplePlanes;
        const uint32_t count = pipelined ? depth : 1;
        const VkDescriptorSetLayoutBinding entries[]{{0, storage, 1, stage}, {1, storage, 1, stage},
            {2, storage, ResidentFrames::slots, stage}, {3, sampled, ResidentFrames::slots * 2, stage}};
        const VkDescriptorSetLayoutCreateInfo bindInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                                        direct ? 4u : resident ? 3u : 2u, entries};
        good(gpu.CreateDescriptorSetLayout(device, &bindInfo, nullptr, &bindings), "descriptor layout");
        const VkPushConstantRange constants{stage, 0, sizeof(Job)};
        const VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &bindings, 1, &constants};
        good(gpu.CreatePipelineLayout(device, &layoutInfo, nullptr, &layout), "page layout");
        const VkDescriptorPoolSize sizes[]{{storage, count * (resident ? 2u + ResidentFrames::slots : 2u)},
                                           {sampled, count * 2 * ResidentFrames::slots}};
        const VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, count, direct ? 2u : 1u, sizes};
        good(gpu.CreateDescriptorPool(device, &poolInfo, nullptr, &pool), "descriptor pool");
        const VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &bindings};
        if (timed && gpu.computeTimestampBits && gpu.computeTimestampBits <= 64 && gpu.timestampPeriod > 0)
            timestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(gpu.GetDeviceProcAddr(device, "vkCmdWriteTimestamp"));
        for (uint32_t i = 0; i < count; ++i) {
            auto &slot = slots[i];
            good(gpu.AllocateDescriptorSets(device, &alloc, &slot.set), "descriptor set");
            slot.commands = gpu.commands(gpu.compute);
            if (timestamp) {
                const VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
                if (gpu.CreateQueryPool(device, &info, nullptr, &slot.timestamps) != VK_SUCCESS) slot.timestamps = {};
            }
        }
        pipeline = resident ? createPipeline(residentShader, sizeof(residentShader)) : createPipeline(shader, sizeof(shader));
        if (pipelined) {
            // Build both paths within the caller's startup deadline. The
            // first decoded frame may be followed immediately by more
            // packets, whose shorter deadlines must not pay shader setup.
            if (direct) {
                try { directPipeline = createPipeline(planesShader, sizeof(planesShader)); }
                catch (const std::exception &error) {
                    // No decoder has started yet. Keep device-local storage
                    // composition available when the driver refuses planes.
                    gpu.samplePlanes = false;
                    std::fprintf(stderr, "READY_WEB_RASTER plane sampling unavailable: %s\n", error.what());
                }
            }
            // The queue itself is serialized by Gpu. Command recording on
            // another thread needs its own externally synchronized pool.
            finish = {gpu.compute.family, gpu.compute.queue};
            const VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                                VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, finish.family};
            good(gpu.CreateCommandPool(device, &info, nullptr, &finish.pool), "page copy pool");
            finishCommands = gpu.commands(finish);
            copied = gpu.timeline();
            worker = std::thread([this] { retire(); });
        }
    }

    ~Painter()
    {
        if (worker.joinable()) {
            {
                const std::lock_guard guard(mutex);
                stopping = true;
                changed.notify_all();
            }
            worker.join();
        }
        const auto device = gpu.device.device;
        gpu.DeviceWaitIdle(device);
        release();
        for (auto &slot : slots) {
            gpu.destroy(slot.scene);
            gpu.destroy(slot.upload);
            if (slot.timestamps) gpu.DestroyQueryPool(device, slot.timestamps, nullptr);
        }
        if (finish.pool) gpu.DestroyCommandPool(device, finish.pool, nullptr);
        if (copied) gpu.DestroySemaphore(device, copied, nullptr);
        gpu.DestroyDescriptorPool(device, pool, nullptr);
        if (directPipeline) gpu.DestroyPipeline(device, directPipeline, nullptr);
        gpu.DestroyPipeline(device, pipeline, nullptr);
        gpu.DestroyPipelineLayout(device, layout, nullptr);
        gpu.DestroyDescriptorSetLayout(device, bindings, nullptr);
        gpu.DestroySemaphore(device, done, nullptr);
    }

    void drain()
    {
        std::unique_lock guard(mutex);
        changed.wait(guard, [&] { return fault || !pending; });
        if (fault) fail("page worker stopped");
    }

    void reject(uint64_t id)
    {
        if (!pipelined) {
            if (!replies.draw(id, {})) fail("page client closed");
            return;
        }
        // Keep draw order even for a rejected reference without stopping
        // the decoder control channel for an earlier submission.
        std::unique_lock guard(mutex);
        changed.wait(guard, [&] { return fault || pending < depth; });
        if (fault) fail("page worker stopped");
        auto &slot = slots[(head + pending) % depth];
        slot.id = id;
        slot.value = 0;
        ++pending;
        changed.notify_one();
    }

    void draw(uint64_t id, Scene &frame)
    {
        if (width != frame.job.width || height != frame.job.height || previousColor != frame.job.color) {
            drain();
            resize(frame.job);
        }
        std::unique_lock guard(mutex);
        changed.wait(guard, [&] { return fault || pending < depth; });
        if (fault) fail("page worker stopped");
        auto &slot = slots[(head + pending) % depth];
        slot.id = id;
        slot.target = deferred ? noTarget : reserve();
        if (slot.target == noTarget) ++deferred;
        guard.unlock();
        submit(slot, frame);
        if (!pipelined) {
            slot.concurrent = 1;
            const auto response = complete(slot);
            slot.pictures.fill({});
            if (!replies.draw(id, response)) fail("page client closed");
            return;
        }
        guard.lock();
        if (fault) fail("page worker stopped");
        slot.concurrent = ++pending;
        changed.notify_one();
    }
};
}

int main(int argc, char **argv)
{
    const bool pipelined = argc == 4 && !std::strcmp(argv[3], "--pipelined");
    const bool resident = pipelined || (argc == 4 && !std::strcmp(argv[3], "--resident"));
    if (argc != 3 && !resident) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    const int fd = dup(STDOUT_FILENO);
    if (fd < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    Replies replies(fd);
    bool control = false, replying = false;
    uint64_t id = 0;
    try {
        std::unique_ptr<Gpu> gpu;
        std::unique_ptr<ResidentFrames> frames;
        Scene frame;
        std::unique_ptr<Painter> painter;
        Request request;
        for (;;) {
            replying = false;
            if (pipelined) {
                if (!receive(&id, sizeof(id), true)) break;
                if (!id) fail("missing request ID");
            }
            if (!receive(&request, sizeof(request), !pipelined)) break;
            replying = true;
            control = resident && !request.width;
            if (control) {
                if (request.size > ResidentFrames::maxPacket) fail("oversized control packet");
                std::vector<uint8_t> payload(request.size), response;
                receive(payload.data(), payload.size());
                if (request.height == 1 && !frames) {
                    gpu = std::make_unique<Gpu>(argv[1], argv[2], true);
                    frames = std::make_unique<ResidentFrames>(*gpu);
                    if (pipelined) painter = std::make_unique<Painter>(*gpu, frames->available(), true, replies);
                }
                if (frames) {
                    try { response = frames->perform(request.height, payload); }
                    catch (const std::exception &) { response.clear(); }
                }
                if (!replies.control(id, response)) return 1;
                continue;
            }

            frame.readFrame(request);
            try { frame.index(frames.get()); }
            catch (const std::exception &) {
                // Refuse only the stale list, in draw order.
                if (!resident) throw;
                frame.video.fill({});
                if (painter) painter->reject(id);
                else if (!replies.draw(id, {})) return 1;
                continue;
            }
            if (!gpu) {
                gpu = std::make_unique<Gpu>(argv[1], argv[2], resident);
                if (resident) frames = std::make_unique<ResidentFrames>(*gpu);
            }
            if (!painter) painter = std::make_unique<Painter>(*gpu, frames && frames->available(), pipelined, replies);
            painter->draw(id, frame);
        }
        if (painter) painter->drain();
        return 0;
    } catch (const std::exception &error) {
        if (replying && control) replies.control(id, {});
        else if (replying) replies.draw(id, {});
        std::fprintf(stderr, "READY_WEB_RASTER %s\n", error.what());
        return 1;
    }
}
