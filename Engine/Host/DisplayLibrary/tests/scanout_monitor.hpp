// SPDX-License-Identifier: GPL-3.0-only
// A monitor made of a clock, behind the real scanout broker. Offline tests only.
#pragma once
extern "C" {
#include "scanout_cpu.h"
}
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <signal.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <vector>

inline void ensure(bool ok, const std::string &why) { if (!ok) throw std::runtime_error(why); }
inline uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
inline uint64_t digest(const uint8_t *data, size_t size)
{
    uint64_t hash = 1469598103934665603ull, word;
    for (size_t i = 0; i + 8 <= size; i += 8) { std::memcpy(&word, data + i, 8); hash = (hash ^ word) * 1099511628211ull; }
    return hash;
}

// A panel: one framebuffer, read at every refresh of a fixed clock.
class Panel {
    struct Image { const uint8_t *data; size_t bytes; uint32_t offset, pitch; };
    std::mutex lock;
    std::map<uint32_t, Image> images;
    uint32_t next = 1, plane = 0, pending = 0;
    uint64_t pendingAt = 0;
    uint64_t period, began = now();
    uint64_t contents = 0;

public:
    uint32_t width, height, millihz;
    uint64_t torn = 0;
    bool failing = false;
    void (*flipped)() = nullptr; // after each flip, before the broker knows
    std::vector<uint64_t> flips; // refresh numbers
    ReadyKmsOutput output{};

    Panel(uint32_t w, uint32_t h, uint32_t hz) : period(1000000000000ull / hz), width(w), height(h), millihz(hz)
    {
        output.version = READY_KMS_OUTPUT_VERSION;
        output.size = sizeof(output);
        output.width = w;
        output.height = h;
        output.context = this;
        output.modifiers = [](void *, uint32_t, uint64_t *out, size_t capacity) -> size_t {
            if (out && capacity) *out = 0;
            return 1;
        };
        output.import_image = [](void *, const ReadyKmsImage *, uint32_t *) { return -22; }; // see import()
        output.close_framebuffer = [](void *context, uint32_t framebuffer) {
            auto &p = *static_cast<Panel *>(context);
            std::lock_guard guard(p.lock);
            if (framebuffer != p.plane) p.forget(framebuffer); // a plane keeps what it shows
            return 0;
        };
        output.submit = [](void *context, uint32_t framebuffer, int, int *fence) {
            auto &p = *static_cast<Panel *>(context);
            std::lock_guard guard(p.lock);
            if (p.failing) return -19;
            if (!p.images.count(framebuffer)) return -22;
            const uint64_t refresh = (now() - p.began) / p.period + 1;
            p.pending = framebuffer;
            p.pendingAt = p.began + refresh * p.period;
            p.flips.push_back(refresh);
            *fence = 1;
            return 0;
        };
        output.close_fd = [](int) {};
        output.close = [](void *) {};
    }

    void forget(uint32_t framebuffer)
    {
        const auto found = images.find(framebuffer);
        if (found == images.end()) return;
        munmap(const_cast<uint8_t *>(found->second.data), found->second.bytes);
        images.erase(found);
    }

    // The broker runs this in place of wait_fence, which has no context.
    int settle()
    {
        uint64_t due;
        { std::lock_guard guard(lock); due = pendingAt; }
        while (now() < due) std::this_thread::sleep_for(std::chrono::microseconds(100));
        change();
        if (flipped) flipped();
        return 1;
    }
    void change()
    {
        std::lock_guard guard(lock);
        if (plane && images.count(plane)) {
            // Whoever draws into a visible image is caught here.
            if (hash(plane) != contents) ++torn;
        }
        plane = pending;
        contents = hash(plane);
    }
    uint64_t hash(uint32_t framebuffer) const { const auto &i = images.at(framebuffer); return digest(i.data + i.offset, size_t(i.pitch) * height); }

    // Another mode, between two outputs of the broker.
    void change(uint32_t w, uint32_t h, uint32_t hz)
    {
        std::lock_guard guard(lock);
        output.width = width = w;
        output.height = height = h;
        millihz = hz;
        period = 1000000000000ull / hz;
        plane = 0; // dark until the first flip
    }

