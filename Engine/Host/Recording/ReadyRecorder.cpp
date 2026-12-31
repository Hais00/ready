// SPDX-License-Identifier: GPL-3.0-only
// Records what is on an external card's monitor, whoever draws it: the library, a web page,
// a game, the menu over a game. It is a program of the card's owner with a Vulkan device of
// its own, so it outlives every game:
//
//   ReadyGPUOwner --join SOCKET recorder .../Contents/MacOS/ReadyRecorder [FD]
//
// FD is a stream socket (ReadyRecordingStream.h), the standard input without it. On the
// standard output goes one line before START is read:
//
//   ready WIDTH HEIGHT MILLIHERTZ ENCODER    the mode of the monitor; the card can encode it
//   absent                                   no monitor now
//   error REASON                             and the program ends
//
// The owner lends the picture on the monitor
// in place. It is read by the card, given back at once, turned into NV12 of the file's size
// and encoded by the card. Nothing here is on the way to the monitor: when the encoder or the
// reader of the stream is slow, pictures are missing in the file and nowhere else.
#include "ReadyRecordingStream.h"
#include "RecorderPicture.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mach-o/dyld.h>
#include <optional>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

namespace {
constexpr int noMonitor = -19, again = -11, stale = -116; // of the port
constexpr uint64_t second = 1000000000;

// When the recording was told to end, by STOP, by the end of the stream or by the owner's
// SIGTERM; 0 before that.
std::atomic<uint64_t> stopped{0};

// Ready's end of the stream.
class Stream {
public:
    explicit Stream(int descriptor) : fd(descriptor)
    {
        int type = 0;
        socklen_t size = sizeof(type);
        if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_STREAM) fail("the stream is not a stream socket");
        const int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
        const int room = 4 << 20; // a key picture without a wait
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
        // A write that waits looks up now and then: on macOS neither end of a socket wakes it.
        const timeval now{0, 200000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &now, sizeof(now));
    }
    void close() { gone = true; } // nobody reads any more

    bool send(ReadyRecordingPacket packet, const void *payload = nullptr, size_t bytes = 0)
    {
        const std::lock_guard guard(turn);
        return write(packet, payload, bytes);
    }
    // The last packet. Another thread can be in the middle of one that Ready does not read.
    void end(const std::string &reason)
    {
        ReadyRecordingPacket packet{};
        packet.kind = READY_RECORDING_ERROR;
        const uint64_t until = uptime() + 200000000;
        while (!turn.try_lock()) {
            if (uptime() > until) return;
            usleep(1000);
        }
        write(packet, reason.data(), reason.size());
        turn.unlock();
    }
    // False at the end of the stream.
    bool receive(ReadyRecordingPacket &packet, std::vector<uint8_t> &payload)
    {
        if (!fill(&packet, sizeof(packet))) return false;
        if (packet.magic != READY_RECORDING_MAGIC || packet.version != READY_RECORDING_VERSION || packet.bytes > 4096) fail("unknown command");
        payload.resize(packet.bytes);
        return fill(payload.data(), payload.size());
    }

private:
    const int fd;
    std::mutex turn;
    std::atomic<bool> gone{false};
    // A slow reader is waited for while the recording goes on, and a second after its end.
    bool patient() const { const uint64_t end = stopped; return !gone && (!end || uptime() < end + second); }
    bool write(ReadyRecordingPacket &packet, const void *payload, size_t bytes)
    {
        if (gone) return false;
        packet.magic = READY_RECORDING_MAGIC;
        packet.version = READY_RECORDING_VERSION;
        packet.bytes = uint32_t(bytes);
        iovec parts[2] = {{&packet, sizeof(packet)}, {const_cast<void *>(payload), bytes}};
        for (int first = 0; first < 2;) {
            if (!parts[first].iov_len) { ++first; continue; }
            const ssize_t done = writev(fd, parts + first, 2 - first);
            if (done < 0 && (errno == EINTR || (errno == EAGAIN && patient()))) continue;
            if (done <= 0) { gone = true; return false; } // half a packet can be there: no other follows it
            for (size_t left = size_t(done); left;) {
                const size_t here = std::min(left, parts[first].iov_len);
                parts[first].iov_base = static_cast<uint8_t *>(parts[first].iov_base) + here;
                parts[first].iov_len -= here;
                left -= here;
                if (!parts[first].iov_len) ++first;
            }
        }
        return true;
    }
    bool fill(void *to, size_t bytes)
    {
        for (size_t at = 0; at < bytes;) {
            const ssize_t got = recv(fd, static_cast<uint8_t *>(to) + at, bytes - at, 0);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            at += size_t(got);
        }
        return true;
    }
};

