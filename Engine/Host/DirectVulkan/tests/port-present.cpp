// SPDX-License-Identifier: GPL-3.0-only
// Games on the card's monitor, offline. See port_cpu.hpp.
#include "port_cpu.hpp"
#include "../ReadyPresentLayers.h"
#include <algorithm>
#include <cmath>
#include <fcntl.h>
#include <fstream>
#include <optional>
#include <unistd.h>

namespace {

const ReadyPortAPI &api = *ready_port_api_v1();
constexpr uint32_t W = 320, H = 180;
using Pixels = std::vector<uint32_t>; // BGRA8 as a little endian word

uint32_t code(uint64_t n) { return 0xff000000u | uint32_t(n * 0x010305u & 0xffffffu); }
Pixels pattern(uint32_t w, uint32_t h)
{
    Pixels p(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) p[size_t(y) * w + x] = 0xff000000u | (x * 7 & 255) << 16 | (y * 5 & 255) << 8 | ((x ^ y) & 255);
    return p;
}
uint32_t swapped(uint32_t c) { return (c & 0xff00ff00u) | (c >> 16 & 255) | (c & 255) << 16; }

struct Record { uint64_t presented = 0, drawn = 0, flip = 0; bool ended = false; };

// A program that draws whole pictures from a buffer, as a swapchain's user does.
struct Program {
    GPU &gpu;
    ReadyPort *port;
    ReadyPortChain *chain = nullptr;
    VkExtent2D extent;
    VkFormat format;
    const VkImage *images = nullptr;
    uint32_t count = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t *mapping = nullptr;
    struct Slot { VkCommandBuffer cmd; VkSemaphore ready; VkFence fence; };
    std::vector<Slot> slots;
    std::mutex lock;
    std::map<uint64_t, Record> records;
    uint64_t frames = 0, hooks = 0;
    unsigned work = 0; // extra copies, as GPU load

    template<class Fn> Fn proc(const char *name) const { return gpu.proc<Fn>(name); }