    int import(const RKScanoutImage *image, int source, uint32_t *framebuffer)
    {
        const size_t bytes = size_t(image->reserved) * 16384;
        void *data = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, source, 0);
        if (data == MAP_FAILED) return -12;
        std::lock_guard guard(lock);
        images[next] = {static_cast<uint8_t *>(data), bytes, image->offset, image->pitch};
        *framebuffer = next++;
        return 0;
    }

    size_t shown() { std::lock_guard guard(lock); return flips.size(); }
    uint64_t picture() { std::lock_guard guard(lock); return contents; }
    std::vector<uint8_t> photo()
    {
        std::lock_guard guard(lock);
        std::vector<uint8_t> out(size_t(width) * 4 * height);
        const auto &i = images.at(plane);
        for (uint32_t y = 0; y < height; ++y)
            std::memcpy(out.data() + size_t(y) * width * 4, i.data + i.offset + size_t(y) * i.pitch, size_t(width) * 4);
        return out;
    }
};

inline Panel *panel;

// What the shared owner does for one client, over a plain socket.
class Service {
    RKScanout *const broker;
    int listener = -1;
    std::thread thread;
public:
    std::filesystem::path path;
    std::vector<std::thread> clients;
    std::atomic<uint64_t> requests{0}, games{0}, recorder{0}; // of the library, of the games, of the recorder
    std::atomic<int> library{-1};
    std::atomic<unsigned> pageLoans{0}; // images of pages that the library has fetched
    std::atomic<uint64_t> takenAt{0}, held{0}, taken{0}; // the library's takes; the longest until it showed a picture with it

    // As when the library's process dies: its connection ends in the middle of anything.
    void cut() { if (const int fd = library; fd >= 0) shutdown(fd, SHUT_RDWR); }

    Service(RKScanout *scanout, const std::filesystem::path &at) : broker(scanout), path(at)
    {
        signal(SIGPIPE, SIG_IGN); // the real owner sends with MSG_NOSIGNAL
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
        listener = socket(AF_UNIX, SOCK_STREAM, 0);
        ensure(!bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) && !listen(listener, 4), "service socket");
        thread = std::thread([this] {
            for (int fd; (fd = accept(listener, nullptr, nullptr)) >= 0;) clients.emplace_back([this, fd] { serve(fd); });
        });
    }
    ~Service()
    {
        shutdown(listener, SHUT_RDWR);
        close(listener);
        thread.join();
        for (auto &c : clients) c.join();
    }

    void serve(int fd)
    {
        std::atomic<uint64_t> *count = &games;
        char name[32];
        std::snprintf(name, sizeof(name), "/rp%08x%08x", arc4random(), arc4random());
        const int shared = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        shm_unlink(name);
        (void)ftruncate(shared, RK_SCANOUT_PAGE);
        auto *page = static_cast<RKScanoutPage *>(mmap(nullptr, RK_SCANOUT_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0));
        RKScanoutLease *lease = nullptr;
        RKPages *const pages = rk_scanout_pages(broker);
        unsigned rank = 0;
        CPUAsk ask;
        for (int given; cpu_receive(fd, &ask, sizeof(ask), &given);) {
            if (!lease && ask.op == CPU_OPEN) {
                lease = rk_scanout_join(broker, rank = ask.value, page);
                if (ask.value == RK_SCANOUT_LIBRARY) { count = &requests; library = fd; }
                if (ask.value == RK_SCANOUT_RECORDER) count = &recorder;
            }
            if (!lease) break;
            ++*count;
            CPUAnswer answer{};
            int give = -1, lent = -1;
            if (ask.op == CPU_OPEN) { answer.status = rk_scanout_mode(lease, &answer.mode); give = shared; }
            else if (ask.op == CPU_COMPOSE) answer.status = rk_scanout_compose(lease, ask.value);
            else if (ask.op == CPU_TAKE) {
                answer.status = rk_scanout_take(lease, &answer.picture);
                if (!answer.status) { takenAt = now(); ++taken; }
            }
            else if (ask.op == CPU_WATCH) answer.status = rk_scanout_watch(lease, &answer.shown);
            else if (ask.op == CPU_RELEASE) answer.status = rk_scanout_release(lease);
            else if (ask.op == CPU_CONFIGURE) answer.status = rk_scanout_configure(lease, nullptr, ask.mode);
            else if (ask.op == CPU_LEND) {
                answer.status = rk_scanout_lend(lease, ask.buffer, ask.value, [](void *to, int, int file) {
                    return (*static_cast<int *>(to) = dup(file)) < 0 ? -9 : 0; }, &lent, &answer.image);
                give = lent;
            } else if (ask.op == CPU_ADD) {
                // The test's size check, as the owner's is on its own records.
                answer.status = rk_scanout_fits(&ask.image, ask.bytes) ? 0 : -22;
                ask.image.reserved = uint32_t(ask.bytes / 16384);
                const RKScanoutFiles files{0, {-1, given}};
                if (!answer.status) answer.status = rk_scanout_add(lease, ask.epoch, &ask.image, &files, &answer.buffer);
            } else if (ask.op == CPU_SHOW) {
                answer.status = rk_scanout_show(lease, ask.epoch, ask.buffer, ask.serial);
                if (count == &requests) if (const uint64_t at = takenAt.exchange(0)) held = std::max<uint64_t>(held, now() - at);
            }
            else if (ask.op == CPU_PAGE_TAKE) answer.status = rk_page_take(pages, lease, rank, ask.stream, &answer.page);
            else if (ask.op == CPU_PAGE_LEND) {
                answer.status = rk_page_lend(pages, lease, rank, ask.stream, ask.buffer, ask.value, [](void *to, int, int file) {
                    return (*static_cast<int *>(to) = dup(file)) < 0 ? -9 : 0; }, &lent, &answer.image);
                give = lent;
                if (!answer.status) ++pageLoans;
            }
            else if (ask.op == CPU_PAGE_LEAVE) answer.status = rk_page_leave(pages, lease, rank, ask.stream);
            else if (ask.op == CPU_END) { rk_page_end(pages, lease); rk_scanout_leave(lease); lease = nullptr; }
            if (given >= 0) close(given);
            const bool sent = cpu_send(fd, &answer, sizeof(answer), give);
            if (lent >= 0) close(lent);
            if (!sent) break;
            if (!lease) break;
        }
        if (library == fd) library = -1;
        if (lease) rk_page_end(pages, lease);
        rk_scanout_leave(lease); // a client that died
        munmap(page, RK_SCANOUT_PAGE);
        close(shared);
        close(fd);
    }
};