// The threads that call stop() are joined by nobody: they wait for things that can come after
// the recording.
std::mutex sleeper;
const ReadyScanoutPort *asleep = nullptr; // to wake the capture, under `sleeper`
void wake()
{
    const std::lock_guard guard(sleeper);
    if (asleep) asleep->interrupt(asleep->context);
}
void stop()
{
    uint64_t never = 0;
    stopped.compare_exchange_strong(never, uptime());
    wake();
}

class Recorder {
public:
    Recorder(Stream &s, const std::string &loader, const std::string &client) : stream(s), gpu(loader, client)
    {
        const std::lock_guard guard(sleeper);
        asleep = &gpu.port;
    }
    ~Recorder()
    {
        { const std::lock_guard guard(sleeper); asleep = nullptr; }
        gpu.port.close(gpu.port.context);
    }
    void announce();
    void run(const RecorderRequest &wanted);

private:
    struct Picture { unsigned slot; uint64_t value, time; bool dropped; };
    Stream &stream;
    RecorderRequest request;
    Gpu gpu;
    std::unique_ptr<RecorderEncoder> encoder;
    std::unique_ptr<RecorderPictures> pictures;
    ReadyScanoutMode mode{};
    uint64_t step = 0; // between two pictures, a whole number of refreshes when that is close

    std::atomic<bool> starving{false};
    std::mutex turn;
    std::condition_variable work;
    std::deque<Picture> waiting;
    unsigned idle = (1u << RecorderEncoder::slots) - 1;
    bool finished = false;
    std::exception_ptr broken;
    uint64_t encoded = 0, repeated = 0, revoked = 0, starved = 0, holds = 0, held = 0, longest = 0, bytes = 0, slowest = 0;

    void openEncoder();
    bool openMonitor();
    uint64_t pace() const;
    void capture();
    void encode();
    void sleep(uint32_t sequence, uint64_t time) { gpu.port.wait(gpu.port.context, sequence, time); }
};

void Recorder::openEncoder()
{
    struct Way { const char *name; RecorderOpen open; };
    static constexpr Way ways[] = {
#ifdef READY_RECORDER_TEST
        {"test", openTestEncoder},
#endif
        {"vulkan", openVulkanEncoder}, {"va", openVaEncoder}};
    const char *only = std::getenv("READY_RECORDER_ENCODER");
    std::string reasons;
    encoder.reset();
    for (const auto &way : ways) {
        if (only ? std::strcmp(only, way.name) : !std::strcmp(way.name, "test")) continue;
        std::string why;
        try { encoder = way.open(gpu, request, why); }
        catch (const std::exception &error) { why = error.what(); }
        if (encoder) return;
        reasons += (reasons.empty() ? "" : "; ") + std::string(way.name) + ": " + why;
    }
    fail("no encoder on " + gpu.name + " (" + reasons + ")");
}

// False when there is no monitor now.
bool Recorder::openMonitor()
{
    if (pictures) pictures->forget();
    mode = {};
    const int status = gpu.port.open(gpu.port.context, &mode);
    if (status && status != noMonitor && status != stale) fail("open the monitor (status " + std::to_string(status) + ")");
    if (status) { mode = {}; return false; }
    step = pace();
    std::fprintf(stderr, "READY_RECORDER monitor=%ux%u refresh=%u epoch=%u step_us=%llu\n", mode.width, mode.height, mode.refresh_millihz,
                 mode.epoch, step / 1000);
    return true;
}