    Program(GPU &g, ReadyPort *p, VkExtent2D e, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR, VkFormat f = VK_FORMAT_B8G8R8A8_UNORM,
         ReadyPresentationPolicy policy = {}, uint32_t minimum = 2, VkSwapchainCreateFlagsKHR flags = 0) : gpu(g), port(p), extent(e), format(f)
    {
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
        const VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 2, formats};
        info.flags = flags;
        if (flags) info.pNext = &list;
        info.minImageCount = minimum;
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.presentMode = mode;
        const ReadyPortDevice device = gpu.port();
        const ReadyPortEvents events{this,
            [](void *c, VkCommandBuffer, uint32_t, bool) { ++static_cast<Program *>(c)->hooks; },
            [](void *c, uint32_t, uint64_t tag, VkResult r) {
                good(r, "GPU");
                auto &t = *static_cast<Program *>(c);
                std::lock_guard guard(t.lock);
                t.records[tag].drawn = now();
            },
            [](void *c, uint32_t, uint64_t tag, uint64_t flip) {
                auto &t = *static_cast<Program *>(c);
                std::lock_guard guard(t.lock);
                auto &r = t.records[tag];
                ensure(r.drawn && !r.ended, "event order");
                r.ended = true;
                r.flip = flip;
            }};
        good(api.swapchain(port, &device, &info, policy, &events, &chain), "swapchain");
        count = api.images(chain, &images);
        const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        good(proc<PFN_vkCreateCommandPool>("vkCreateCommandPool")(gpu.device, &poolInfo, nullptr, &pool), "pool");
        const VkDeviceSize bytes = VkDeviceSize(extent.width) * extent.height * 4 * count;
        const VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        good(proc<PFN_vkCreateBuffer>("vkCreateBuffer")(gpu.device, &b, nullptr, &buffer), "buffer");
        VkMemoryRequirements needs;
        proc<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(gpu.device, buffer, &needs);
        const VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, 0};
        good(proc<PFN_vkAllocateMemory>("vkAllocateMemory")(gpu.device, &a, nullptr, &memory), "memory");
        good(proc<PFN_vkBindBufferMemory>("vkBindBufferMemory")(gpu.device, buffer, memory, 0), "bind");
        good(proc<PFN_vkMapMemory>("vkMapMemory")(gpu.device, memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&mapping)), "map");
        slots.resize(count);
        for (auto &s : slots) {
            const VkCommandBufferAllocateInfo c{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            const VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
            good(proc<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(gpu.device, &c, &s.cmd), "commands");
            good(proc<PFN_vkCreateSemaphore>("vkCreateSemaphore")(gpu.device, &sem, nullptr, &s.ready), "semaphore");
            good(proc<PFN_vkCreateFence>("vkCreateFence")(gpu.device, &fence, nullptr, &s.fence), "fence");
        }
    }
    ~Program()
    {
        {
            std::lock_guard guard(gpu.queueLock);
            proc<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(gpu.device);
        }
        api.release(chain);
        for (const auto &r : records) if (!r.second.ended) { std::fputs("PORT a picture never ended\n", stderr); std::abort(); }
        for (auto &s : slots) {
            proc<PFN_vkDestroySemaphore>("vkDestroySemaphore")(gpu.device, s.ready, nullptr);
            proc<PFN_vkDestroyFence>("vkDestroyFence")(gpu.device, s.fence, nullptr);
        }
        proc<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(gpu.device, pool, nullptr);
        proc<PFN_vkDestroyBuffer>("vkDestroyBuffer")(gpu.device, buffer, nullptr);
        proc<PFN_vkFreeMemory>("vkFreeMemory")(gpu.device, memory, nullptr);
    }

    uint32_t acquire()
    {
        uint32_t index = ~0u;
        good(api.acquire(chain, 3000000000, &index), "acquire");
        return index;
    }
    void draw(uint32_t i, const std::function<uint32_t(size_t)> &pixel)
    {
        auto &s = slots[i];
        good(proc<PFN_vkWaitForFences>("vkWaitForFences")(gpu.device, 1, &s.fence, VK_TRUE, 3000000000), "former drawing");
        good(proc<PFN_vkResetFences>("vkResetFences")(gpu.device, 1, &s.fence), "reset");
        const size_t size = size_t(extent.width) * extent.height;
        for (size_t k = 0; k < size; ++k) mapping[i * size + k] = pixel(k);
        const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        good(proc<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(s.cmd, 0), "reset");
        good(proc<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(s.cmd, &begin), "begin");
        VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, images[i], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        const auto barrier = proc<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
        barrier(s.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
        VkBufferImageCopy region{};
        region.bufferOffset = size * 4 * i;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {extent.width, extent.height, 1};
        const VkMemoryBarrier again{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
        for (unsigned n = 0; n <= work; ++n) {
            if (n) barrier(s.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &again, 0, nullptr, 0, nullptr);
            proc<PFN_vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage")(s.cmd, buffer, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
        move.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        move.dstAccessMask = 0;
        move.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        move.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barrier(s.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &move);
        good(proc<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(s.cmd), "end");
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &s.cmd, 1, &s.ready};
        std::lock_guard guard(gpu.queueLock);
        good(proc<PFN_vkQueueSubmit>("vkQueueSubmit")(gpu.queue, 1, &submit, s.fence), "submit");
    }
    uint64_t show(uint32_t i, VkPresentModeKHR mode)
    {
        const uint64_t tag = ++frames;
        { std::lock_guard guard(lock); records[tag].presented = now(); }
        good(api.present(chain, i, mode, 1, &slots[i].ready, tag, tag % 2), "present");
        return tag;
    }
    uint64_t frame(const std::function<uint32_t(size_t)> &pixel, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR)
    {
        const auto i = acquire();
        draw(i, pixel);
        return show(i, mode);
    }
    uint64_t solid(uint32_t color, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR) { return frame([color](size_t) { return color; }, mode); }
    uint64_t picture(const Pixels &p) { return frame([&p](size_t k) { return p[k]; }); }
    Record record(uint64_t tag) { std::lock_guard guard(lock); return records[tag]; }
    Record ended(uint64_t tag)
    {
        for (const auto limit = now() + 3000000000ull;; pause(1)) {
            const auto r = record(tag);
            if (r.ended) return r;
            ensure(now() < limit, "a picture did not end");
        }
    }
    uint64_t flipped(uint64_t tag) { const auto r = ended(tag); ensure(r.flip, "a picture was not shown"); return r.flip; }
};

Pixels photo(Panel &monitor)
{
    const auto bytes = monitor.photo();
    Pixels p(bytes.size() / 4);
    std::memcpy(p.data(), bytes.data(), bytes.size());
    return p;
}
int distance(uint32_t a, uint32_t b)
{
    int worst = 0;
    for (unsigned s = 0; s < 24; s += 8) worst = std::max(worst, std::abs(int(a >> s & 255) - int(b >> s & 255)));
    return worst;
}
void same(const Pixels &got, const Pixels &want, int limit, const char *what)
{
    ensure(got.size() == want.size(), std::string(what) + " size");
    int worst = 0;
    for (size_t i = 0; i < got.size(); ++i) worst = std::max(worst, distance(got[i], want[i]));
    std::printf("PIXELS %s largest=%d\n", what, worst);
    ensure(worst <= limit, std::string(what) + " differs");
}
// Flips after `from`, and the refreshes between them.
std::map<uint64_t, unsigned> gaps(Panel &monitor, size_t from)
{
    std::map<uint64_t, unsigned> out;
    const size_t end = monitor.shown();
    for (size_t i = from + 1; i < end; ++i) ++out[monitor.flips[i] - monitor.flips[i - 1]];
    return out;
}
std::string text(const std::map<uint64_t, unsigned> &g)
{
    std::string s;
    for (const auto &[gap, n] : g) s += " gap" + std::to_string(gap) + "=" + std::to_string(n);
    return s;
}
// SwiftShader's threads and this one share the Mac with whatever else runs: single
// late wake-ups happen, a pattern of them does not.
void steady(const std::map<uint64_t, unsigned> &g, unsigned late, const char *what)
{
    unsigned skipped = 0;
    for (const auto &[gap, n] : g) if (gap > 1) skipped += n * unsigned(gap - 1);
    std::printf("PACE %s%s\n", what, text(g).c_str());
    ensure(!g.count(0) && skipped <= late, std::string(what) + " pacing");
}

struct Stage {
    Panel monitor;
    RKScanout *const broker;
    Lease library;
    std::optional<TestPort> port;
    ReadyPort *ready = nullptr;
    explicit Stage(uint32_t hz = 120000, bool on = true) : monitor(W, H, hz), broker(brokerFor(monitor)), library(broker, RK_SCANOUT_LIBRARY)
    {
        if (on) {
            rk_scanout_output(broker, &monitor.output, hz);
            library.fill(0xff0000ff);
        }
        port.emplace(broker);
        ready = api.create(TestPort::get);
        ensure(ready, "port");
    }
    ~Stage()
    {
        api.destroy(ready);
        port.reset();
        library.leave();
        rk_scanout_output(broker, nullptr, 0);
        rk_scanout_destroy(broker);
        if (monitor.torn) { std::fprintf(stderr, "PORT torn=%llu\n", (unsigned long long)monitor.torn); std::abort(); }
    }
    bool direct(const Program &g) { return std::count(port->images.begin(), port->images.end(), g.images[0]); }
};

void pixels(GPU &gpu)
{
    Stage s;
    ReadyScanoutMode mode;
    ensure(!api.mode(s.ready, 0, &mode, nullptr) && mode.width == W && mode.refresh_millihz == 120000, "mode");
    const auto native = pattern(W, H);
    {
        Program g(gpu, s.ready, {W, H});
        ensure(s.direct(g) && g.count == 6 && s.port->adds == 6, "native size is direct");
        g.flipped(g.picture(native));
        same(photo(s.monitor), native, 0, "direct");
        ensure(g.hooks == 2, "record hooks");
    }
    {
        Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_FIFO_KHR, VK_FORMAT_B8G8R8A8_UNORM, {}, 2, VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR);
        ensure(s.direct(g) && s.port->adds == 6, "a mutable format stays direct");
        g.flipped(g.picture(native));
        same(photo(s.monitor), native, 0, "direct-mutable");
    }
    {
        Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_FIFO_KHR, VK_FORMAT_B8G8R8A8_SRGB);
        ensure(!s.direct(g), "sRGB is a copy");
        g.flipped(g.picture(native)); // the bytes of an sRGB image are what the monitor needs
        same(photo(s.monitor), native, 0, "copy-srgb");
    }
    {
        Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_FIFO_KHR, VK_FORMAT_R8G8B8A8_UNORM);
        g.flipped(g.picture(native));
        auto want = native;
        for (auto &c : want) c = swapped(c);
        same(photo(s.monitor), want, 0, "scale-rgba");
    }
    // Four areas, and a tolerance only where two of them meet.
    const auto quarters = [](uint32_t w, uint32_t h) {
        Pixels p(size_t(w) * h);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) p[size_t(y) * w + x] = y * 2 < h ? x * 2 < w ? 0xffc02010 : 0xff10a040 : x * 2 < w ? 0xff3050e0 : 0xffd0d020;
        return p;
    };
    const auto scaled = [&](const char *what, VkExtent2D size, VkFormat format) {
        Program g(gpu, s.ready, size, VK_PRESENT_MODE_FIFO_KHR, format);
        ensure(!s.direct(g), what);
        const auto from = quarters(size.width, size.height);
        g.flipped(g.picture(from));
        const auto got = photo(s.monitor);
        const auto fit = ready_port_fit(size, {W, H});
        const auto inside = quarters(fit.extent.width, fit.extent.height);
        size_t wrong = 0, edge = 0;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const int64_t ix = int64_t(x) - fit.offset.x, iy = int64_t(y) - fit.offset.y;
                const bool in = ix >= 0 && iy >= 0 && ix < fit.extent.width && iy < fit.extent.height;
                uint32_t want = in ? inside[size_t(iy) * fit.extent.width + size_t(ix)] : 0xff000000;
                if (in && format == VK_FORMAT_R8G8B8A8_SRGB) want = swapped(want);
                const bool border = in && (std::abs(ix * 2 - int64_t(fit.extent.width)) < 8 || std::abs(iy * 2 - int64_t(fit.extent.height)) < 8);
                edge += border;
                wrong += !border && distance(got[size_t(y) * W + x], want) > 1;
            }
        std::printf("SCALE %s game=%ux%u target=%ux%u+%d+%d wrong=%zu edge=%zu\n", what, size.width, size.height, fit.extent.width,
                    fit.extent.height, fit.offset.x, fit.offset.y, wrong, edge);
        ensure(!wrong, std::string(what) + " pixels");
    };
    scaled("up", {W / 2, H / 2}, VK_FORMAT_B8G8R8A8_UNORM);
    scaled("down", {W * 3 / 2, H * 3 / 2}, VK_FORMAT_B8G8R8A8_UNORM);
    scaled("pillars", {240, 180}, VK_FORMAT_B8G8R8A8_UNORM);
    scaled("bars", {320, 120}, VK_FORMAT_B8G8R8A8_SRGB);
    scaled("srgb-rgba", {160, 120}, VK_FORMAT_R8G8B8A8_SRGB);
    ensure(s.port->adds == 6 && s.port->closes == 0 && s.port->opens == 1, "one set of port images for every swapchain");
}