inline RKScanout *brokerFor(Panel &monitor)
{
    panel = &monitor;
    monitor.output.wait_fence = [](int, uint64_t) { return panel->settle(); };
    return rk_scanout_create([](void *, const ReadyKmsOutput *, const RKScanoutImage *image, const RKScanoutFiles *files,
                                uint32_t *framebuffer, RKScanoutFiles *kept) {
        const int status = panel->import(image, files->file[RK_SCANOUT_MEMORY], framebuffer);
        // No driver exports here: the library has to fall back to the owner's own file.
        if (!status && kept) *kept = {0, {-1, dup(files->file[RK_SCANOUT_MEMORY])}};
        return status;
    }, [](void *, const RKScanoutFiles *kept) { close(kept->file[RK_SCANOUT_MEMORY]); }, nullptr);
}

// A browser whose page stays on the card: three images, of which it only draws into
// those that nobody looks at. Every picture has one color and a corner of another.
class WebPage {
    RKPages *const pages;
    std::vector<uint32_t *> maps;
    uint32_t busy = 0;
public:
    const uint32_t width, height;
    uint64_t stream = 0;

    // Without files the owner has nothing that it could lend.
    WebPage(RKScanout *broker, uint32_t w, uint32_t h, bool readable = true) : pages(rk_scanout_pages(broker)), width(w), height(h)
    {
        ensure(!rk_page_open(pages, this, &stream) && stream, "page stream");
        const size_t bytes = (size_t(w) * 4 * h + 16383) & ~size_t(16383);
        for (unsigned i = 0; i < RK_PAGE_IMAGES; ++i) {
            char name[32];
            std::snprintf(name, sizeof(name), "/rb%08x%08x", arc4random(), arc4random());
            const int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
            shm_unlink(name);
            ensure(fd >= 0 && !ftruncate(fd, off_t(bytes)), "page memory");
            maps.push_back(static_cast<uint32_t *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)));
            RKScanoutImage image{};
            image.width = w, image.height = h, image.fourcc = RK_PAGE_FORMAT, image.pitch = w * 4, image.bytes = bytes;
            image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            const RKScanoutFiles files{0, {-1, readable ? fd : -1}};
            uint32_t buffer = 0;
            ensure(!rk_page_add(pages, this, stream, &image, &files, &buffer) && buffer == i + 1, "page image");
            if (!readable) close(fd);
        }
    }
    void show(uint32_t color, uint32_t corner)
    {
        unsigned free = 0;
        while (busy >> free & 1) ++free;
        ensure(free < RK_PAGE_IMAGES, "no free page image");
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) maps[free][y * width + x] = x < width / 4 && y < height / 4 ? corner : color;
        ensure(!rk_page_show(pages, this, stream, free + 1, &busy), "show a page");
    }
    unsigned inUse() const { return unsigned(__builtin_popcount(busy)); }
    void close() { if (stream) rk_page_close(pages, this, std::exchange(stream, 0)); }
    ~WebPage() { close(); }