uint64_t Recorder::pace() const
{
    if (!mode.refresh_millihz || !request.interval) return request.interval;
    // 60 pictures of a monitor at 120.01 Hz are every second one, not every second one with a
    // hole now and then.
    const double wanted = double(request.interval), refresh = 1e12 / mode.refresh_millihz, turns = std::max(1.0, std::round(wanted / refresh));
    return std::abs(turns * refresh - wanted) < 0.02 * wanted ? uint64_t(turns * refresh) : request.interval;
}

void Recorder::capture()
{
    uint64_t last = 0, due = 0;
    bool missed = false;
    Picture newest{}; // of the file. Its slot is not used again before there is a newer one
    const auto back = [&](unsigned slot) {
        const std::lock_guard guard(turn);
        idle |= 1u << slot;
    };
    const auto record = [&](unsigned slot, uint64_t value, uint64_t time) {
        time = std::max(time, newest.time + 1000); // never back
        due = !due || time > due + step ? time + step : due + step;
        newest = {slot, value, time, missed};
        missed = false;
        const std::lock_guard guard(turn);
        waiting.push_back(newest);
        work.notify_one();
    };
    // Nothing new. The picture that stays goes into the file again within each second, also
    // when the monitor is off: a file that is cut loses little.
    const auto rest = [&](uint32_t sequence) {
        const uint64_t time = uptime(), next = newest.time + second * 9 / 10;
        if (!newest.time) return sleep(sequence, second);
        if (time < next) return sleep(sequence, next - time);
        bool busy;
        {
            const std::lock_guard guard(turn);
            if (finished) return;
            busy = !(idle & 1u << newest.slot); // with this very picture
            if (!busy) idle &= ~(1u << newest.slot);
        }
        if (busy) return sleep(sequence, second / 10);
        record(newest.slot, newest.value, time - next < second / 10 ? next : time);
        ++repeated;
    };
    while (!stopped) {
        ReadyScanoutState now{};
        gpu.port.state(gpu.port.context, &now);
        if (!mode.epoch || now.epoch != mode.epoch) {
            if (!openMonitor()) rest(now.sequence);
            continue;
        }
        if (!now.serial || now.serial == last) { rest(now.sequence); continue; }
        // The newest picture when its turn comes, and one that is a little early.
        const uint64_t time = uptime();
        if (due && now.flip_ns + step / 4 < due && time < due) { sleep(now.sequence, due - time); continue; }
        starving = true;
        unsigned slot = 0;
        {
            const std::lock_guard guard(turn);
            if (finished) return;
            const unsigned free = newest.time ? idle & ~(1u << newest.slot) : idle;
            slot = unsigned(__builtin_ctz(free | 1u << RecorderEncoder::slots));
            if (slot < RecorderEncoder::slots) idle &= ~(1u << slot);
        }
        if (slot == RecorderEncoder::slots) { missed = true; sleep(now.sequence, 20000000); continue; }
        starving = false;

        pictures->ready();
        ReadyScanoutShown shown{};
        const int status = gpu.port.watch(gpu.port.context, &shown);
        if (status) {
            back(slot);
            if (status == noMonitor || status == stale) mode = {};
            else if (status == again) rest(now.sequence);
            else fail("hold the picture on the monitor (status " + std::to_string(status) + ")");
            continue;
        }
        ++holds;
        if (!pictures->take(shown, slot, [&] { return !gpu.port.release(gpu.port.context); })) {
            // Its program needed it. There is a newer one.
            back(slot);
            ++revoked;
            missed = true;
            continue;
        }
        held += pictures->held;
        longest = std::max(longest, pictures->held);
        last = shown.serial;
        starved += missed;
        record(slot, pictures->value, shown.flip_ns);
    }
}