void fifo(GPU &gpu)
{
    for (const bool direct : {true, false}) {
        Stage s;
        Program g(gpu, s.ready, direct ? VkExtent2D{W, H} : VkExtent2D{W / 2, H / 2});
        g.flipped(g.solid(code(1)));
        const auto from = s.monitor.shown();
        constexpr unsigned count = 240;
        uint64_t last = 0;
        for (unsigned i = 2; i <= count; ++i) last = g.solid(code(i));
        g.flipped(last);
        const auto g1 = gaps(s.monitor, from - 1);
        uint64_t before = 0;
        unsigned unseen = 0;
        for (const auto &[tag, r] : g.records) {
            unseen += !r.flip;
            ensure(!r.flip || r.flip > before, "pictures out of order");
            before = r.flip;
        }
        ensure(!unseen && s.monitor.shown() - from == count - 1, "FIFO lost a picture");
        ensure(photo(s.monitor)[0] == code(count), "last picture");
        steady(g1, 4, direct ? "fifo-direct" : "fifo-scaled");
    }
    // Slower than the monitor: each finished picture goes out at once.
    Stage s;
    Program g(gpu, s.ready, {W, H});
    std::vector<double> late;
    for (unsigned i = 1; i <= 40; ++i) { g.solid(code(i)); pause(21); }
    g.flipped(g.frames);
    {
        std::lock_guard guard(s.port->lock);
        for (const auto &[tag, r] : g.records) late.push_back(double(s.port->shown.at(tag) - r.drawn) / 1000);
    }
    std::sort(late.begin(), late.end());
    std::printf("LATENCY drawn_to_show_us median=%.0f p90=%.0f max=%.0f\n", late[late.size() / 2], late[late.size() * 9 / 10], late.back());
    ensure(late[late.size() / 2] < 500, "a finished picture waits for nothing");
}

