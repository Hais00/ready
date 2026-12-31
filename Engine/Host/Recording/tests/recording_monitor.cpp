// SPDX-License-Identifier: GPL-3.0-only
// The recorder against the real scanout broker, a simulated monitor and programs with
// Vulkan devices of their own (SwiftShader). Offline: no card, no window, no encoder. The
// recorder's stand-in encoder is lossless, so every sample of the file is compared with a
// conversion of what was on the monitor at that moment, written here a second time in double
// precision. Prints RECORD lines and exits 1 at the first thing that is wrong.
//
//   recording_monitor RECORDER TAP DIRECTORY   (READY_TEST_GAME and READY_TEST_ICD in the environment)
//   recording_monitor serve SOCKET             a monitor for another test, which starts the recorder itself
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <sys/socket.h>
// After the C++ headers: these bring macros of <stdatomic.h>.
#include "../../DisplayLibrary/tests/scanout_monitor.hpp"
#include "ReadyRecordingStream.h"
extern "C" {
#include "h264_pcm.h"
}

namespace {
struct Photo { uint64_t when; uint32_t width, height; std::vector<uint8_t> pixels; };
std::mutex album;
std::deque<std::shared_ptr<Photo>> photos; // the last ones
void photograph()
{
    auto one = std::make_shared<Photo>(Photo{now(), panel->width, panel->height, panel->photo()});
    const std::lock_guard guard(album);
    photos.push_back(std::move(one));
    if (photos.size() > 240) photos.pop_front(); // four seconds: a reader that pauses for three
}
std::shared_ptr<Photo> photoAt(uint64_t time) // what was on the monitor
{
    const std::lock_guard guard(album);
    for (auto p = photos.rbegin(); p != photos.rend(); ++p) if ((*p)->when <= time) return *p;
    return nullptr;
}
std::shared_ptr<Photo> lastPhoto() { return photoAt(UINT64_MAX); }

double cubic(double x)
{
    x = std::fabs(x);
    if (x < 1) return ((1.5 * x) - 2.5) * x * x + 1;
    return x < 2 ? ((-0.5 * x + 2.5) * x - 4) * x + 2 : 0;
}
// One line of `from` samples (3 doubles each, `stride` apart) to `to` samples.
void resample(const double *in, size_t stride, int from, double *out, size_t outStride, int to)
{
    const double ratio = double(from) / to, wide = std::max(ratio, 1.0);
    for (int i = 0; i < to; ++i) {
        const double centre = (i + 0.5) * ratio - 0.5;
        double sum[3]{}, total = 0;
        for (int at = int(std::floor(centre - 2 * wide)); at <= int(std::ceil(centre + 2 * wide)); ++at) {
            const double weight = cubic((at - centre) / wide);
            total += weight;
            for (int c = 0; c < 3; ++c) sum[c] += weight * in[size_t(std::clamp(at, 0, from - 1)) * stride + size_t(c)];
        }
        for (int c = 0; c < 3; ++c) out[size_t(i) * outStride + size_t(c)] = sum[c] / total;
    }
}

// The file's picture of `p`: NV12, width x height padded to 16.
std::vector<uint8_t> expected(const Photo &p, int width, int height)
{
    int w = width, h = height;
    std::vector<double> rgb(size_t(p.width) * p.height * 3);
    for (size_t i = 0; i < size_t(p.width) * p.height; ++i) for (size_t c = 0; c < 3; ++c) rgb[i * 3 + c] = p.pixels[i * 4 + 2 - c] / 255.0;
    if (int(p.width) != width || int(p.height) != height) {
        const double ratio = std::min(double(width) / p.width, double(height) / p.height);
        w = int(std::lround(p.width * ratio / 2)) * 2;
        h = int(std::lround(p.height * ratio / 2)) * 2;
        std::vector<double> wide(size_t(w) * p.height * 3), all(size_t(w) * size_t(h) * 3);
        for (size_t y = 0; y < p.height; ++y) resample(&rgb[y * p.width * 3], 3, int(p.width), &wide[y * size_t(w) * 3], 3, w);
        for (size_t x = 0; x < size_t(w); ++x) resample(&wide[x * 3], size_t(w) * 3, int(p.height), &all[x * 3], size_t(w) * 3, h);
        for (auto &v : all) v = std::clamp(v, 0.0, 1.0);
        rgb.swap(all);
    }
    const int left = (width - w) / 4 * 2, top = (height - h) / 4 * 2, padW = (width + 15) / 16 * 16, padH = (height + 15) / 16 * 16;
    const auto at = [&](int x, int y) { return &rgb[(size_t(std::clamp(y - top, 0, h - 1)) * size_t(w) + size_t(std::clamp(x - left, 0, w - 1))) * 3]; };
    const auto drawn = [&](int x, int y) { return x >= left && x < left + w && y >= top && y < top + h; };
    const auto luma = [](const double *c) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; };
    std::vector<uint8_t> out(size_t(padW) * size_t(padH) * 3 / 2);
    for (int y = 0; y < padH; ++y)
        for (int x = 0; x < padW; ++x) {
            const int sx = std::min(x, width - 1), sy = std::min(y, height - 1);
            out[size_t(y) * size_t(padW) + size_t(x)] = drawn(sx, sy) ? uint8_t(std::floor(16.5 + 219 * luma(at(sx, sy)))) : 16;
        }
    for (int y = 0; y < padH; y += 2)
        for (int x = 0; x < padW; x += 2) {
            uint8_t *to = &out[size_t(padW) * size_t(padH) + size_t(y / 2) * size_t(padW) + size_t(x)];
            const int sx = std::min(x, width - 1), sy = std::min(y, height - 1);
            if (!drawn(sx, sy)) { to[0] = to[1] = 128; continue; }
            double c[3]{};
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = -1; dx < 2; ++dx) {
                    const double *one = at(std::min(x + dx, width - 1), std::min(y + dy, height - 1));
                    for (int i = 0; i < 3; ++i) c[i] += one[i] * (dx ? 0.125 : 0.25);
                }
            const double l = luma(c);
            to[0] = uint8_t(std::floor(128.5 + 224 * (c[2] - l) / 1.8556));
            to[1] = uint8_t(std::floor(128.5 + 224 * (c[0] - l) / 1.5748));
        }
    return out;
}