void Recorder::encode()
{
    pthread_setname_np("ready.recorder.encoder");
    uint64_t key = 0;
    std::vector<uint8_t> unit;
    try {
        for (;;) {
            Picture next;
            {
                std::unique_lock guard(turn);
                work.wait(guard, [&] { return finished || !waiting.empty(); });
                if (waiting.empty()) break;
                next = waiting.front();
                waiting.pop_front();
            }
            const bool head = !key || next.time >= key + request.group;
            if (head) key = next.time;
            unit.clear();
            const uint64_t from = uptime();
            encoder->encode(next.slot, pictures->written, next.value, head, unit);
            slowest = std::max(slowest, uptime() - from);
            {
                const std::lock_guard guard(turn);
                idle |= 1u << next.slot;
            }
            if (starving.exchange(false)) wake();
            ReadyRecordingPacket packet{};
            packet.kind = READY_RECORDING_PICTURE;
            packet.flags = (head ? READY_RECORDING_KEY : 0u) | (next.dropped ? READY_RECORDING_DROPPED : 0u);
            packet.codec = encoder->codec;
            packet.width = encoder->planes.width;
            packet.height = encoder->planes.height;
            packet.pts_ns = next.time;
            if (unit.size() > READY_RECORDING_MAX_PACKET) fail("a picture larger than the stream allows");
            if (!stream.send(packet, unit.data(), unit.size())) { // Ready closed it
                const std::lock_guard guard(turn);
                finished = true;
                waiting.clear();
            } else {
                ++encoded;
                bytes += unit.size();
            }
        }
    } catch (...) {
        {
            const std::lock_guard guard(turn);
            broken = std::current_exception();
            finished = true;
        }
    }
    stop();
}

void say(const std::string &line)
{
    static std::atomic<bool> said{false};
    if (said.exchange(true)) return;
    const std::string all = line + "\n";
    (void)!write(STDOUT_FILENO, all.data(), all.size());
}

// Before Ready chooses a size: is there a monitor, and does the card encode its pictures?
void Recorder::announce()
{
    if (!openMonitor()) return say("absent");
    request.width = mode.width;
    request.height = mode.height;
    request.refresh = mode.refresh_millihz / 1000.0;
    openEncoder();
    say("ready " + std::to_string(mode.width) + " " + std::to_string(mode.height) + " " + std::to_string(mode.refresh_millihz) + " " + encoder->name);
}

void Recorder::run(const RecorderRequest &wanted)
{
    request = wanted;
    while (!stopped && !mode.epoch && (!request.width || !request.height) && !openMonitor()) usleep(100000);
    if (stopped) return;
    if (!request.width || !request.height) {
        request.width = mode.width;
        request.height = mode.height;
    }
    request.refresh = mode.refresh_millihz / 1000.0;
    request.width = std::max(request.width & ~1u, 2u);
    request.height = std::max(request.height & ~1u, 2u);
    step = pace();
    openEncoder();
    // A queue that only copies works beside the game's (NVIDIA). Without one the conversion
    // reads the picture on the monitor itself, on a compute queue (RADV).
    const char *tap = std::getenv("READY_RECORDER_TAP");
    pictures = std::make_unique<RecorderPictures>(gpu, *encoder, tap ? !std::strcmp(tap, "copy") : bool(gpu.copy));
    ReadyRecordingPacket format{};
    format.kind = READY_RECORDING_FORMAT;
    format.codec = encoder->codec;
    format.width = encoder->planes.width;
    format.height = encoder->planes.height;
    format.duration_ns = request.interval;
    if (!stream.send(format, encoder->parameters.data(), encoder->parameters.size())) return;

    std::thread second([this] { encode(); });
    std::exception_ptr failed;
    try { capture(); } catch (...) { failed = std::current_exception(); }
    {
        const std::lock_guard guard(turn);
        finished = true;
    }
    work.notify_one();
    second.join();
    std::fprintf(stderr, "READY_RECORDER end encoder=\"%s\" pictures=%llu repeated=%llu bytes=%llu gaps=%llu taken_back=%llu holds=%llu hold_us=%llu longest_us=%llu "
                 "slowest_encode_us=%llu\n", encoder->name.c_str(), encoded, repeated, bytes, starved, revoked, holds, holds ? held / holds / 1000 : 0,
                 longest / 1000, slowest / 1000);
    pictures.reset();
    encoder.reset();
    if (failed) std::rethrow_exception(failed);
    if (broken) std::rethrow_exception(broken);
}