void newest(GPU &gpu)
{
    for (const auto mode : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
        Stage s(60000);
        Program g(gpu, s.ready, {W, H}, mode);
        ensure(g.count == 6 && s.direct(g), "six images");
        const auto from = s.monitor.shown();
        uint64_t last = 0;
        const auto began = now();
        for (const auto until = began + 1500000000ull; now() < until;) last = g.solid(code(g.frames + 1), mode);
        const double fps = double(g.frames) * 1e9 / double(now() - began);
        g.flipped(last);
        ensure(photo(s.monitor)[0] == code(last), "the last picture stays");
        // At each flip no picture that was finished well before the flip was asked for is newer.
        const auto g1 = gaps(s.monitor, from);
        std::lock_guard guard(g.lock);
        unsigned flips = 0, old = 0;
        uint64_t former = 0;
        for (const auto &[tag, r] : g.records) {
            if (!r.flip) continue;
            ++flips;
            if (former) for (const auto &[other, o] : g.records) if (other > tag && o.drawn + 2000000 < former) { ++old; break; }
            former = r.flip;
        }
        std::printf("NEWEST mode=%d presents=%llu fps=%.0f flips=%u older_than_possible=%u\n", mode, (unsigned long long)g.frames, fps, flips, old);
        ensure(fps > 150 && old == 0, "the newest finished picture wins");
        steady(g1, 4, mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "immediate");
    }
    // Ready's own presets ask for three images and three frames in flight. Without VSync they
    // must not tie the game to the monitor.
    for (const unsigned images : {0u, 3u}) {
        Stage s(120000);
        Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_MAILBOX_KHR, VK_FORMAT_B8G8R8A8_UNORM, {images, images, images, 0, READY_ASYNC_ON});
        for (unsigned i = 0; i < 20; ++i) g.solid(code(i), VK_PRESENT_MODE_MAILBOX_KHR);
        const auto from = g.frames, flips = uint64_t(s.monitor.shown());
        const auto began = now();
        while (now() < began + 1000000000ull) g.solid(code(g.frames + 1), VK_PRESENT_MODE_MAILBOX_KHR);
        const double seconds = double(now() - began) / 1e9, fps = double(g.frames - from) / seconds, shown = double(s.monitor.shown() - flips) / seconds;
        std::printf("OUTRUN images=%u count=%u fps=%.0f shown=%.0f\n", images, g.count, fps, shown);
        ensure(s.direct(g) && fps > 300 && shown > 110, "a game without VSync outruns the monitor");
    }
    // A FIFO picture after and before replaceable ones is never lost.
    Stage s(60000);
    Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_MAILBOX_KHR);
    std::vector<uint64_t> must;
    for (unsigned i = 1; i <= 90; ++i) {
        const bool keep = i % 5 == 0;
        const auto tag = g.solid(code(i), keep ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR);
        if (keep) must.push_back(tag);
    }
    for (const auto tag : must) g.flipped(tag);
    std::printf("MIXED fifo=%zu kept=1\n", must.size());
}

