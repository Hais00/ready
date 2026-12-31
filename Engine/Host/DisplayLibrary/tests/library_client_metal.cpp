// SPDX-License-Identifier: GPL-3.0-only
// Build this as ReadyEngine beside ReadyLibraryClient, then pass absolute
// paths to ReadyLibraryClient, ReadyLibrary.qml and a private writable directory.
#include "../ReadyLibraryChannel.h"
#include "../ReadyLibraryClientProtocol.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <time.h>
#include <vector>

using namespace ready::library;
using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;

struct Test {
    OwnerChannel owner;
    uint64_t frames = 0;
    unsigned long long mouseEvents = 0, mouseSamples = 0;
    unsigned states = 0, actions = 0, stats = 0;
    bool initialViewport = false, scaledViewport = false;
    bool ready = false, navigated = false, opened = false, selectedByPointer = false, clicked = false;

    void command(const std::string &line)
    {
        if (owner.sendControl({clientCommand, line}) != SendResult::accepted)
            throw std::runtime_error("control send");
    }

    bool pollUntil(Clock::time_point deadline,
                   const std::function<bool(const FrameView &)> &accept = {},
                   const std::function<bool()> &acceptControl = {})
    {
        for (;;) {
            const auto time = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (time <= 0ms) return false;
            pollfd event{owner.eventFd(), short(POLLIN | (owner.wantsWrite() ? POLLOUT : 0)), 0};
            const auto status = poll(&event, 1, int(time.count()));
            if (status < 0 && errno == EINTR) continue;
            if (status == 0) return false;
            std::vector<ControlMessage> messages;
            if (status < 0 || !owner.pump(messages)) throw std::runtime_error("client connection");
            for (const auto &message : messages) {
                if (message.kind == clientError) throw std::runtime_error(message.data);
                if (message.kind == clientState) {
                    ++states;
                    ready |= message.data.find("ready ") == 0 &&
                             message.data.find("\"page\":\"library\"") != std::string::npos;
                }
                if (message.kind == clientAction) {
                    ++actions;
                    initialViewport |= message.data == R"(action {"name":"viewport","value":"640,480"})";
                    scaledViewport |= message.data == R"(action {"name":"viewport","value":"512,384"})";
                    navigated |= message.data == "action {\"name\":\"hub-select\",\"value\":\"game.second\"}";
                    opened |= message.data == "action {\"name\":\"hub-primary\",\"value\":\"game.second\"}";
                    selectedByPointer |= message.data == "action {\"name\":\"hub-select\",\"value\":\"game.first\"}";
                    clicked |= message.data == "action {\"name\":\"hub-primary\",\"value\":\"game.first\"}";
                }
                if (message.kind == clientStats) {
                    unsigned rate, ticks, published;
                    long long elapsed, render, publish;
                    unsigned long long events, samples;
                    int parsed = 0;
                    const int fields = std::sscanf(message.data.c_str(),
                        "READY_LIBRARY_CLIENT cadence target_millihz=%u elapsed_ms=%lld ticks=%u frames=%u "
                        "mouse_events=%llu mouse_samples=%llu render_us=%lld publish_us=%lld%n",
                        &rate, &elapsed, &ticks, &published, &events, &samples, &render, &publish, &parsed);
                    if (message.data.size() > 512 || fields != 8 || size_t(parsed) != message.data.size() ||
                        rate != 60000 || elapsed <= 0 || ticks < published || render < 0 || publish < 0)
                        throw std::runtime_error("invalid client cadence statistics");
                    mouseEvents += events;
                    mouseSamples += samples;
                    ++stats;
                }
            }
            if (auto latest = owner.acquireLatest()) {
                const auto frame = latest.view();
                ++frames;
                if (frame.width != 640 || frame.height != 480 || frame.stride < 640 * 4)
                    throw std::runtime_error("client geometry");
                if (accept && accept(frame)) return true;
            }
            if (acceptControl && acceptControl()) return true;
        }
    }
};

const uint8_t *pixel(const FrameView &frame, unsigned x, unsigned y)
{
    return frame.pixels + y * frame.stride + x * 4;
}

