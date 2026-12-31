// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyPortPresent.h"
#include "ReadyNativePresentLayers.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

namespace {

using Guard = std::unique_lock<std::mutex>;
constexpr uint64_t slow = 50000000, longFrame = 40000000;
enum { CLOSED = 1, NO_DEVICE = -19, UNSUPPORTED = -95 };
constexpr uint32_t chainImages = 8;

uint64_t uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

struct Device : ReadyPortDevice {
#define READY_PORT_COMMANDS(X) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) \
    X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdClearColorImage) X(CmdCopyImage) X(CmdBlitImage) X(CreateFence) \
    X(DestroyFence) X(ResetFences) X(WaitForFences) X(GetFenceStatus) X(QueueSubmit)
#define X(name) PFN_vk##name name = nullptr;
    READY_PORT_COMMANDS(X)
#undef X
    VkPhysicalDeviceMemoryProperties memory{};
    bool complete = true;

    explicit Device(const ReadyPortDevice &from) : ReadyPortDevice(from)
    {
#define X(name) name = reinterpret_cast<PFN_vk##name>(device_proc(device, "vk" #name)); complete &= name != nullptr;
        READY_PORT_COMMANDS(X)
#undef X
        const auto types = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            instance_proc(instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (types) types(physical, &memory);
    }

    VkResult image(VkFormat format, VkExtent2D extent, VkImageUsageFlags usage, const VkSwapchainCreateInfoKHR *from,
                   const VkImageFormatListCreateInfo *views, VkImage &out, VkDeviceMemory &block) const
    {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, views};
        if (from && (from->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {extent.width, extent.height, 1};
        info.mipLevels = 1;
        info.arrayLayers = from ? std::max(from->imageArrayLayers, 1u) : 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = usage;
        if (from) {
            info.sharingMode = from->imageSharingMode;
            info.queueFamilyIndexCount = from->queueFamilyIndexCount;
            info.pQueueFamilyIndices = from->pQueueFamilyIndices;
        }
        if (const auto result = CreateImage(device, &info, nullptr, &out)) return result;
        VkMemoryRequirements needs;
        GetImageMemoryRequirements(device, out, &needs);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, 0};
        for (; allocation.memoryTypeIndex < memory.memoryTypeCount; ++allocation.memoryTypeIndex)
            if ((needs.memoryTypeBits & (1u << allocation.memoryTypeIndex)) &&
                (memory.memoryTypes[allocation.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
        if (allocation.memoryTypeIndex == memory.memoryTypeCount) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (const auto result = AllocateMemory(device, &allocation, nullptr, &block)) return result;
        return BindImageMemory(device, out, block, 0);
    }
};

// The port's images of one epoch, in one device. The owner knows them by number.
struct Pool {
    enum Use { Free, Held, Given };
    struct Slot {
        ReadyScanoutImage scanout;
        Use use = Free; // Given: until the owner's `busy` says otherwise
    };
    const std::shared_ptr<Device> device;
    const VkExtent2D extent;
    const bool views; // an sRGB view of an image is possible
    std::vector<Slot> slots;
    std::vector<ReadyNativePresentLayers *> layers; // the last one is in use, for layered slots
    size_t layered = 0;
    uint64_t quiet = 0; // until then the monitor can still read what it was given

    Pool(std::shared_ptr<Device> d, VkExtent2D size, bool mutableFormat) : device(std::move(d)), extent(size), views(mutableFormat)
    {
        slots.reserve(READY_SCANOUT_BUFFERS);
    }
    ~Pool()
    {
        for (auto *entry : layers) ready_native_present_layers_destroy(entry);
        for (auto &slot : slots) drop(slot.scanout);
    }
    void drop(ReadyScanoutImage &image) const
    {
        if (image.image) device->DestroyImage(device->device, image.image, nullptr);
        if (image.memory) device->FreeMemory(device->device, image.memory, nullptr);
    }
    int take()
    {
        for (size_t i = 0; i < slots.size(); ++i)
            if (slots[i].use == Free) { slots[i].use = Held; return int(i); }
        return -1;
    }
};

enum class Use { Free, Acquired, Queued };
struct Image {
    VkImage image = VK_NULL_HANDLE, plain = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE, plainMemory = VK_NULL_HANDLE;
    VkCommandBuffer before = VK_NULL_HANDLE, after = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    Use use = Use::Free;
    uint64_t last = 0;
    std::shared_ptr<Pool> pool; // of the slot that waits for this picture
    int slot = -1;
};

struct Frame {
    enum Stage { Drawing, Drawn, Shown, Over, Ending };
    ReadyPortChain *chain;
    uint32_t image;
    std::shared_ptr<Pool> pool;
    int slot;
    bool ordered;
    uint64_t tag, number, submitted;
    bool tear = false; // the game allows tearing: immediate, not ordered
    Stage stage = Drawing;
    uint64_t serial = 0, drawn = 0, flip = 0;
    bool waited = false;
};

const char *modeName(bool ordered) { return ordered ? "fifo" : "newest"; }

// Low latency for every game, as NVIDIA's Low Latency Mode: 1 (on) lets the game
// prepare one picture while the GPU draws another, 2 (ultra) only when the GPU has
// finished the last one. READY_LOW_LATENCY (off|on|ultra) wins over the profile's
// latency.mode, which Ready publishes for the game being started. Read once.
unsigned lowLatency()
{
    static const unsigned mode = [] {
        const auto named = [](const char *v) -> int {
            if (!v || !*v) return -1;
            if (!strcmp(v, "ultra") || !strcmp(v, "2")) return 2;
            if (!strcmp(v, "on") || !strcmp(v, "1")) return 1;
            return 0;
        };
        int m = named(getenv("READY_LOW_LATENCY"));
        if (m < 0) {
            m = 0;
            using Shared = void *(*)();
            using Take = bool (*)(void *, uint64_t *, char *, size_t);
            const auto shared = reinterpret_cast<Shared>(dlsym(RTLD_DEFAULT, "ready_telemetry_shared"));
            const auto take = reinterpret_cast<Take>(dlsym(RTLD_DEFAULT, "ready_telemetry_take_tuning"));
            void *t = shared ? shared() : nullptr;
            static char text[4096];
            uint64_t seen = 0;
            if (t && take && take(t, &seen, text, sizeof(text))) {
                const char *line = strstr(text, "latency.mode=");
                if (line) m = std::max(0, named(std::string(line + 13, strcspn(line + 13, "\r\n")).c_str()));
            }
        }
        if (m) std::fprintf(stderr, "READY_PORT low_latency=%s\n", m == 2 ? "ultra" : "on");
        return unsigned(m);
    }();
    return mode;
}

} // namespace

struct ReadyPortChain {
    ReadyPort &owner;
    const std::shared_ptr<Device> device;
    const ReadyPortEvents events;
    const ReadyPresentationPolicy policy;
    const VkExtent2D extent;
    const VkFormat format;
    const bool synchronous;
    bool ordered = false; // its last picture had to reach the monitor, as with VSync
    size_t depth = 0;     // images that the game then uses at once. It can have one more
    std::shared_ptr<Pool> direct; // whose images these are
    VkCommandPool commands = VK_NULL_HANDLE;
    std::vector<Image> images;
    std::vector<VkImage> handles;
    VkResult error = VK_SUCCESS;
    bool presented = false;
    uint64_t entered = 0, blocked = 0; // the last present; how long acquire waited since
    uint64_t usual = 0;                // between two presents
    uint64_t frames = 0, flips = 0, copies = 0, unseen = 0, waits = 0, delay = 0, worst = 0, measured = 0;

    ReadyPortChain(ReadyPort &port, std::shared_ptr<Device> d, const ReadyPortEvents &calls, ReadyPresentationPolicy p,
                   const VkSwapchainCreateInfoKHR &info)
        : owner(port), device(std::move(d)), events(calls), policy(p), extent(info.imageExtent), format(info.imageFormat),
          synchronous(p.async_mode == READY_ASYNC_OFF || p.flight == 1) {}
    ~ReadyPortChain()
    {
        const auto &d = *device;
        for (auto &i : images) {
            if (i.fence) d.DestroyFence(d.device, i.fence, nullptr);
            if (i.plain) d.DestroyImage(d.device, i.plain, nullptr);
            if (i.plainMemory) d.FreeMemory(d.device, i.plainMemory, nullptr);
            if (direct) continue;
            if (i.image) d.DestroyImage(d.device, i.image, nullptr);
            if (i.memory) d.FreeMemory(d.device, i.memory, nullptr);
        }
        if (commands) d.DestroyCommandPool(d.device, commands, nullptr);
    }
    VkResult initialize(const VkSwapchainCreateInfoKHR &info, uint32_t count);
    VkResult copy(VkCommandBuffer cmd, const Image &from, VkImage to, VkExtent2D size) const;
    bool raw(VkExtent2D size) const
    {
        return extent.width == size.width && extent.height == size.height &&
            (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB);
    }
};

// The log can be a file, on a disk that is busy just when a picture was slow: a game that
// wrote the line itself has waited 613 ms for it, with its picture ready.
class Notes {
    std::mutex lock;
    std::condition_variable more;
    std::deque<std::string> lines;
    std::thread writer;
    bool ending = false;
    void write()
    {
        pthread_setname_np("ready.port.notes");
        for (Guard guard(lock);;) {
            more.wait(guard, [this] { return ending || !lines.empty(); });
            if (lines.empty()) return;
            const std::string line = std::move(lines.front());
            lines.pop_front();
            guard.unlock();
            std::fputs(line.c_str(), stderr);
            guard.lock();
        }
    }
public:
    void add(const char *line)
    {
        Guard guard(lock);
        if (lines.size() >= 64) return;
        lines.emplace_back(line);
        if (!writer.joinable()) writer = std::thread([this] { write(); });
        more.notify_one();
    }
    ~Notes()
    {
        { Guard guard(lock); ending = true; }
        more.notify_one();
        if (writer.joinable()) writer.join();
    }
};

// Two threads. The presenter waits for the GPU, and alone calls the port's open, add,
// show and close. The watcher sleeps on the owner's page. Everything is under `lock`,
// which no Vulkan wait, port call or event holds.
struct ReadyPort {
    ReadyScanoutPort port{};
    std::mutex lock;
    std::condition_variable changed;
    std::thread presenter, watcher;
    bool stopping = false;
    bool opened = false;    // the page can be read
    bool parked = true;     // the watcher does not read it
    bool refused = false;   // no image of this epoch can be shown
    bool stale = false;     // the epoch is over
    bool ordered = false;   // the last picture given must reach the monitor
    uint32_t epoch = 0;
    int status = CLOSED;
    ReadyScanoutMode mode{};
    ReadyScanoutState now{};
    std::shared_ptr<Pool> pool;
    std::list<Frame> frames;
    std::vector<ReadyPortChain *> chains; // in order of creation
    ReadyPortChain *front = nullptr;      // whose pictures are for the monitor
    std::vector<std::shared_ptr<Device>> devices;
    std::function<void(Guard &)> *job = nullptr;
    uint64_t serial = 0, count = 0, due = 0;
    std::string hud;

    uint64_t noted = 0;
    unsigned notes = 0;
    Notes log;

    // Why a game waited, at most four lines a second and 400 in all.
    void note(const ReadyPortChain &chain, const char *what, uint64_t waited)
    {
        const auto time = uptime();
        if (time - noted < 250000000 || notes >= 400) return;
        noted = time;
        ++notes;
        unsigned drawing = 0, drawn = 0, shown = 0, free = 0, held = 0, given = 0;
        for (const auto &f : frames) ++(f.stage == Frame::Drawing ? drawing : f.stage == Frame::Drawn ? drawn : shown);
        if (pool) for (const auto &s : pool->slots) ++(s.use == Pool::Free ? free : s.use == Pool::Held ? held : given);
        char line[512];
        std::snprintf(line, sizeof(line), "READY_PORT slow=%s ms=%.1f frames drawing=%u drawn=%u shown=%u images free=%u held=%u given=%u busy=%#x taken=%#x "
                     "queued=%#x direct=%u hidden=%u serial=%llu/%llu present=%llu\n", what, double(waited) / 1e6, drawing, drawn, shown, free, held,
                     given, now.busy, now.taken, now.queued, now.direct, now.hidden, (unsigned long long)now.serial, (unsigned long long)serial,
                     (unsigned long long)chain.frames);
        log.add(line);
    }

    uint64_t period() const { return 1000000000000ull / (mode.refresh_millihz ? mode.refresh_millihz : 60000); }

    // ---- with the lock

    void over(Frame &f, uint64_t flip)
    {
        f.stage = Frame::Over;
        f.flip = flip;
        ++(flip ? f.chain->flips : f.chain->unseen);
    }

    // Frames and swapchains keep the images they use.
    void retire()
    {
        if (pool) pool->quiet = uptime() + 4 * period();
        pool.reset();
    }

    // What the owner's page says now.
    void settle()
    {
        if (!opened || stale) return;
        port.state(port.context, &now);
        if (now.epoch != epoch) {
            stale = true;
            for (auto &f : frames) if (f.stage == Frame::Shown) over(f, 0);
            retire();
            return;
        }
        if (!pool) return;
        for (auto &f : frames) {
            if (f.stage != Frame::Shown) continue;
            const uint32_t bit = 1u << pool->slots[size_t(f.slot)].scanout.buffer;
            if (now.serial == f.serial) over(f, now.flip_ns);
            else if (now.serial > f.serial || !(now.busy & bit) || now.hidden) over(f, 0);
        }
        for (auto &slot : pool->slots)
            if (slot.use == Pool::Given && !(now.busy & (1u << slot.scanout.buffer))) slot.use = Pool::Free;
    }

    void deliver(Guard &guard)
    {
        for (;;) {
            const auto f = std::find_if(frames.begin(), frames.end(), [](const Frame &x) { return x.stage == Frame::Over; });
            if (f == frames.end()) return;
            f->stage = Frame::Ending;
            const auto &events = f->chain->events;
            guard.unlock();
            if (events.ended) events.ended(events.context, f->image, f->tag, f->flip);
            guard.lock();
            f->chain->images[f->image].use = Use::Free;
            frames.erase(f);
            changed.notify_all();
        }
    }

    void choose()
    {
        front = nullptr;
        for (auto *chain : chains) if (chain->presented) front = chain;
    }

    // Its pictures can go to the monitor.
    bool attached(const ReadyPortChain &chain) const
    {
        return pool && pool->device == chain.device && (!front || front == &chain || !chain.presented);
    }

    // The image that rested longest, or -1.
    int pick(const ReadyPortChain &chain) const
    {
        // Without an order, a finished picture that waits for the monitor is not the game's work
        // any more: the next one replaces it.
        const auto used = chain.ordered
            ? std::count_if(chain.images.begin(), chain.images.end(), [](const Image &i) { return i.use != Use::Free; })
            : std::count_if(chain.images.begin(), chain.images.end(), [](const Image &i) { return i.use == Use::Acquired; }) +
              std::count_if(frames.begin(), frames.end(), [&chain](const Frame &f) { return f.chain == &chain && f.stage == Frame::Drawing; });
        unsigned flight = chain.policy.flight;
        if (const unsigned low = lowLatency()) flight = std::min(flight ? flight : 3u, low == 2 ? 1u : 2u);
        if (flight && unsigned(used) >= flight) return -1;
        const bool own = chain.direct && chain.direct == pool;
        if (attached(chain)) {
            // In order, the game uses as many images as it asked for, or its pictures would queue
            // longer. The others are for the time in which the library reads one of them. When
            // pictures replace each other it uses all of them, and never waits for a refresh.
            const size_t free = size_t(std::count_if(pool->slots.begin(), pool->slots.end(), [](const Pool::Slot &s) { return s.use == Pool::Free; }));
            const size_t depth = own ? chain.depth : std::max<size_t>(chain.depth, 3); // copies need one for the next
            size_t spare = chain.ordered && pool->slots.size() > depth ? pool->slots.size() - depth : 0;
            if (spare && now.taken) --spare;
            if (free <= spare) return -1;
        }
        const bool busy = own || (chain.direct && uptime() < chain.direct->quiet);
        int best = -1;
        for (size_t i = 0; i < chain.images.size(); ++i) {
            if (chain.images[i].use != Use::Free || (busy && chain.direct->slots[i].use != Pool::Free)) continue;
            if (best < 0 || chain.images[i].last < chain.images[size_t(best)].last) best = int(i);
        }
        return best;
    }

    void release(Image &image)
    {
        if (image.pool && image.pool->slots[size_t(image.slot)].use == Pool::Held) image.pool->slots[size_t(image.slot)].use = Pool::Free;
        image.pool.reset();
        image.slot = -1;
    }

    template<class Ready> VkResult until(Guard &guard, uint64_t timeout, Ready ready)
    {
        const auto start = uptime();
        while (!ready()) {
            const auto past = uptime() - start;
            if (past >= timeout) return timeout ? VK_TIMEOUT : VK_NOT_READY;
            // Time alone can make an image ready: see Pool::quiet.
            changed.wait_for(guard, std::chrono::nanoseconds(std::min<uint64_t>(timeout - past, 100000000)));
        }
        return VK_SUCCESS;
    }

    // ---- presenter thread, with the lock on entry and return

    int openPort(Guard &guard)
    {
        ReadyScanoutMode next{};
        guard.unlock();
        const int rc = port.open(port.context, &next);
        ReadyScanoutState first{};
        if (!rc || rc == NO_DEVICE) port.state(port.context, &first);
        guard.lock();
        if (rc != status || !rc)
            std::fprintf(stderr, "READY_PORT monitor=%ux%u@%u epoch=%u status=%d\n", next.width, next.height, next.refresh_millihz,
                         rc ? first.epoch : next.epoch, rc);
        status = rc;
        opened = !rc || rc == NO_DEVICE;
        refused = ordered = false;
        epoch = rc ? first.epoch : next.epoch;
        stale = opened && first.epoch != epoch;
        if (!rc) mode = next;
        now = first;
        changed.notify_all();
        return rc;
    }

    void closePort(Guard &guard)
    {
        if (!opened) return;
        opened = false;
        while (!parked) {
            port.interrupt(port.context);
            changed.wait_for(guard, std::chrono::milliseconds(2));
        }
        for (auto &f : frames) if (f.stage == Frame::Shown) over(f, 0);
        retire();
        status = CLOSED;
        guard.unlock();
        port.close(port.context); // the library has the monitor again
        guard.lock();
    }

    void build(Guard &guard, std::shared_ptr<Device> device, size_t wanted)
    {
        auto next = pool && pool->device == device ? pool : nullptr;
        const VkExtent2D extent{mode.width, mode.height};
        size_t have = next ? next->slots.size() : 0;
        VkImageCreateFlags flags = !next || next->views ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        std::vector<ReadyScanoutImage> added;
        guard.unlock();
        int rc = 0;
        while (have + added.size() < std::min<size_t>(wanted, READY_SCANOUT_BUFFERS)) {
            const ReadyScanoutDevice target{device->instance, device->physical, device->device, device->instance_proc,
                device->device_proc, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, flags};
            ReadyScanoutImage image{};
            rc = port.add(port.context, &target, &image);
            if (!rc) { added.push_back(image); continue; }
            if (rc != UNSUPPORTED || !flags || next || !added.empty()) break;
            flags = 0;
        }
        guard.lock();
        if (!next) next = std::make_shared<Pool>(device, extent, flags != 0);
        for (const auto &image : added) next->slots.push_back({image});
        settle();
        if (stale) return; // the images go with `next`
        if (rc) std::fprintf(stderr, "READY_PORT images=%zu of %zu status=%d\n", next->slots.size(), wanted, rc);
        if (next->slots.size() >= 2) pool = next;
        else refused = true;
    }

    // The front swapchain's device takes the monitor over.
    void adopt(Guard &guard, std::shared_ptr<Device> device, size_t wanted)
    {
        if (pool && pool->device != device) closePort(guard);
        if (!opened || stale) (void)openPort(guard);
        if (!status && !refused && (!pool || pool->slots.size() < wanted)) build(guard, device, wanted);
    }

    // The monitor, the next flip and the library can hold one each. In order, one is left to
    // draw into. Otherwise the game goes on at its own rate: one that waits for the flip after
    // the next and three for its GPU, of which the library takes one while its menu is open.
    static size_t slotsFor(const ReadyPortChain &chain)
    {
        return std::clamp<size_t>(chain.depth, chain.synchronous || chain.policy.mode == READY_MODE_FIFO ? 4 : 6, READY_SCANOUT_BUFFERS);
    }

    // One step for the oldest picture. False: nothing to do before something changes.
    bool advance(Guard &guard)
    {
        if (job) {
            (*job)(guard);
            job = nullptr;
            changed.notify_all();
            return true;
        }
        if (opened && stale) {
            if (openPort(guard) || chains.empty()) return true;
            const auto *chain = front ? front : chains.back();
            build(guard, chain->device, slotsFor(*chain));
            return true;
        }
        const auto f = std::find_if(frames.begin(), frames.end(), [](const Frame &x) { return x.stage <= Frame::Drawn; });
        if (f == frames.end()) return false;
        auto &chain = *f->chain;
        const auto &d = *chain.device;
        if (f->stage == Frame::Drawing) {
            const VkFence fence = chain.images[f->image].fence;
            guard.unlock();
            auto result = d.WaitForFences(d.device, 1, &fence, VK_TRUE, 100000000);
            if (result == VK_TIMEOUT && d.GetFenceStatus(d.device, fence) == VK_SUCCESS) result = VK_SUCCESS;
            if (result == VK_TIMEOUT && uptime() - f->submitted > 10000000000) result = VK_ERROR_DEVICE_LOST;
            if (result != VK_TIMEOUT && chain.events.drawn) chain.events.drawn(chain.events.context, f->image, f->tag, result);
            guard.lock();
            if (result == VK_TIMEOUT) return true;
            f->stage = Frame::Drawn;
            f->drawn = uptime();
            if (f->drawn - f->submitted > slow) note(chain, "gpu", f->drawn - f->submitted);
            if (result) {
                std::fprintf(stderr, "READY_PORT frame=%llu GPU wait=%d\n", (unsigned long long)f->number, result);
                chain.error = result;
                discard(*f);
                deliver(guard);
            }
            return true;
        }
        const auto next = std::find_if(std::next(f), frames.end(),
            [&chain](const Frame &x) { return x.stage <= Frame::Drawn && x.chain == &chain; });
        if (!f->ordered && next != frames.end() &&
            d.GetFenceStatus(d.device, chain.images[next->image].fence) == VK_SUCCESS) {
            discard(*f); // a newer picture is finished
            deliver(guard);
            return true;
        }
        const bool visible = f->slot >= 0 && f->pool == pool && &chain == front;
        if (!visible) {
            if (&chain == front && (!pool || pool->device != chain.device) && !refused && (!status || status == CLOSED))
                adopt(guard, chain.device, slotsFor(chain));
            if (f->ordered && !onTime(guard)) return true;
            paced(uptime());
            discard(*f);
            deliver(guard);
            return true;
        }
        settle();
        if (f->pool != pool) return true;
        // Behind another program `queued` may stay: that flip comes when the program leaves.
        if (ordered && now.queued && !now.hidden) { f->waited = true; return false; }
        if (ordered && now.hidden && !onTime(guard)) return true;
        const auto started = uptime();
        auto &slot = pool->slots[size_t(f->slot)];
        const uint32_t buffer = slot.scanout.buffer;
        f->serial = ++serial;
        guard.unlock();
        const int rc = port.show(port.context, buffer | (f->tear ? READY_SCANOUT_SHOW_TEAR : 0u), f->serial);
        guard.lock();
        if (const auto took = uptime() - started; took > slow) note(chain, "show-request", took);
        if (f->waited && started - f->drawn > slow) note(chain, "earlier-flip", started - f->drawn);
        if (rc || f->pool != pool) {
            if (rc) std::fprintf(stderr, "READY_PORT show=%d\n", rc);
            discard(*f);
        } else {
            if (f->waited) ++chain.waits;
            else {
                const auto late = started - f->drawn;
                chain.delay += late;
                chain.worst = std::max(chain.worst, late);
                ++chain.measured;
            }
            f->stage = Frame::Shown;
            slot.use = Pool::Given;
            ordered = f->ordered;
            paced(started);
            settle();
        }
        deliver(guard);
        return true;
    }

    // Without a flip to wait for, a clock keeps the pace of the monitor.
    bool onTime(Guard &guard)
    {
        const auto time = uptime();
        if (time >= due) return true;
        changed.wait_for(guard, std::chrono::nanoseconds(due - time));
        return uptime() >= due;
    }

    // A late wake-up does not move the next refresh.
    void paced(uint64_t time) { due = (due + period() > time ? due : time) + period(); }

    void discard(Frame &f)
    {
        if (f.slot >= 0 && f.pool->slots[size_t(f.slot)].use == Pool::Held) f.pool->slots[size_t(f.slot)].use = Pool::Free;
        over(f, 0);
    }

    void present()
    {
        pthread_setname_np("ready.port.present");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        Guard guard(lock);
        while (!stopping) if (!advance(guard)) changed.wait(guard);
        closePort(guard);
        deliver(guard);
    }

    void watch()
    {
        pthread_setname_np("ready.port.flip");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        Guard guard(lock);
        for (;;) {
            changed.wait(guard, [this] { return stopping || (opened && !stale); });
            if (stopping) return;
            const uint32_t seen = now.sequence;
            parked = false;
            guard.unlock();
            port.wait(port.context, seen, 1000000000);
            guard.lock();
            parked = true;
            settle();
            deliver(guard);
            if (now.sequence != seen || stale || !opened) changed.notify_all();
        }
    }

    void run(std::function<void(Guard &)> work)
    {
        Guard guard(lock);
        changed.wait(guard, [this] { return !job; });
        bool done = false;
        std::function<void(Guard &)> task = [&](Guard &held) { work(held); done = true; };
        job = &task;
        changed.notify_all();
        changed.wait(guard, [&] { return done; });
    }
};

VkResult ReadyPortChain::initialize(const VkSwapchainCreateInfoKHR &info, uint32_t count)
{
    const auto &d = *device;
    images.resize(count);
    const VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, d.family};
    if (const auto result = d.CreateCommandPool(d.device, &poolInfo, nullptr, &commands)) return result;
    const VkImageFormatListCreateInfo *list = nullptr;
    for (auto *next = static_cast<const VkBaseInStructure *>(info.pNext); next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) list = reinterpret_cast<const VkImageFormatListCreateInfo *>(next);
    VkImageFormatListCreateInfo views{};
    if (list) { views = *list; views.pNext = nullptr; }
    const bool srgb = format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB;
    for (uint32_t i = 0; i < count; ++i) {
        auto &image = images[i];
        if (direct) image.image = direct->slots[i].scanout.image;
        else if (const auto result = d.image(format, extent, info.imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &info,
                                             list ? &views : nullptr, image.image, image.memory)) return result;
        // A blit of an sRGB image would decode it. Scale the encoded values, as for UNORM.
        if (srgb) {
            const auto twin = format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
            if (const auto result = d.image(twin, extent, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, nullptr,
                                            nullptr, image.plain, image.plainMemory)) return result;
        }
        const VkCommandBufferAllocateInfo buffers{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, commands,
            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        VkCommandBuffer pair[2];
        if (const auto result = d.AllocateCommandBuffers(d.device, &buffers, pair)) return result;
        image.before = pair[0];
        image.after = pair[1];
        const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (const auto result = d.CreateFence(d.device, &fence, nullptr, &image.fence)) return result;
        handles.push_back(image.image);
    }
    return VK_SUCCESS;
}

// The game's image, in PRESENT_SRC before and after, into the port's image.
VkResult ReadyPortChain::copy(VkCommandBuffer cmd, const Image &from, VkImage to, VkExtent2D size) const
{
    const auto &d = *device;
    const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const auto move = [&](VkImage image, VkImageLayout old, VkImageLayout next, VkAccessFlags source, VkAccessFlags target) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = source;
        b.dstAccessMask = target;
        b.oldLayout = old;
        b.newLayout = next;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = range;
        return b;
    };
    const auto barrier = [&](std::vector<VkImageMemoryBarrier> list, VkPipelineStageFlags source, VkPipelineStageFlags target) {
        d.CmdPipelineBarrier(cmd, source, target, 0, 0, nullptr, 0, nullptr, uint32_t(list.size()), list.data());
    };
    constexpr auto SRC = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DST = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    constexpr auto NONE = VK_IMAGE_LAYOUT_UNDEFINED, SHOW = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    constexpr auto TRANSFER = VK_PIPELINE_STAGE_TRANSFER_BIT, ALL = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkImageCopy whole{layer, {}, layer, {}, {extent.width, extent.height, 1}};
    barrier({move(from.image, SHOW, SRC, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
             move(to, NONE, DST, 0, VK_ACCESS_TRANSFER_WRITE_BIT)}, ALL, TRANSFER);
    if (raw(size)) d.CmdCopyImage(cmd, from.image, SRC, to, DST, 1, &whole);
    else {
        VkImage source = from.image;
        if (from.plain) {
            source = from.plain;
            barrier({move(source, NONE, DST, 0, VK_ACCESS_TRANSFER_WRITE_BIT)}, TRANSFER, TRANSFER);
            d.CmdCopyImage(cmd, from.image, SRC, source, DST, 1, &whole);
            barrier({move(source, DST, SRC, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT)}, TRANSFER, TRANSFER);
        }
        const auto target = ready_port_fit(extent, size);
        if (target.extent.width != size.width || target.extent.height != size.height) {
            const VkClearColorValue black{{0, 0, 0, 1}};
            d.CmdClearColorImage(cmd, to, DST, &black, 1, &range);
            barrier({move(to, DST, DST, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT)}, TRANSFER, TRANSFER);
        }
        const VkOffset3D corner{target.offset.x, target.offset.y, 0};
        const VkImageBlit scale{layer, {{0, 0, 0}, {int32_t(extent.width), int32_t(extent.height), 1}}, layer,
            {corner, {corner.x + int32_t(target.extent.width), corner.y + int32_t(target.extent.height), 1}}};
        const bool same = target.extent.width == extent.width && target.extent.height == extent.height;
        d.CmdBlitImage(cmd, source, SRC, to, DST, 1, &scale, same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    barrier({move(from.image, SRC, SHOW, VK_ACCESS_TRANSFER_READ_BIT, 0),
             move(to, DST, SHOW, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)}, TRANSFER, ALL);
    return VK_SUCCESS;
}

namespace {

ReadyPort *create(ReadyOpenScanoutPort open)
{
    auto port = std::make_unique<ReadyPort>();
    port->port.version = READY_SCANOUT_VERSION;
    port->port.size = sizeof(port->port);
    if (!open || open(&port->port)) {
        std::fprintf(stderr, "READY_PORT unavailable\n");
        return nullptr;
    }
    port->presenter = std::thread([p = port.get()] { p->present(); });
    port->watcher = std::thread([p = port.get()] { p->watch(); });
    return port.release();
}

void destroy(ReadyPort *p)
{
    if (!p) return;
    {
        Guard guard(p->lock);
        p->stopping = true;
        p->changed.notify_all();
    }
    p->presenter.join();
    p->watcher.join();
    delete p;
}

int mode(ReadyPort *p, unsigned wait, ReadyScanoutMode *out, ReadyScanoutOutputs *outputs)
{
    bool closed;
    { Guard guard(p->lock); closed = !p->opened && p->status == CLOSED; }
    if (closed) p->run([p](Guard &guard) { if (!p->opened) (void)p->openPort(guard); });
    Guard guard(p->lock);
    (void)p->until(guard, uint64_t(wait) * 1000000, [p] { return (!p->status && !p->stale) || !p->opened; });
    if (out) *out = p->mode;
    const int status = p->stale ? NO_DEVICE : p->status;
    if (outputs) {
        *outputs = {};
        if (!status) p->port.outputs(p->port.context, outputs);
    }
    return status;
}

const char *const *extensions(ReadyPort *p, uint32_t *count)
{
    *count = p->port.extension_count;
    return p->port.extensions;
}

void hud(ReadyPort *p, const char *path)
{
    Guard guard(p->lock);
    p->hud = path ? path : "";
}

void deviceGone(ReadyPort *p, VkDevice device)
{
    p->run([p, device](Guard &guard) {
        if (p->pool && p->pool->device->device == device) p->closePort(guard);
        auto &all = p->devices;
        all.erase(std::remove_if(all.begin(), all.end(), [device](const auto &d) { return d->device == device; }), all.end());
    });
}

VkResult swapchain(ReadyPort *p, const ReadyPortDevice *given, const VkSwapchainCreateInfoKHR *info, ReadyPresentationPolicy policy,
                   const ReadyPortEvents *events, ReadyPortChain **out)
{
    *out = nullptr;
    const bool known = info->imageFormat == VK_FORMAT_B8G8R8A8_UNORM || info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB ||
        info->imageFormat == VK_FORMAT_R8G8B8A8_UNORM || info->imageFormat == VK_FORMAT_R8G8B8A8_SRGB;
    if (!known || info->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (!info->imageExtent.width || !info->imageExtent.height || info->minImageCount > chainImages) return VK_ERROR_INITIALIZATION_FAILED;
    try {
        std::shared_ptr<Device> device;
        {
            Guard guard(p->lock);
            for (const auto &d : p->devices) if (d->device == given->device) device = d;
            if (!device) {
                device = std::make_shared<Device>(*given);
                if (!device->complete) return VK_ERROR_INITIALIZATION_FAILED;
                p->devices.push_back(device);
            }
        }
        auto chain = std::make_unique<ReadyPortChain>(*p, device, *events, policy, *info);
        // One on the monitor, one that waits for its flip, one to draw. Pictures that
        // replace each other need a fourth, or the game waits for its own GPU.
        const bool ordered = chain->synchronous || policy.mode == READY_MODE_FIFO ||
            (!policy.mode && (info->presentMode == VK_PRESENT_MODE_FIFO_KHR || info->presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR));
        uint32_t count = std::max(info->minImageCount, policy.images ? policy.images : ordered ? 3u : 4u);
        count = std::clamp(count, 2u, chainImages);
        chain->ordered = ordered;
        chain->depth = count;
        std::shared_ptr<Pool> pool;
        p->run([&](Guard &guard) {
            // Another device keeps the monitor until a picture of this one is presented.
            if (!p->pool || p->pool->device == device || p->chains.empty())
                p->adopt(guard, device, ReadyPort::slotsFor(*chain));
            if (p->pool && p->pool->device == device) pool = p->pool;
        });
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const bool views = info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
        bool listed = true; // the port's images have views in these two formats
        for (auto *next = static_cast<const VkBaseInStructure *>(info->pNext); views && next; next = next->pNext) {
            if (next->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) continue;
            const auto &list = *reinterpret_cast<const VkImageFormatListCreateInfo *>(next);
            listed = std::all_of(list.pViewFormats, list.pViewFormats + list.viewFormatCount,
                [](VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; });
        }
        constexpr VkSwapchainCreateFlagsKHR other = VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR |
            VK_SWAPCHAIN_CREATE_SPLIT_INSTANCE_BIND_REGIONS_BIT_KHR;
        if (pool && info->imageFormat == VK_FORMAT_B8G8R8A8_UNORM && info->imageExtent.width == pool->extent.width &&
            info->imageExtent.height == pool->extent.height && !(info->imageUsage & ~usage) && !(info->flags & other) &&
            (!views || (pool->views && listed)) && info->imageArrayLayers <= 1 && info->imageSharingMode == VK_SHARING_MODE_EXCLUSIVE &&
            count <= pool->slots.size()) chain->direct = pool;
        if (chain->direct) count = uint32_t(pool->slots.size()); // see pick()
        if (const auto result = chain->initialize(*info, count)) return result;
        std::fprintf(stderr, "READY_PORT swapchain=%p path=%s game=%ux%u format=%d monitor=%ux%u images=%u depth=%zu mode=%s flight=%u sync=%d\n",
                     static_cast<void *>(chain.get()), chain->direct ? "direct" : chain->raw({p->mode.width, p->mode.height}) ? "copy" : "scale",
                     info->imageExtent.width, info->imageExtent.height, info->imageFormat, p->mode.width, p->mode.height, count, chain->depth,
                     modeName(ordered), policy.flight, chain->synchronous);
        Guard guard(p->lock);
        p->chains.push_back(chain.get());
        *out = chain.release();
        return VK_SUCCESS;
    } catch (const std::bad_alloc &) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

void release(ReadyPortChain *chain)
{
    if (!chain) return;
    auto &p = chain->owner;
    Guard guard(p.lock);
    p.changed.wait(guard, [&] {
        return std::none_of(p.frames.begin(), p.frames.end(), [chain](const Frame &f) { return f.chain == chain; });
    });
    for (auto &image : chain->images) p.release(image);
    p.chains.erase(std::find(p.chains.begin(), p.chains.end(), chain));
    p.choose();
    std::fprintf(stderr, "READY_PORT swapchain=%p ended presents=%llu flips=%llu unseen=%llu copies=%llu paced=%llu ready_to_show_us=%.0f/%.0f\n",
                 static_cast<void *>(chain), (unsigned long long)chain->frames, (unsigned long long)chain->flips,
                 (unsigned long long)chain->unseen, (unsigned long long)chain->copies, (unsigned long long)chain->waits,
                 chain->measured ? double(chain->delay) / double(chain->measured) / 1000 : 0, double(chain->worst) / 1000);
    p.changed.notify_all();
    guard.unlock();
    delete chain;
}

uint32_t images(ReadyPortChain *chain, const VkImage **out)
{
    *out = chain->handles.data();
    return uint32_t(chain->handles.size());
}

VkResult wait(ReadyPortChain *chain, uint64_t timeout)
{
    auto &p = chain->owner;
    Guard guard(p.lock);
    const auto started = uptime();
    const auto result = p.until(guard, timeout, [&] { return chain->error || p.pick(*chain) >= 0; });
    const auto waited = uptime() - started;
    chain->blocked += waited;
    if (waited > slow) p.note(*chain, "no-free-image", waited);
    return result ? result : chain->error;
}

VkResult acquire(ReadyPortChain *chain, uint64_t timeout, uint32_t *index)
{
    auto &p = chain->owner;
    Guard guard(p.lock);
    int found = -1;
    const auto started = uptime();
    const auto result = p.until(guard, timeout, [&] { return chain->error || (found = p.pick(*chain)) >= 0; });
    const auto waited = uptime() - started;
    chain->blocked += waited;
    if (waited > slow) p.note(*chain, "no-free-image", waited);
    if (result) return result;
    if (chain->error) return chain->error;
    auto &image = chain->images[size_t(found)];
    image.use = Use::Acquired;
    if (chain->direct && chain->direct == p.pool) {
        image.pool = p.pool;
        image.slot = found;
        p.pool->slots[size_t(found)].use = Pool::Held;
    } else if (p.attached(*chain)) {
        image.slot = p.pool->take();
        image.pool = p.pool;
    }
    *index = uint32_t(found);
    return VK_SUCCESS;
}

void cancel(ReadyPortChain *chain, uint32_t index)
{
    auto &p = chain->owner;
    Guard guard(p.lock);
    if (index >= chain->images.size() || chain->images[index].use != Use::Acquired) return;
    p.release(chain->images[index]);
    chain->images[index].use = Use::Free;
    p.changed.notify_all();
}

VkResult present(ReadyPortChain *chain, uint32_t index, VkPresentModeKHR wanted, uint32_t waitCount, const VkSemaphore *waits,
                 uint64_t tag, bool record)
{
    auto &p = chain->owner;
    const auto &d = *chain->device;
    Guard guard(p.lock);
    if (index >= chain->images.size() || chain->images[index].use != Use::Acquired) return VK_ERROR_OUT_OF_DATE_KHR;
    if (chain->error) return chain->error;
    // A long frame without a wait of the port's is the game's own, or of whatever else holds it.
    const auto entered = uptime(), gap = chain->entered ? entered - chain->entered : 0;
    if (gap > longFrame && gap > 3 * chain->usual && chain->usual) {
        char what[64];
        std::snprintf(what, sizeof(what), "frame acquire_ms=%.1f", double(chain->blocked) / 1e6);
        p.note(*chain, what, gap);
    }
    // One stop moves it little, a game that has become slow is the usual one soon.
    if (gap) chain->usual = chain->usual ? (chain->usual * 15 + std::min(gap, 4 * chain->usual)) / 16 : gap;
    chain->entered = entered;
    chain->blocked = 0;
    auto &image = chain->images[index];
    if (!chain->presented) {
        chain->presented = true;
        p.choose();
    }
    if (image.pool && image.pool != p.pool) p.release(image); // the monitor changed meanwhile
    if (!image.pool && p.attached(*chain)) {
        image.slot = p.pool->take();
        if (image.slot >= 0) image.pool = p.pool;
    }
    const auto pool = image.pool;
    const int slot = image.slot;
    image.pool.reset();
    image.slot = -1;
    image.use = Use::Queued;
    const std::string path = p.hud;
    guard.unlock();

    const auto &events = chain->events;
    record = record && events.record;
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    VkResult result = d.ResetFences(d.device, 1, &image.fence);
    VkCommandBuffer list[3];
    uint32_t count = 0;
    const bool copied = pool && pool != chain->direct;
    if (!result && (copied || record)) {
        if (!(result = d.ResetCommandBuffer(image.before, 0))) result = d.BeginCommandBuffer(image.before, &begin);
        if (!result) {
            if (record) events.record(events.context, image.before, index, false);
            if (copied) result = chain->copy(image.before, image, pool->slots[size_t(slot)].scanout.image, pool->extent);
            if (const auto end = d.EndCommandBuffer(image.before); !result) result = end;
            list[count++] = image.before;
        }
    }
    if (!result && (pool || record)) {
        if (!(result = d.ResetCommandBuffer(image.after, 0))) result = d.BeginCommandBuffer(image.after, &begin);
        if (!result) {
            if (record) events.record(events.context, image.after, index, true);
            if (pool) { // for the monitor and for the library's device. Its next user starts from UNDEFINED
                VkImageMemoryBarrier give{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                give.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                give.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                give.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                give.srcQueueFamilyIndex = d.family;
                give.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
                give.image = pool->slots[size_t(slot)].scanout.image;
                give.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                d.CmdPipelineBarrier(image.after, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &give);
            }
            result = d.EndCommandBuffer(image.after);
        }
    }
    std::vector<VkPipelineStageFlags> stages(waitCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (d.lock) d.lock(d.context);
    if (!result) {
        // Ready's layers go over the picture, at the size of the monitor.
        ReadyNativePresentLayers *layers = nullptr;
        if (pool && !path.empty()) {
            std::vector<VkImage> targets;
            guard.lock();
            for (const auto &s : pool->slots) targets.push_back(s.scanout.image);
            guard.unlock();
            if (pool->layered != targets.size()) {
                pool->layers.push_back(ready_native_present_layers_create(path.c_str(), d.device, d.device_proc, &d.memory, VK_NULL_HANDLE,
                    VK_FORMAT_B8G8R8A8_UNORM, pool->extent, d.family, targets.data(), uint32_t(targets.size())));
                pool->layered = targets.size();
            }
            layers = pool->layers.back();
        }
        const VkCommandBuffer paint = layers ? ready_native_present_layers_record(layers, uint32_t(slot)) : VK_NULL_HANDLE;
        if (paint) list[count++] = paint;
        if (pool || record) list[count++] = image.after;
        const VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, waitCount, waits, stages.data(), count, list, 0, nullptr};
        result = d.QueueSubmit(d.queue, 1, &submit, image.fence);
        if (!result && paint) ready_native_present_layers_recorded(layers);
    }
    if (d.unlock) d.unlock(d.context);

    guard.lock();
    if (result) {
        if (pool) pool->slots[size_t(slot)].use = Pool::Free;
        image.use = Use::Free;
        p.changed.notify_all();
        return result;
    }
    const auto chosen = chain->policy.mode;
    const bool ordered = chain->synchronous || chosen == READY_MODE_FIFO ||
        (!chosen && (wanted == VK_PRESENT_MODE_FIFO_KHR || wanted == VK_PRESENT_MODE_FIFO_RELAXED_KHR));
    chain->ordered = ordered;
    const uint64_t number = image.last = ++p.count;
    p.frames.push_back({chain, index, pool, slot, ordered, tag, number, uptime()});
    p.frames.back().tear = !ordered && (chosen == READY_MODE_IMMEDIATE || (!chosen && wanted == VK_PRESENT_MODE_IMMEDIATE_KHR));
    ++chain->frames;
    chain->copies += copied;
    p.changed.notify_all();
    if (chain->synchronous)
        (void)p.until(guard, 2000000000, [&] { return chain->error || image.use != Use::Queued || image.last != number; });
    return chain->error;
}

} // namespace

extern "C" const ReadyPortAPI *ready_port_api_v1(void)
{
    static const ReadyPortAPI api{create, destroy, mode, extensions, hud, deviceGone, swapchain, release, images, wait, acquire, cancel, present};
    return &api;
}