void settings(GPU &gpu)
{
    Stage s(60000);
    // The most pictures between acquire and flip. One more image is on the monitor. An
    // image that is there for the library alone must not make this longer.
    const auto queued = [&](ReadyPresentationPolicy policy, VkPresentModeKHR mode) {
        Program g(gpu, s.ready, {W, H}, mode, VK_FORMAT_B8G8R8A8_UNORM, policy);
        g.flipped(g.solid(code(1), mode));
        unsigned peak = 0;
        for (unsigned i = 0; i < 30; ++i) {
            const auto index = g.acquire();
            unsigned open = 1;
            { std::lock_guard guard(g.lock); for (const auto &r : g.records) open += !r.second.ended; }
            peak = std::max(peak, open);
            g.draw(index, [i](size_t) { return code(i); });
            const auto tag = g.show(index, mode);
            if (policy.flight == 1 || policy.async_mode == READY_ASYNC_OFF) ensure(g.record(tag).ended, "a synchronous present returned early");
        }
        std::printf("SETTINGS images=%u flight=%u async=%u policy=%u count=%u peak=%u\n", policy.images, policy.flight, policy.async_mode, policy.mode, g.count, peak);
        return std::pair{g.count, peak};
    };
    ensure(queued({2, 0, 0, 0, 0}, VK_PRESENT_MODE_FIFO_KHR) == std::pair(6u, 1u), "two images");
    ensure(queued({0, 0, 0, 0, 0}, VK_PRESENT_MODE_FIFO_KHR) == std::pair(6u, 2u), "three images");
    ensure(queued({4, 0, 0, 0, 0}, VK_PRESENT_MODE_FIFO_KHR) == std::pair(6u, 3u), "four images");
    ensure(queued({4, 0, 2, 0, 0}, VK_PRESENT_MODE_FIFO_KHR) == std::pair(6u, 2u), "two in flight");
    ensure(queued({4, 0, 1, 0, 0}, VK_PRESENT_MODE_FIFO_KHR) == std::pair(6u, 1u), "one in flight");
    ensure(queued({0, 0, 0, 0, READY_ASYNC_OFF}, VK_PRESENT_MODE_MAILBOX_KHR).second == 1, "synchronous");
    const auto from = s.monitor.shown();
    queued({0, 0, 0, READY_MODE_FIFO, 0}, VK_PRESENT_MODE_IMMEDIATE_KHR); // the user's mode wins
    ensure(s.monitor.shown() - from == 31, "forced FIFO");
    Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_FIFO_KHR, VK_FORMAT_B8G8R8A8_UNORM, {6, 0, 0, 0, 0});
    ensure(g.count == 6 && s.direct(g), "six images as asked");
    for (unsigned i = 0; i < 20; ++i) g.solid(code(i));
    ensure(s.port->adds == 6, "never more than six port images");
}

void hidden(GPU &gpu)
{
    for (unsigned n = 0; n < 12; ++n) { // the plane is taken at any moment of a flip
        Stage s(120000);
        Program g(gpu, s.ready, {W, H});
        for (unsigned i = 1; i <= 6 + n % 3; ++i) g.solid(code(i));
        if (n % 2) std::this_thread::sleep_for(std::chrono::microseconds(700 * n));
        Lease cover(s.broker, RK_SCANOUT_GAME + 1);
        cover.fill(0xff00ff00);
        uint64_t last = 0;
        for (unsigned i = 0; i < 8; ++i) last = g.solid(code(100 + i));
        g.ended(last);
    }
    Stage s(120000);
    Program g(gpu, s.ready, {W, H});
    for (unsigned i = 1; i <= 10; ++i) g.solid(code(i));
    Lease cover(s.broker, RK_SCANOUT_GAME + 1);
    cover.fill(0xff00ff00);
    pause(50);
    ensure(photo(s.monitor)[0] == 0xff00ff00, "covered");
    const auto began = now();
    uint64_t last = 0;
    for (unsigned i = 0; i < 120; ++i) last = g.solid(code(1000 + i));
    const double ms = double(now() - began) / 1e6;
    std::printf("HIDDEN frames=120 ms=%.0f (120 refreshes are 1000)\n", ms);
    ensure(ms > 900 && ms < 1300, "a hidden game keeps the pace");
    g.ended(last);
    cover.leave();
    pause(50);
    ensure(photo(s.monitor)[0] == code(1119), "the game's newest picture is back at once");
    const auto from = s.monitor.shown();
    for (unsigned i = 0; i < 60; ++i) last = g.solid(code(2000 + i));
    g.flipped(last);
    ensure(s.monitor.shown() - from == 60 && photo(s.monitor)[0] == code(2059), "flips after the menu");
    ensure(s.port->adds == 6, "no new images");
}