void fixtures(const std::string &root)
{
    std::ofstream art(root + "/cover.ppm", std::ios::binary);
    art << "P6\n240 360\n255\n";
    for (unsigned i = 0; i < 240 * 360; ++i) {
        constexpr char rgb[] = {char(248), char(64), char(32)};
        art.write(rgb, sizeof(rgb));
    }
    const std::string artwork = "\"artwork\":{\"source\":\"file://" + root +
        "/cover.ppm\",\"width\":240,\"height\":360}";
    std::ofstream model(root + "/model.json");
    model << R"({"schema":1,"wantsViewport":true,"shownTime":"21:45","page":"library","libraryTab":"browse","hubIndex":0,"reduceMotion":true,"libraryItems":[)"
          << R"({"id":"game.first","title":"First","gameIndex":0,"installed":true,"primary":"Play"},)"
          << R"({"id":"game.second","title":"Second","gameIndex":1,"installed":false,"primary":"Install"}],"cards":[)"
          << "{\"id\":\"first\",\"title\":\"First\",\"installed\":true,\"macOS\":false,\"windows\":true," << artwork << "},"
          << "{\"id\":\"second\",\"title\":\"Second\",\"installed\":false,\"macOS\":false,\"windows\":true," << artwork << "}]}";
    std::ofstream osd(root + "/performance.json");
    osd << R"({"schema":1,"osd":{"margin":10,"width":72,"height":32,"top":true,"left":true,"opacity":1}})";
    if (!art || !model || !osd) throw std::runtime_error("write synthetic model");
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    try {
        const std::string directory = argv[3];
        fixtures(directory);
        SpawnOptions options;
        options.executable = argv[1];
        options.workingDirectory = directory;
        options.width = 640;
        options.height = 480;
        options.refreshMilliHz = 60000;
        options.environment = {
            "QML_DISABLE_DISK_CACHE=1",
            "QSG_RHI_DISABLE_DISK_CACHE=1",
            "READY_DISPLAY_LIBRARY_SCENE=" + std::string(argv[2]),
            "READY_DISPLAY_LIBRARY_MODEL=" + directory + "/model.json",
            "READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL=" + directory + "/performance.json",
            "READY_DISPLAY_LIBRARY_FRAME_STATS=1",
            "READY_COLOR_BACKDROP_PHASE=0",
        };
        std::string error;
        Test test;
        test.owner = OwnerChannel::spawn(options, error);
        if (!test.owner) throw std::runtime_error(error);
        test.command("revision 1");
        test.command("draw 1");
        if (!test.pollUntil(Clock::now() + 8s, [&test](const auto &frame) {
            const auto *installed = pixel(frame, 100, 120);
            const auto *uninstalled = pixel(frame, 176, 103);
            return test.initialViewport && test.ready && frame.revision == 1 && installed[3] == 255 &&
                   installed[2] > 170 && installed[2] - installed[1] > 70 &&
                   uninstalled[2] > 170 && uninstalled[2] - uninstalled[1] > 70 &&
                   pixel(frame, 56, 76)[2] < 90;
        })) throw std::runtime_error("opaque library frame or rounded covers");

        test.command("focus 1");
        test.command("controller right");
        test.command("controller activate");
        test.command("scale 1.25");
        test.command("revision 2");
        if (!test.pollUntil(Clock::now() + 4s, [&test](const auto &frame) {
            return test.scaledViewport && test.navigated && test.opened && frame.revision == 2;
        })) throw std::runtime_error("controller actions or scaled frame");

        test.command("cursor 5 103");
        test.command("mouse 6 3");
        test.command("mouse 6 4");
        test.command("button left 1");
        test.command("button left 0");
        if (!test.pollUntil(Clock::now() + 4s, [&test](const auto &) { return test.selectedByPointer; }))
            throw std::runtime_error("mouse did not select the preceding library card");
        test.command("cursor 89 108");
        test.command("button left 1");
        test.command("button left 0");
        if (!test.pollUntil(Clock::now() + 4s, [&test](const auto &) { return test.clicked; }))
            throw std::runtime_error("mouse motion or release action");

        test.command("draw 0");
        test.command("focus 0");
        test.command("backdrop 1");
        test.command("osd 1");
        test.command("revision 3");
        if (test.pollUntil(Clock::now() + 150ms, [](const auto &frame) { return frame.revision == 3; }))
            throw std::runtime_error("frame produced while suspended");

        test.command("draw 1");
        if (!test.pollUntil(Clock::now() + 4s, [](const auto &frame) {
            return frame.revision == 3 && pixel(frame, 500, 300)[3] == 0 && pixel(frame, 30, 30)[3] > 240;
        })) throw std::runtime_error("transparent backdrop or OSD");

        const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 20000000;
        test.command("overlay 1 " + std::to_string(start) + " 0");
        test.command("revision 4");
        if (!test.pollUntil(Clock::now() + 4s, [](const auto &frame) {
            return frame.revision == 4 && pixel(frame, 100, 130)[3] > 200;
        })) throw std::runtime_error("transparent overlay shelf");

        test.command("focus 1");
        test.command("cursor 200 200");
        test.command("overlay 0 0 1");
        test.command("revision 5");
        if (!test.pollUntil(Clock::now() + 4s, [](const auto &frame) {
            return frame.revision == 5 && pixel(frame, 25, 300)[3] == 0 &&
                   pixel(frame, 250, 250)[3] == 0 && pixel(frame, 30, 30)[3] > 240;
        })) throw std::runtime_error("closed overlay left library or cursor pixels over the OSD");

        const auto pointerStats = [&test] { return test.mouseEvents == 2 && test.mouseSamples >= 1; };
        if (!pointerStats() && !test.pollUntil(Clock::now() + 2s, {}, pointerStats))
            throw std::runtime_error("missing client cadence statistics");

        std::printf("frames=%llu states=%u actions=%u stats=%u\n", static_cast<unsigned long long>(test.frames),
                    test.states, test.actions, test.stats);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