struct Options {
    uint32_t width = 640, height = 360, fps = 60, codec = 0;
    unsigned slow = 0;
    bool begin = true;
};
std::string recorderPath, tap, directory;

// `report` is the recorder's standard output, one line.
pid_t launch(const std::filesystem::path &scanout, int stream, unsigned slow, int report = 1)
{
    std::vector<std::string> environment{"READY_TEST_SCANOUT=" + scanout.string(), std::string("READY_TEST_ICD=") + std::getenv("READY_TEST_ICD"),
        "READY_TEST_RANK=" + std::to_string(RK_SCANOUT_RECORDER), "READY_RECORDER_ENCODER=test", "READY_RECORDER_TAP=" + tap,
        "READY_RECORDER_TEST_SLOW=" + std::to_string(slow), "TSAN_OPTIONS=halt_on_error=1"};
    std::vector<char *> env;
    for (auto &e : environment) env.push_back(e.data());
    env.push_back(nullptr);
    std::string number = std::to_string(stream);
    char *args[] = {recorderPath.data(), number.data(), nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (const int fd : {2, stream}) posix_spawn_file_actions_addinherit_np(&actions, fd);
    posix_spawn_file_actions_adddup2(&actions, report, 1);
    pid_t child = -1;
    ensure(!posix_spawn(&child, args[0], &actions, &attributes, args, env.data()), "start the recorder");
    return child;
}

// Ready's end of a recording: it reads the stream and looks at every picture.
class Recording {
public:
    struct Seen { uint64_t time, picture; uint32_t flags; };
    std::string error;
    bool ended = false; // with END
    uint32_t width = 0, height = 0;
    std::atomic<bool> reading{true};
    uint64_t samples = 0, off = 0; // compared, and different by the last bit
    std::string report;            // what the recorder said before START

    Recording(const std::filesystem::path &scanout, const Options &o) : options(o)
    {
        int pair[2];
        ensure(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "socketpair");
        mine = fcntl(pair[0], F_DUPFD_CLOEXEC, 40);
        const int theirs = fcntl(pair[1], F_DUPFD_CLOEXEC, 20);
        close(pair[0]);
        close(pair[1]);
        int said[2];
        ensure(!pipe(said), "pipe");
        for (const int fd : said) fcntl(fd, F_SETFD, FD_CLOEXEC);
        child = launch(scanout, theirs, o.slow, said[1]);
        close(theirs);
        close(said[1]);
        for (char c; ::read(said[0], &c, 1) == 1 && c != '\n';) report += c;
        close(said[0]);
        if (!o.begin) return;
        ReadyRecordingPacket start = packet(READY_RECORDING_START);
        start.width = o.width;
        start.height = o.height;
        start.codec = o.codec;
        start.duration_ns = o.fps ? 1000000000ull / o.fps : 0;
        const uint32_t bits = 0;
        start.bytes = sizeof(bits);
        put(&start, sizeof(start));
        put(&bits, sizeof(bits));
        reader = std::thread([this] { read(); });
    }
    Recording(int socket, const Options &o) : options(o), mine(socket) { reader = std::thread([this] { read(); }); }
    static ReadyRecordingPacket packet(unsigned kind)
    {
        ReadyRecordingPacket p{};
        p.magic = READY_RECORDING_MAGIC;
        p.version = READY_RECORDING_VERSION;
        p.kind = uint16_t(kind);
        return p;
    }
    void put(const void *data, size_t size) const { ensure(send(mine, data, size, 0) == ssize_t(size), "command to the recorder"); }
    void stop() { const auto p = packet(READY_RECORDING_STOP); asked = now(); put(&p, sizeof(p)); }
    void hangUp() const { shutdown(mine, SHUT_RDWR); }
    void terminate() const { kill(child, SIGTERM); }
    int wait() // for the end of the recorder: its status
    {
        if (reader.joinable()) reader.join();
        int status = 0;
        if (child > 0) waitpid(child, &status, 0);
        child = -1;
        if (failed) std::rethrow_exception(failed);
        ensure(!asked || (ended && end < asked + 2000000000), "END within two seconds");
        const auto all = pictures();
        for (size_t i = 1; i < all.size(); ++i)
            ensure(all[i].time <= all[i - 1].time + 1000000000 || all[i].flags & READY_RECORDING_DROPPED, "a second without a picture");
        return status;
    }
    ~Recording()
    {
        if (reader.joinable()) { shutdown(mine, SHUT_RDWR); reader.join(); }
        if (child > 0) waitpid(child, nullptr, 0);
        close(mine);
    }
    std::vector<Seen> pictures() const { const std::lock_guard guard(turn); return seen; }
    size_t count() const { const std::lock_guard guard(turn); return seen.size(); }
    std::shared_ptr<Photo> newest() const { const std::lock_guard guard(turn); return seen.empty() ? nullptr : last; }
    std::vector<uint8_t> file;

private:
    const Options options;
    int mine = -1;
    pid_t child = -1;
    uint64_t asked = 0, end = 0; // STOP and END
    std::thread reader;
    std::exception_ptr failed;
    mutable std::mutex turn;
    std::vector<Seen> seen;
    std::shared_ptr<Photo> last;
    H264Sps sps{};
    H264Pps pps{};
    std::vector<uint8_t> before;

    bool get(void *to, size_t size) const
    {
        for (size_t at = 0; at < size;) {
            while (!reading) usleep(1000);
            const ssize_t n = recv(mine, static_cast<uint8_t *>(to) + at, std::min<size_t>(size - at, 65536), 0);
            if (n <= 0) return false;
            at += size_t(n);
        }
        return true;
    }
    void read()
    {
        try {
            ReadyRecordingPacket p;
            std::vector<uint8_t> payload;
            while (get(&p, sizeof(p))) {
                ensure(p.magic == READY_RECORDING_MAGIC && p.version == READY_RECORDING_VERSION && p.bytes <= READY_RECORDING_MAX_PACKET, "packet header");
                ensure(!ended && error.empty(), "a packet after the last one");
                payload.resize(p.bytes);
                ensure(get(payload.data(), p.bytes), "half a packet");
                if (p.kind == READY_RECORDING_FORMAT) format(p, payload);
                else if (p.kind == READY_RECORDING_PICTURE) picture(p, payload);
                else if (p.kind == READY_RECORDING_END) { ended = true; end = now(); }
                else if (p.kind == READY_RECORDING_ERROR) error.assign(payload.begin(), payload.end());
                else ensure(false, "unknown packet");
            }
        } catch (const std::exception &e) {
            std::printf("RECORD tap=%s wrong=\"%s\"\n", tap.c_str(), e.what());
            failed = std::current_exception();
            shutdown(mine, SHUT_RDWR);
        }
    }
    void format(const ReadyRecordingPacket &p, std::vector<uint8_t> &payload)
    {
        ensure(!width && p.codec == READY_RECORDING_H264, "format");
        width = p.width;
        height = p.height;
        H264Nal units[4];
        ensure(h264_split(payload.data(), payload.size(), units, 4) == 2 && units[0].type == 7 && units[1].type == 8, "parameter sets");
        file = payload;
        for (int i = 0; i < 2; ++i) {
            uint8_t *unit = payload.data() + units[i].start + 1;
            const size_t size = h264_unescape(unit, unit, units[i].size - 1);
            const char *why = "";
            ensure(i ? h264_parse_pps(unit, size, &pps, &why) : h264_parse_sps(unit, size, &sps, &why), why);
        }
        ensure(sps.width_mbs * 16 - 2 * sps.crop_right == width && sps.height_map_units * 16 - 2 * sps.crop_bottom == height, "size in the SPS");
    }
    void picture(const ReadyRecordingPacket &p, const std::vector<uint8_t> &payload)
    {
        ensure(width && p.width == width && p.height == height && p.codec == READY_RECORDING_H264, "picture");
        H264Nal unit;
        ensure(h264_split(payload.data(), payload.size(), &unit, 1) == 1, "access unit");
        const bool key = p.flags & READY_RECORDING_KEY;
        ensure(key == (unit.type == 5) && (key || !before.empty()), "key flag");
        std::vector<uint8_t> decoded(size_t(sps.width_mbs) * sps.height_map_units * 384);
        H264SliceHeader header;
        const char *why = "";
        ensure(h264_pcm_decode(payload.data() + unit.start, unit.size, &sps, &pps, key ? nullptr : before.data(), decoded.data(), &header, &why), why);
        const auto photo = photoAt(p.pts_ns);
        ensure(photo != nullptr, "a time before the first picture");
        const auto wanted = expected(*photo, int(width), int(height));
        ensure(wanted.size() == decoded.size(), "size");
        uint64_t different = 0;
        for (size_t i = 0; i < wanted.size(); ++i) {
            const int d = std::abs(int(wanted[i]) - decoded[i]);
            if (d > 1) {
                const size_t luma = size_t(sps.width_mbs) * 16 * sps.height_map_units * 16;
                throw std::runtime_error("picture " + std::to_string(seen.size()) + ": sample " + std::to_string(i % (sps.width_mbs * 16)) + "," +
                    std::to_string(i / (sps.width_mbs * 16)) + (i < luma ? " luma " : " chroma ") + std::to_string(decoded[i]) + " instead of " +
                    std::to_string(wanted[i]) + " (" + std::to_string(photo->width) + "x" + std::to_string(photo->height) + ")");
            }
            different += d != 0;
        }
        ensure(different * 500 <= wanted.size(), "too many samples off by one: " + std::to_string(different));
        before.swap(decoded);
        file.insert(file.end(), payload.begin(), payload.end());
        const std::lock_guard guard(turn);
        ensure(seen.empty() || p.pts_ns > seen.back().time, "time went back");
        samples += wanted.size();
        off += different;
        last = photo;
        seen.push_back({p.pts_ns, photo->when, p.flags});
    }
};

void until(const std::function<bool()> &done, const std::string &what, unsigned milliseconds = 8000)
{
    for (unsigned i = 0; i < milliseconds; ++i) { if (done()) return; usleep(1000); }
    throw std::runtime_error("no " + what);
}
void flips(size_t more) { const size_t from = panel->shown(); until([&] { return panel->shown() >= from + more; }, "flips"); }

// The game alone at the monitor's rate, for `count` pictures.
struct Pace { double requests; uint64_t late, torn; double wait; };
Pace pace(Service &service, size_t count)
{
    flips(5);
    const size_t first = panel->shown();
    const uint64_t asked = service.games, torn = panel->torn;
    flips(count);
    const size_t end = panel->shown();
    const uint64_t requests = service.games - asked;
    return {double(requests) / double(end - first), panel->flips[end - 1] - panel->flips[first] + 1 - (end - first), panel->torn - torn, 0};
}

void run(const std::filesystem::path &socket, Panel &screen, RKScanout *broker, Service &service)
{
    // 1. One recording through everything that can take the monitor.
    {
        Recording film(socket, {});
        until([&] { return film.width || !film.error.empty(); }, "format", 20000);
        ensure(film.error.empty(), film.error);
        ensure(film.report == "ready 640 360 60000 I_PCM for tests", "what the recorder says first: " + film.report);
        const auto phase = [&](const char *name, Game &draws, const std::function<void()> &act, size_t least) {
            const size_t from = film.count();
            act();
            draws.tell("pause");
            // What is on the monitor in the end is in the file, however short it was there.
            until([&] { const auto a = film.newest(), b = lastPhoto(); return a && a == b; }, std::string("last picture of ") + name);
            const size_t got = film.count() - from;
            std::printf("RECORD tap=%s phase=%s pictures=%zu flips=%zu\n", tap.c_str(), name, got, screen.shown());
            ensure(got >= least, std::string("pictures of ") + name);
        };
        Game library(socket, RK_SCANOUT_LIBRARY);
        phase("library", library, [&] { library.tell("move"); flips(40); }, 20);
        usleep(100000);
        size_t still = film.count();
        usleep(2800000);
        still = film.count() - still;
        std::printf("RECORD tap=%s still=%zu\n", tap.c_str(), still);
        ensure(still == 3 || still == 4, "a picture that stays is repeated within each second");
        Game game(socket);
        phase("game", game, [&] { game.tell("move"); flips(60); }, 30);
        phase("menu", library, [&] { library.tell("menu"); flips(60); }, 30);
        phase("game_again", game, [&] { library.tell("back"); game.tell("move"); flips(40); }, 20);
        phase("crash", library, [&] { game.crash(); library.tell("move"); flips(40); }, 20);
        const auto mode = [&](uint32_t w, uint32_t h, uint32_t hz) {
            rk_scanout_output(broker, nullptr, 0);
            usleep(50000);
            screen.change(w, h, hz);
            rk_scanout_output(broker, &screen.output, hz);
            library.tell("move");
        };
        phase("narrow", library, [&] { mode(480, 360, 60000); flips(30); }, 10);
        phase("larger", library, [&] { mode(1280, 720, 60000); flips(20); }, 5);
        rk_scanout_output(broker, nullptr, 0);
        still = film.count();
        usleep(1900000);
        ensure(film.count() - still == 2 || film.count() - still == 3, "the last picture while the monitor is off");
        phase("smaller", library, [&] { mode(320, 180, 60000); flips(30); }, 10);
        phase("same", library, [&] { mode(640, 360, 60000); flips(30); }, 10);
        film.stop();
        const int status = film.wait();
        ensure(!status && film.ended && film.error.empty(), "the end of a recording: status " + std::to_string(status) + " " + film.error);
        uint64_t key = 0, keys = 0;
        const auto all = film.pictures();
        for (const auto &p : all) {
            if (p.flags & READY_RECORDING_KEY) { ensure(!key || p.time >= key + 2000000000, "a key picture too soon"); key = p.time; ++keys; }
            ensure(p.time < key + 2000000000, "a group longer than two seconds");
        }
        ensure(keys >= 2, "key pictures");
        std::ofstream(directory + "/session-" + tap + ".h264", std::ios::binary).write(reinterpret_cast<const char *>(film.file.data()), std::streamsize(film.file.size()));
        std::printf("RECORD tap=%s session pictures=%zu keys=%llu samples=%llu off_by_one=%llu seconds=%.1f\n", tap.c_str(), all.size(), keys, film.samples,
                    film.off, double(all.back().time - all.front().time) / 1e9);
        library.tell("quit");
    }

    // 2. The game with a recorder, and without one before and after it. The monitor, the game and
    // the stand-in encoder share the Mac's cores with whatever else runs, so a refresh is missed
    // now and then without a recorder too.
    Game game(socket);
    game.tell("move");
    flips(30);
    Pace alone = pace(service, 180);
    const auto beside = [&](const char *name, const Options &options, const std::function<void(Recording &)> &disturb, const std::function<void(const Recording &, double)> &check) {
        Recording film(socket, options);
        until([&] { return film.count() || !film.error.empty(); }, "picture", 20000);
        ensure(film.error.empty(), film.error);
        const size_t from = film.count();
        const uint64_t began = now();
        if (disturb) disturb(film);
        const Pace with = pace(service, 180);
        const double seconds = double(now() - began) / 1e9;
        const size_t got = film.count() - from;
        film.reading = true;
        film.stop();
        const int status = film.wait();
        ensure(!status && film.ended && film.error.empty(), "the end of a recording: " + film.error);
        const Pace before = alone;
        alone = pace(service, 180); // the next one's too
        unsigned gaps = 0;
        for (const auto &p : film.pictures()) gaps += !!(p.flags & READY_RECORDING_DROPPED);
        std::printf("RECORD tap=%s beside=%s size=%ux%u pictures=%zu per_second=%.1f gaps=%u requests_per_flip=%.3f alone=%.3f late=%llu late_before=%llu late_after=%llu torn=%llu\n",
                    tap.c_str(), name, film.width, film.height, got, double(got) / seconds, gaps, with.requests, alone.requests, with.late, before.late, alone.late, with.torn);
        ensure(!with.torn && !before.torn && !alone.torn, "a picture changed on the monitor");
        ensure(std::fabs(with.requests - before.requests) < 0.02 && std::fabs(with.requests - alone.requests) < 0.02, "the game asks more of the owner while it is recorded");
        ensure(with.late <= std::max(before.late, alone.late) + 5, "the monitor missed refreshes while it is recorded");
        check(film, double(got) / seconds);
    };
    beside("every_picture", {}, nullptr, [](const Recording &, double rate) { ensure(rate > 50 && rate < 61, "rate"); });
    beside("half_the_rate", {.width = 0, .height = 0, .fps = 30}, nullptr, [](const Recording &film, double rate) {
        ensure(film.width == 640 && film.height == 360 && rate > 27 && rate < 31, "half the rate"); });
    beside("slow_encoder", {.width = 320, .height = 180, .slow = 60}, nullptr, [](const Recording &film, double rate) {
        unsigned gaps = 0;
        for (const auto &p : film.pictures()) gaps += !!(p.flags & READY_RECORDING_DROPPED);
        ensure(rate > 8 && rate < 18 && gaps > 10, "a slow encoder leaves pictures out"); });
    beside("slow_reader", {}, [](Recording &film) { film.reading = false; }, [](const Recording &, double) {});

    // 3. The ends that nobody plans.
    {
        Recording first(socket, {}), second(socket, {});
        until([&] { return !first.error.empty() || !second.error.empty(); }, "refusal", 20000);
        Recording &refused = first.error.empty() ? second : first, &other = first.error.empty() ? first : second;
        until([&] { return other.count() > 3; }, "picture");
        std::printf("RECORD tap=%s second=\"%s\"\n", tap.c_str(), refused.report.c_str());
        ensure(refused.report == "error " + refused.error, "what the second recorder says first");
        ensure(refused.wait() != 0 && !refused.ended, "a second recorder");
        other.terminate();
        ensure(!other.wait() && other.ended, "SIGTERM");
        std::printf("RECORD tap=%s terminated=ended\n", tap.c_str());
    }
    {
        Recording film(socket, {});
        until([&] { return film.count() > 3; }, "picture", 20000);
        film.hangUp();
        ensure(!film.wait() && !film.ended, "the end of the stream");
        std::printf("RECORD tap=%s closed=quiet\n", tap.c_str());
    }
    game.tell("quit");
}

// One word per line on the standard input says what to show: library, game, menu, or still, which
// also writes what a recording at the monitor's size has for it to SOCKET.nv12.
void serve(const std::filesystem::path &socket)
{
    Panel screen(640, 360, 60000);
    screen.flipped = photograph;
    RKScanout *broker = brokerFor(screen);
    {
        Service service(broker, socket);
        rk_scanout_output(broker, &screen.output, screen.millihz);
        std::optional<Game> library, game;
        std::printf("SERVE ready\n");
        for (std::string word; std::getline(std::cin, word);) {
            if (word == "library") { library.emplace(socket, RK_SCANOUT_LIBRARY); library->tell("move"); flips(1); }
            else if (word == "game") { game.emplace(socket); game->tell("move"); }
            else if (word == "menu") library->tell("menu");
            else if (word == "still") {
                library->tell("pause");
                game->tell("pause");
                usleep(200000);
                const auto wanted = expected(*lastPhoto(), int(screen.width), int(screen.height));
                std::ofstream(socket.string() + ".nv12", std::ios::binary).write(reinterpret_cast<const char *>(wanted.data()), std::streamsize(wanted.size()));
            }
            std::printf("SERVE %s flips=%zu\n", word.c_str(), screen.shown());
        }
        if (game) game->tell("quit");
        if (library) library->tell("quit");
    }
    rk_scanout_destroy(broker);
    std::filesystem::remove(socket);
}

// An owner that dies in the middle.
void orphan(int stream, const std::filesystem::path &socket)
{
    Panel screen(640, 360, 60000);
    RKScanout *broker = brokerFor(screen);
    Service service(broker, socket);
    rk_scanout_output(broker, &screen.output, screen.millihz);
    Game game(socket);
    game.tell("move");
    launch(socket, stream, 0);
    until([&] { return service.recorder > 40; }, "recorder", 20000);
    std::filesystem::remove(socket);
    _exit(0);
}
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    try {
        if (argc == 3 && !std::strcmp(argv[1], "serve")) { serve(argv[2]); return 0; }
        ensure(argc == 4 || argc == 5, "arguments");
        recorderPath = argv[1];
        tap = argv[2];
        directory = argv[3];
        // Next to the results, unless sun_path is too short for that.
        std::filesystem::path socket = std::filesystem::path(directory) / ("s" + std::to_string(getpid()));
        if (socket.string().size() > 100) socket = "/tmp/ready-record-" + std::to_string(getpid());
        struct Clean { std::filesystem::path path; ~Clean() { std::filesystem::remove(path); } } clean{socket};
        if (argc == 5) { orphan(std::atoi(argv[4]), socket); return 0; }
        {
            Panel screen(640, 360, 60000);
            screen.flipped = photograph;
            RKScanout *broker = brokerFor(screen);
            {
                Service service(broker, socket);
                rk_scanout_output(broker, &screen.output, screen.millihz);
                run(socket, screen, broker, service);
            }
            rk_scanout_destroy(broker);
        }
        int pair[2];
        ensure(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "socketpair");
        const int mine = fcntl(pair[0], F_DUPFD_CLOEXEC, 40), theirs = fcntl(pair[1], F_DUPFD, 20);
        ReadyRecordingPacket start = Recording::packet(READY_RECORDING_START);
        start.width = 640;
        start.height = 360;
        ensure(send(mine, &start, sizeof(start), 0) == sizeof(start), "command");
        const pid_t owner = fork();
        if (!owner) { execl(argv[0], argv[0], argv[1], argv[2], argv[3], std::to_string(theirs).c_str(), nullptr); _exit(9); }
        close(pair[0]); close(pair[1]); close(theirs);
        std::string reason;
        ReadyRecordingPacket p;
        std::vector<uint8_t> payload;
        while (recv(mine, &p, sizeof(p), MSG_WAITALL) == sizeof(p)) {
            payload.resize(p.bytes);
            if (p.bytes) ensure(recv(mine, payload.data(), p.bytes, MSG_WAITALL) == ssize_t(p.bytes), "half a packet");
            if (p.kind == READY_RECORDING_ERROR) reason.assign(payload.begin(), payload.end());
        }
        waitpid(owner, nullptr, 0);
        close(mine);
        std::printf("RECORD tap=%s owner_gone=\"%s\"\n", tap.c_str(), reason.c_str());
        ensure(reason == "the owner of the card ended", "the end of the owner");
        std::printf("RECORD tap=%s passed\n", tap.c_str());
        return 0;
    } catch (const std::exception &error) {
        std::printf("RECORD tap=%s failed=\"%s\"\n", tap.c_str(), error.what());
        std::fflush(stdout);
        _exit(1); // whatever waits, waits for ever
    }
}