void monitorChanges(GPU &gpu)
{
    Stage s(120000, false); // no monitor at first
    Program early(gpu, s.ready, {W, H});
    ensure(!s.direct(early) && !s.port->adds, "no images without a monitor");
    auto began = now();
    for (unsigned i = 0; i < 30; ++i) early.solid(code(i));
    std::printf("NONE frames=30 ms=%.0f\n", double(now() - began) / 1e6);
    ensure(now() - began > 400000000ull, "without a monitor a FIFO game runs at 60 Hz");
    static std::atomic<bool> unplugged;
    static const auto submit = s.monitor.output.submit;
    s.monitor.output.submit = [](void *context, uint32_t framebuffer, int render, int *flip) {
        return unplugged ? -19 : submit(context, framebuffer, render, flip);
    };
    rk_scanout_output(s.broker, &s.monitor.output, 120000);
    uint64_t last = 0;
    for (unsigned i = 0; i < 40; ++i) last = early.solid(code(100 + i));
    early.flipped(last);
    ensure(photo(s.monitor)[0] == code(139), "the monitor came");
    {
        Program g(gpu, s.ready, {W, H});
        ensure(s.direct(g), "direct once there is a monitor");
        for (unsigned i = 0; i < 10; ++i) g.solid(code(200 + i));
        // A failed flip takes everything away in the middle of the game.
        unplugged = true;
        for (unsigned i = 0; i < 20; ++i) g.solid(code(300 + i));
        ensure(rk_scanout_lost(s.broker), "lost");
        rk_scanout_output(s.broker, nullptr, 0);
        for (unsigned i = 0; i < 20; ++i) g.solid(code(400 + i));
        // Another mode: the same swapchain goes on, scaled.
        Panel other(W * 2, H, 120000);
        panel = &other;
        other.output.wait_fence = [](int, uint64_t) { return panel->settle(); };
        rk_scanout_output(s.broker, &other.output, 120000);
        ReadyScanoutMode mode;
        ensure(!api.mode(s.ready, 2000, &mode, nullptr) && mode.width == W * 2, "new mode");
        for (unsigned i = 0; i < 40; ++i) last = g.solid(code(500 + i));
        g.flipped(last);
        auto p = photo(other);
        ensure(p[W] == code(539) && p[0] == 0xff000000, "centered in the new mode");
        {
            Program wide(gpu, s.ready, {W * 2, H});
            ensure(s.direct(wide), "direct in the new mode");
            const auto from = other.shown();
            for (unsigned i = 0; i < 100; ++i) last = wide.solid(code(600 + i));
            wide.flipped(last);
            ensure(photo(other)[0] == code(699), "new mode picture");
            steady(gaps(other, from), 4, "new-mode");
        }
        ensure(!other.torn, "torn");
        rk_scanout_output(s.broker, nullptr, 0);
        for (unsigned i = 0; i < 5; ++i) g.solid(code(700 + i));
    }
    std::printf("MONITOR opens=%u adds=%u closes=%u\n", s.port->opens, s.port->adds, s.port->closes);
}

void recreation(GPU &gpu)
{
    Stage s;
    auto old = std::make_unique<Program>(gpu, s.ready, VkExtent2D{W, H}, VK_PRESENT_MODE_MAILBOX_KHR);
    for (unsigned i = 0; i < 20; ++i) old->solid(code(i), VK_PRESENT_MODE_MAILBOX_KHR);
    for (unsigned n = 0; n < 25; ++n) {
        const auto kept = old->acquire(); // the old swapchain still holds an image
        const bool small = n % 3 == 2;
        auto next = std::make_unique<Program>(gpu, s.ready, small ? VkExtent2D{W / 2, H / 2} : VkExtent2D{W, H}, VK_PRESENT_MODE_MAILBOX_KHR);
        ensure(small || s.direct(*next), "direct next to the old swapchain");
        const auto a = next->solid(code(1000 + n), VK_PRESENT_MODE_MAILBOX_KHR);
        if (n % 2) { old->draw(kept, [](size_t) { return 0xffffffffu; }); old->show(kept, VK_PRESENT_MODE_MAILBOX_KHR); }
        next->flipped(a);
        old = std::move(next);
        ensure(photo(s.monitor)[0] == code(1000 + n), "the new swapchain is in front");
        ensure(photo(s.monitor)[0] != 0xff0000ff, "the library flashed");
        for (unsigned i = 0; i < 6; ++i) old->solid(code(2000 + i), VK_PRESENT_MODE_MAILBOX_KHR);
    }
    ensure(s.port->adds == 6 && !s.port->closes, "one set of images");
    old.reset();
    pause(30);
    ensure(photo(s.monitor)[0] != 0xff0000ff, "the last picture stays until the device goes");
    std::printf("RECREATION swapchains=26 adds=%u closes=%u\n", s.port->adds, s.port->closes);
}