private:
    static void close(int fd) { ::close(fd); }
};

// The game, with its commands on a pipe.
class Game {
    pid_t child = -1;
    int commands = -1;
public:
    explicit Game(const std::filesystem::path &scanout, int place = RK_SCANOUT_LIBRARY + 1)
    {
        std::string words = std::getenv("READY_TEST_GAME"); // program and arguments, one per line
        std::vector<std::string> parts;
        for (size_t at = 0, next; at <= words.size(); at = next + 1) {
            next = std::min(words.find('\n', at), words.size());
            parts.push_back(words.substr(at, next - at));
        }
        std::vector<char *> args;
        for (auto &p : parts) args.push_back(p.data());
        args.push_back(nullptr);
        std::string socket = "READY_TEST_SCANOUT=" + scanout.string(), icd = std::string("READY_TEST_ICD=") + std::getenv("READY_TEST_ICD"),
            rank = "READY_TEST_RANK=" + std::to_string(place);
        char *env[] = {socket.data(), icd.data(), rank.data(), nullptr};
        int ends[2];
        ensure(!pipe(ends), "pipe");
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attributes;
        posix_spawn_file_actions_init(&actions);
        posix_spawnattr_init(&attributes);
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_adddup2(&actions, ends[0], 0);
        posix_spawn_file_actions_addinherit_np(&actions, 1);
        posix_spawn_file_actions_addinherit_np(&actions, 2);
        ensure(!posix_spawn(&child, args[0], &actions, &attributes, args.data(), env), "start the game");
        close(ends[0]);
        commands = ends[1];
    }
    void tell(const std::string &word) const { const auto line = word + "\n"; ensure(write(commands, line.data(), line.size()) == ssize_t(line.size()), "game command"); }
    void crash() { if (child > 0) kill(child, SIGKILL); end(); }
    int end()
    {
        int status = -1;
        if (commands >= 0) close(commands);
        commands = -1;
        if (child > 0) waitpid(child, &status, 0);
        child = -1;
        return status;
    }
    ~Game() { end(); }
};

// Other modes, for a library that asks: as RKMonitor in ScanoutOwner.c does it.
inline std::vector<std::array<uint32_t, 3>> offeredModes;
inline void offerModes(RKScanout *broker, std::vector<std::array<uint32_t, 3>> modes)
{
    offeredModes = std::move(modes);
    const auto describe = [](RKScanout *to) {
        ReadyScanoutOutputs offer{};
        std::copy_n(std::array<uint32_t, 3>{panel->width, panel->height, panel->millihz}.data(), 3, offer.mode);
        for (const auto &m : offeredModes) std::copy_n(m.data(), 3, offer.modes[offer.mode_count++]);
        offer.connector_count = 1;
        strlcpy(offer.connector, "DP-1", sizeof(offer.connector));
        strlcpy(offer.connectors[0], "DP-1", sizeof(offer.connectors[0]));
        offer.millimeters[0] = 600; // a 27-inch monitor
        offer.millimeters[1] = 340;
        rk_scanout_describe(to, &offer);
    };
    describe(broker);
    static void (*const again)(RKScanout *) = describe;
    rk_scanout_configurable(broker, [](void *context, const char *, const uint32_t asked[3]) {
        std::array<uint32_t, 3> mode{asked[0], asked[1], asked[2]};
        if (mode == std::array<uint32_t, 3>{}) mode = offeredModes.front();
        if (std::find(offeredModes.begin(), offeredModes.end(), mode) == offeredModes.end()) return -22;
        if (mode == std::array<uint32_t, 3>{panel->width, panel->height, panel->millihz}) return 0;
        auto *to = static_cast<RKScanout *>(context);
        rk_scanout_output(to, nullptr, 0);
        panel->change(mode[0], mode[1], mode[2]);
        again(to);
        rk_scanout_output(to, &panel->output, mode[2]);
        return 0;
    }, broker);
}