void listen(Stream &stream)
{
    std::thread([&stream] {
        pthread_setname_np("ready.recorder.commands");
        try {
            ReadyRecordingPacket packet;
            std::vector<uint8_t> payload;
            do if (!stream.receive(packet, payload)) { stream.close(); break; } // nobody reads the rest
            while (packet.kind != READY_RECORDING_STOP);
        } catch (const std::exception &error) {
            std::fprintf(stderr, "READY_RECORDER %s\n", error.what());
        }
        stop();
    }).detach();
}

// The owner's end ends this process too: the driver's calls would wait for ever. When it
// closes in order it asks with SIGTERM first, and the file gets what was captured.
std::atomic<bool> recording{false};
void watchOwner(pid_t owner, Stream &stream)
{
    signal(SIGTERM, SIG_IGN);
    const int queue = kqueue();
    struct kevent changes[2];
    EV_SET(&changes[0], owner, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    EV_SET(&changes[1], SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
    if (queue < 0 || kevent(queue, changes, 2, nullptr, 0, nullptr) < 0 || getppid() != owner) fail("the owner of the card ended");
    std::thread([queue, &stream] {
        for (struct kevent event;;) {
            if (kevent(queue, nullptr, 0, &event, 1, nullptr) < 1) continue;
            if (event.filter == EVFILT_SIGNAL && recording) { stop(); continue; }
            stream.end("the owner of the card ended");
            _exit(1);
        }
    }).detach();
}
}

int main(int argc, char **argv)
{
    const pid_t owner = getppid();
    std::optional<Stream> stream;
    try {
        signal(SIGPIPE, SIG_IGN); // Ready reads one line. What a driver prints later has no reader
        if (argc > 2) fail("usage: ReadyRecorder [STREAM], started by ReadyGPUOwner --join SOCKET recorder");
        stream.emplace(argc == 2 ? std::atoi(argv[1]) : STDIN_FILENO);
        watchOwner(owner, *stream);
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        char path[4096], real[PATH_MAX];
        uint32_t size = sizeof(path);
        if (_NSGetExecutablePath(path, &size) || !realpath(path, real)) fail("the recorder does not know where it is");
        const auto frameworks = std::filesystem::path(real).parent_path().parent_path() / "Frameworks";
        // Not destroyed on the way out of an error: the driver may be what failed.
        auto *recorder = new Recorder(*stream, (frameworks / "libvulkan.1.dylib").string(), (frameworks / "ReadyGPUClient.dylib").string());
        recorder->announce();

        ReadyRecordingPacket packet;
        std::vector<uint8_t> payload;
        if (stream->receive(packet, payload)) {
            if (packet.kind != READY_RECORDING_START) fail("the stream does not begin with START");
            RecorderRequest request{packet.codec, packet.width, packet.height, 0, packet.duration_ns};
            if (payload.size() >= 4) std::memcpy(&request.bitrate, payload.data(), 4);
            recording = true;
            listen(*stream);
            recorder->run(request);
            packet = {};
            packet.kind = READY_RECORDING_END;
            stream->send(packet);
        }
        delete recorder;
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_RECORDER error=\"%s\"\n", error.what());
        say(std::string("error ") + error.what());
        if (stream) stream->end(error.what());
        _exit(1);
    }
}