void several(GPU &gpu)
{
    Stage s;
    GPU second;
    // Two images: both can be the owner's when the port moves away from them.
    auto a = std::make_unique<Program>(gpu, s.ready, VkExtent2D{W, H}, VK_PRESENT_MODE_FIFO_KHR, VK_FORMAT_B8G8R8A8_UNORM,
                                       ReadyPresentationPolicy{2, 0, 0, 0, 0});
    for (unsigned i = 0; i < 10; ++i) a->solid(code(i));
    Program b(second, s.ready, {W, H});
    ensure(!s.direct(b), "the first device has the port");
    const auto tag = a->solid(code(50)); // b has shown nothing yet
    a->flipped(tag);
    uint64_t last = 0;
    for (unsigned i = 0; i < 20; ++i) { last = b.solid(code(100 + i)); a->solid(code(200 + i)); }
    b.flipped(last);
    ensure(photo(s.monitor)[0] == code(119), "the newer swapchain is in front");
    ensure(s.port->closes == 1 && s.port->adds == 12, "the port moved once");
    a.reset();
    api.device_gone(s.ready, gpu.device);
    Program c(second, s.ready, {W, H});
    ensure(s.direct(c) && s.port->adds == 12, "direct again");
    last = c.solid(code(300));
    c.flipped(last);
    // Two windows of one device: the newer one is seen, the other one runs on.
    for (unsigned i = 0; i < 20; ++i) { b.solid(code(400 + i)); last = c.solid(code(500 + i)); }
    c.flipped(last);
    ensure(photo(s.monitor)[0] == code(519), "front of one device");
    std::printf("SEVERAL opens=%u adds=%u closes=%u\n", s.port->opens, s.port->adds, s.port->closes);
}

void deviceEnd()
{
    Stage s;
    for (unsigned n = 0; n < 3; ++n) {
        GPU gpu;
        {
            Program g(gpu, s.ready, {W, H});
            g.flipped(g.solid(code(1)));
            for (unsigned i = 0; i < 3; ++i) g.solid(code(2 + i)); // and ends in the middle
        }
        api.device_gone(s.ready, gpu.device);
        pause(40);
        ensure(photo(s.monitor)[0] == 0xff0000ff, "the library is back");
    }
    ensure(s.port->closes == 3, "closed with each device");
}

// The log is a pipe that nobody reads for 400 ms: a disk that is busy.
void slowLog(GPU &gpu)
{
    Stage s(60000);
    Program g(gpu, s.ready, {W, H});
    for (unsigned i = 0; i < 20; ++i) g.solid(code(i));
    int ends[2];
    ensure(!pipe(ends), "pipe");
    const int kept = dup(STDERR_FILENO), flags = fcntl(ends[1], F_GETFL);
    ensure(kept >= 0 && flags >= 0 && !fcntl(ends[1], F_SETFL, flags | O_NONBLOCK), "pipe flags");
    const std::string filler(512, '.');
    while (write(ends[1], filler.data(), filler.size()) > 0) { }
    while (write(ends[1], ".", 1) > 0) { }
    ensure(!fcntl(ends[1], F_SETFL, flags) && dup2(ends[1], STDERR_FILENO) == STDERR_FILENO, "log");
    close(ends[1]);
    pause(150); // the game's own long frame, that Ready notes
    std::string said;
    std::thread disk([&] {
        pause(400);
        char bytes[4096];
        for (ssize_t n; (n = read(ends[0], bytes, sizeof(bytes))) > 0;) said.append(bytes, size_t(n));
    });
    const auto index = g.acquire();
    g.draw(index, [](size_t) { return code(50); });
    const auto from = now();
    const auto tag = g.show(index, VK_PRESENT_MODE_FIFO_KHR);
    const auto took = now() - from;
    const auto flip = g.flipped(tag) - from;
    pause(500);
    ensure(dup2(kept, STDERR_FILENO) == STDERR_FILENO, "log back"); // and the pipe ends
    disk.join();
    close(kept);
    close(ends[0]);
    std::printf("LOG present_ms=%.1f flip_ms=%.1f\n", double(took) / 1e6, double(flip) / 1e6);
    ensure(took < 100000000 && flip < 200000000, "a picture waited for the log");
    ensure(said.find("READY_PORT slow=frame") != std::string::npos, "the long frame is noted");
}

void layers(GPU &gpu, const std::string &folder)
{
    Stage s;
    const auto path = folder + "/layers.bin";
    const auto publish = [&](uint32_t w, uint32_t h, uint32_t color) {
        std::vector<uint32_t> packet{uint32_t(READY_PRESENT_LAYERS_MAGIC), 1, w, h, 1, 1, 8, 16, 40, 24};
        packet.insert(packet.end(), 40 * 24, color);
        std::ofstream(path + ".new", std::ios::binary).write(reinterpret_cast<const char *>(packet.data()), std::streamsize(packet.size() * 4));
        std::filesystem::rename(path + ".new", path);
    };
    publish(W, H, 0xff123456);
    api.hud(s.ready, path.c_str());
    for (const bool direct : {true, false}) {
        Program g(gpu, s.ready, direct ? VkExtent2D{W, H} : VkExtent2D{W / 2, H / 2});
        uint64_t last = 0;
        for (unsigned i = 0; i < 12; ++i) { last = g.solid(0xff808080); pause(5); }
        g.flipped(last);
        const auto p = photo(s.monitor);
        size_t wrong = 0;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool in = x >= 8 && x < 48 && y >= 16 && y < 40;
                wrong += distance(p[size_t(y) * W + x], in ? 0xff123456 : 0xff808080) > 1;
            }
        std::printf("HUD direct=%d wrong=%zu\n", direct, wrong);
        ensure(!wrong, "layers over the picture");
        publish(W, H, 0xff654321);
        pause(100);
        for (unsigned i = 0; i < 6; ++i) last = g.solid(0xff808080);
        g.flipped(last);
        ensure(distance(photo(s.monitor)[size_t(20) * W + 20], 0xff654321) <= 1, "new layers");
        publish(W, H, 0xff123456);
        pause(100);
    }
    for (const bool direct : {true}) {
        Program g(gpu, s.ready, {W, H}, VK_PRESENT_MODE_MAILBOX_KHR); // the pool grows to four
        uint64_t last = 0;
        for (unsigned i = 0; i < 12; ++i) last = g.solid(0xff808080, VK_PRESENT_MODE_MAILBOX_KHR);
        g.flipped(last);
        ensure(direct && distance(photo(s.monitor)[size_t(20) * W + 20], 0xff123456) <= 1, "layers on a fourth image");
    }
}

} // namespace

// The library opens its menu and then stands still with one of the game's images, while
// the monitor has another and a third waits for its flip.
void menu(GPU &gpu)
{
    for (const bool direct : {true, false}) {
        Stage s(5000); // 200 ms from refresh to refresh
        Program g(gpu, s.ready, direct ? VkExtent2D{W, H} : VkExtent2D{W / 2, H / 2});
        const auto asks = [&] { uint32_t i = ~0u; const auto r = api.acquire(g.chain, 0, &i); if (!r) api.cancel(g.chain, i); return r; };
        g.flipped(g.solid(code(1)));
        g.solid(code(2));
        pause(20);
        ensure(asks() == VK_SUCCESS, "one on the monitor, one that waits, one to draw");
        g.solid(code(3));
        pause(20);
        ensure(asks() == VK_NOT_READY, "FIFO queues no further than with three images");
        g.flipped(3);

        ReadyScanoutPicture got;
        ensure(!rk_scanout_compose(s.library.lease, true) && !rk_scanout_take(s.library.lease, &got), "the library takes a picture");
        g.flipped(g.solid(code(4))); // now only the library has the one it took
        g.solid(code(5));
        pause(20);
        const auto ready = asks();
        std::printf("MENU direct=%d images=%u held=1 acquire=%d\n", direct, g.count, ready);
        ensure(ready == VK_SUCCESS, "the game has no image while the library keeps one");
        const auto from = s.monitor.shown();
        for (unsigned i = 0; i < 5; ++i) g.solid(code(6 + i));
        g.flipped(g.frames);
        steady(gaps(s.monitor, from), 0, "library-stands-still");
        ensure(!rk_scanout_compose(s.library.lease, false), "the menu closes");
        g.flipped(g.solid(code(20)));
        g.solid(code(21));
        g.solid(code(22));
        pause(20);
        ensure(asks() == VK_NOT_READY, "FIFO as before after the menu");
    }
}

int main(int argc, char **argv)
try {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    ensure(argc >= 2, "usage: port-present FOLDER [TEST]");
    const std::string only = argc > 2 ? argv[2] : "";
    const auto run = [&](const char *name, const std::function<void(GPU &)> &test) {
        if (!only.empty() && only != name) return;
        std::printf("TEST %s\n", name);
        GPU gpu;
        test(gpu);
    };
    run("pixels", pixels);
    run("fifo", fifo);
    run("newest", newest);
    run("settings", settings);
    run("hidden", hidden);
    run("menu", menu);
    run("log", slowLog);
    run("monitor", monitorChanges);
    run("recreation", recreation);
    run("several", several);
    run("layers", [&](GPU &gpu) { layers(gpu, argv[1]); });
    run("end", [](GPU &) { deviceEnd(); });
    std::puts("PORT ok");
    return 0;
} catch (const std::exception &error) {
    std::fflush(stdout);
    std::fprintf(stderr, "PORT error=%s\n", error.what());
    _exit(1);
}
