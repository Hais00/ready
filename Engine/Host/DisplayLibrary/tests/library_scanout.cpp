// SPDX-License-Identifier: GPL-3.0-only
// The real library client against the real scanout broker, offline. A monitor
// made of a clock reads the client's own images in shared memory. A second
// client renders the same model on the Mac's GPU, as Ready does without an owner.
// A third process is a game (scanout_game.cpp): its pictures go to the monitor
// themselves, then behind the menu, then to the monitor again.
#include "../ReadyLibraryChannel.h"
#include "../ReadyLibraryClientProtocol.h"
#include "scanout_monitor.hpp"
#include "ReadyWebFrame.h"
#include <memory>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/un.h>
#include <thread>
#include <vector>

extern char **environ;
using namespace ready::library;
namespace fs = std::filesystem;

namespace {

class Client {
public:
    OwnerChannel channel;
    std::vector<std::string> log;
    uint64_t revision = 0, shown = 0, frames = 0, received = 0;
    std::vector<uint8_t> pixels;
    const bool scanout;

    Client(SpawnOptions options, bool direct) : scanout(direct)
    {
        options.scanout = direct;
        if (direct) { // the client's parent is the owner of the card, not this process
            const char *launcher = std::getenv("READY_TEST_LAUNCHER");
            ensure(launcher, "launcher");
            std::string words = launcher;
            for (size_t at = 0, next; at <= words.size(); at = next + 1) {
                next = std::min(words.find('\n', at), words.size());
                (options.launcher.empty() ? options.launcher : options.launcherArguments.emplace_back()) = words.substr(at, next - at);
            }
        }
        std::string error;
        channel = OwnerChannel::spawn(options, error);
        ensure(bool(channel), error);
    }
    void send(const std::string &line) { ensure(channel.sendControl({clientCommand, line}) == SendResult::accepted, "send " + line); }
    void pump()
    {
        std::vector<ControlMessage> messages;
        ensure(channel.pump(messages), "client lost: " + (log.empty() ? std::string() : log.back()));
        for (const auto &m : messages) {
            log.push_back(m.data);
            ensure(m.kind != clientError, m.data);
            if (m.kind == clientShown && !m.data.rfind("shown ", 0)) shown = std::stoull(m.data.substr(6));
        }
        if (auto frame = channel.acquireLatest()) {
            const auto v = frame.view();
            ++frames;
            received = v.revision;
            pixels.resize(size_t(v.width) * 4 * v.height);
            for (uint32_t y = 0; y < v.height; ++y)
                std::memcpy(pixels.data() + size_t(y) * v.width * 4, v.pixels + size_t(y) * v.stride, size_t(v.width) * 4);
        }
    }
    bool current() const { return (scanout ? shown : received) == revision; }
};

void run(std::vector<Client *> clients, const std::function<bool()> &done, const char *what, int milliseconds = 30000)
{
    const auto limit = now() + uint64_t(milliseconds) * 1000000;
    while (!done()) {
        ensure(now() < limit, std::string("timeout: ") + what);
        std::vector<pollfd> fds;
        for (auto *c : clients) fds.push_back({c->channel.eventFd(), short(POLLIN | (c->channel.wantsWrite() ? POLLOUT : 0)), 0});
        (void)poll(fds.data(), nfds_t(fds.size()), 5);
        for (auto *c : clients) c->pump();
    }
}
void idle(std::vector<Client *> clients, int milliseconds)
{
    const auto until = now() + uint64_t(milliseconds) * 1000000;
    run(clients, [&] { return now() >= until; }, "idle", milliseconds + 1000);
}

int largest(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) // of the color channels
{
    int most = a.size() == b.size() ? 0 : 255;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) if (i % 4 != 3) most = std::max(most, std::abs(a[i] - b[i]));
    return most;
}

void save(const fs::path &path, const std::vector<uint8_t> &data)
{
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
}

} // namespace

int main(int argc, char **argv)
try {
    // CLIENT SCENE.qml PAGES-DIRECTORY OUT-DIRECTORY WIDTH HEIGHT SCALE MILLIHERTZ [card]
    // With "card" the launcher is the real owner and the monitor is the real one.
    const bool real = argc == 10 && !std::strcmp(argv[9], "card");
    ensure(argc == 9 || real, "arguments");
    const fs::path work = argv[4];
    const uint32_t width = uint32_t(std::atoi(argv[5])), height = uint32_t(std::atoi(argv[6])), millihz = uint32_t(std::atoi(argv[8]));
    Panel monitor(width, height, millihz);
    RKScanout *broker = brokerFor(monitor);
    {
        Service service(broker, work / "scanout.sock");
        const auto model = work / "model.json";
        std::vector<fs::path> pages;
        for (const auto &e : fs::directory_iterator(argv[3])) if (e.path().extension() == ".json") pages.push_back(e.path());
        std::sort(pages.begin(), pages.end());
        ensure(!pages.empty(), "no pages");
        const auto use = [&](const fs::path &page) {
            fs::copy_file(page, work / "model.tmp", fs::copy_options::overwrite_existing);
            fs::rename(work / "model.tmp", model);
        };
        use(pages[0]);
        SpawnOptions options;
        options.executable = argv[1];
        options.width = width;
        options.height = height;
        options.refreshMilliHz = millihz;
        options.environment = {"PATH=/usr/bin:/bin", "HOME=" + work.string(), "TMPDIR=" + work.string() + "/",
            "QML_DISABLE_DISK_CACHE=1", "QSG_RHI_DISABLE_DISK_CACHE=1", "READY_DISPLAY_LIBRARY_FRAME_STATS=1",
            "READY_COLOR_BACKDROP_PHASE=0",
            std::string("READY_DISPLAY_LIBRARY_SCENE=") + argv[2], "READY_DISPLAY_LIBRARY_MODEL=" + model.string(),
            std::string("READY_DISPLAY_LIBRARY_SCALE=") + argv[7], "READY_TEST_SCANOUT=" + service.path.string(),
            std::string("READY_TEST_ICD=") + (real ? "" : std::getenv("READY_TEST_ICD"))};
        if (fs::exists(work / "performance.json"))
            options.environment.push_back("READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL=" + (work / "performance.json").string());
        if (real) {
            options.environment.push_back("READY_LIBRARY_CAPTURE=" + work.string());
            std::ofstream(work / "capture");
            // The owner of the card needs the profile, the card and the mode.
            for (char **entry = environ; *entry; ++entry)
                if (!std::strncmp(*entry, "READY_", 6) && std::strncmp(*entry, "READY_TEST_", 11)) options.environment.emplace_back(*entry);
        }
        auto reference = options; // the picture to match, also from an earlier build
        if (const char *other = std::getenv("READY_TEST_REFERENCE")) reference.executable = other;
        if (!real) reference.environment.push_back(std::string("READY_LIBRARY_TEST_GAME=") + std::getenv("READY_TEST_PICTURE"));
        Client apple(reference, false), card(options, true);
        const std::vector<Client *> both{&apple, &card};
        const auto everyone = [&](const std::string &line) { for (auto *c : both) c->send(line); };
        const auto revise = [&] { for (auto *c : both) c->send("revision " + std::to_string(++c->revision)); };
        const auto photo = [&] { return work / (std::to_string(card.revision) + ".bgra"); };
        const auto settled = [&](const char *what) {
            run(both, [&] { return apple.current() && card.current(); }, what, 120000);
            // Covers decode and fade in after the first frame of a page.
            const auto drawn = [&] { return real ? uint64_t(fs::last_write_time(photo()).time_since_epoch().count()) : monitor.shown(); };
            for (uint64_t a = ~0ull, b = ~0ull; a != apple.frames || b != drawn();) {
                a = apple.frames; b = drawn();
                idle(both, 700);
            }
        };
        everyone("focus 1");
        revise();
        everyone("draw 1");
        if (!real) { // the monitor is switched on after the library
            run(both, [&] { return !card.log.empty(); }, "library monitor discovery", 10000);
            idle(both, 700);
            ensure(card.log.size() == 1 && card.log[0] == "monitor 0 0 0" && !monitor.shown(), "a library without a monitor");
            rk_scanout_output(broker, &monitor.output, millihz);
        }
        for (const auto &page : pages) {
            use(page);
            everyone("model reload");
            // What Ready sends besides the model, such as its on-screen keyboard.
            std::ifstream beside(fs::path(page).replace_extension(".lines"));
            const bool keyboard = beside.good();
            for (std::string line; std::getline(beside, line);) everyone(line);
            revise();
            settled(page.stem().c_str());
            save(work / (page.stem().string() + ".apple.bgra"), apple.pixels);
            if (real) fs::rename(photo(), work / (page.stem().string() + ".scanout.bgra"));
            else save(work / (page.stem().string() + ".scanout.bgra"), monitor.photo());
            std::printf("PAGE name=%s\n", page.stem().c_str());
            if (keyboard) everyone("keyboard {}");
        }
        if (!real) { // the keyboard's text, letter by letter, in the field that has the focus
            const auto from = card.log.size();
            use(pages.front());
            everyone("model reload");
            everyone("shortcut search");
            everyone(R"(keyboard {"width":200,"height":80,"still":true,"keys":[]})");
            for (const char *key : {"-1 w6g=", "-1 4oKs", "49 IA==", "-1 YQ==", "-1 Yg==", "51 -", "123 -", "-1 QA==", "36 DQ=="})
                everyone(std::string("type ") + key);
            const auto found = [&] {
                for (size_t i = from; i < card.log.size(); ++i)
                    if (card.log[i].find("\"search\"") != std::string::npos && card.log[i].find("\"è€ @a\"") != std::string::npos) return true;
                return false;
            };
            run(both, found, "text of the on-screen keyboard", 10000);
            everyone("keyboard {}");
        }

        if (real) {
            fs::remove(work / "capture"); // reading 4K back costs several refreshes
            idle(both, 300);
            // Watch the monitor: the pointer moves for five seconds, then nothing does.
            for (unsigned i = 0; i < 1250; ++i) {
                card.send(i / 100 % 2 ? "mouse -4 -2" : "mouse 4 2");
                idle(both, 4);
            }
            idle(both, 5000);
            for (const auto &line : card.log) if (!line.rfind("READY_LIBRARY_CLIENT cadence", 0)) std::puts(line.c_str());
            card.channel.close();
            idle({&apple}, 1000);
            return 0;
        }

        // The same exposed pixel must show different art after browsing, and
        // then return exactly to the frozen shader after removing the hero.
        const auto browse = work / "10-browse-with-art.scanout.bgra";
        const auto emptyHero = work / "11-browse-without-art.scanout.bgra";
        const auto home = work / "01-library.scanout.bgra";
        if (fs::exists(browse) && fs::exists(emptyHero) && fs::exists(home)) {
            std::ifstream a(browse, std::ios::binary), b(emptyHero, std::ios::binary), c(home, std::ios::binary);
            const std::vector<uint8_t> withArt((std::istreambuf_iterator<char>(a)), {});
            const std::vector<uint8_t> withoutArt((std::istreambuf_iterator<char>(b)), {});
            const std::vector<uint8_t> shader((std::istreambuf_iterator<char>(c)), {});
            int difference = 0;
            for (uint32_t y = height / 3; y < height * 2 / 3; ++y)
                for (uint32_t x = width * 2 / 3; x < width * 5 / 6; ++x)
                    for (size_t color = 0; color < 3; ++color) {
                        const auto i = (size_t(y) * width + x) * 4 + color;
                        difference = std::max(difference, std::abs(withArt.at(i) - withoutArt.at(i)));
                    }
            ensure(difference > 40, "the browse hero did not cover the background");
            use(pages.front());
            everyone("model reload");
            revise();
            settled("backdrop after browsing the hero");
            ensure(largest(shader, monitor.photo()) <= 2, "the hero left pixels behind after going home");
        }

        // A shared page, followed by two edits in the same cell before
        // either client renders. The rest of the texture must be preserved.
        if (width >= 800 && height >= 540 && std::atof(argv[7]) <= 1.5) {
            char name[32];
            std::snprintf(name, sizeof(name), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
            using Writer = std::unique_ptr<ReadyWebWriter, decltype(&ReadyWebFrameClose)>;
            Writer writer(ReadyWebFrameCreate(name, 640, 360), ReadyWebFrameClose);
            ensure(bool(writer), "create web frame");
            std::vector<uint32_t> web(640 * 360, 0xff244266);
            auto publish = [&] { return ReadyWebFramePublish(writer.get(), web.data(), 640 * 4, web.size() * 4); };
            ensure(publish() == web.size() * 4 && publish() == 0, "web initial and idle damage");
            std::ofstream(work / "web.tmp")
                << R"({"schema":1,"page":"web","header":"Music","web":{"service":"web-music","token":"test","surface":")"
                << name << R"(","width":640,"height":360},"cards":[],"icons":{}})";
            fs::rename(work / "web.tmp", model);
            everyone("model reload");
            revise();
            settled("web first frame");
            auto checkWeb = [&](const char *id, bool changed) {
                auto pixels = monitor.photo();
                auto sample = [&](const std::vector<uint8_t> &bytes, int x, int y, uint32_t expected) {
                    const unsigned col = width * unsigned(x) / 640;
                    const unsigned row = height * unsigned(y) / 360;
                    for (int c = 0; c < 3; ++c)
                        ensure(std::abs(bytes.at((row * width + col) * 4 + c) - int((expected >> (8 * c)) & 255)) <= 2,
                               std::string("wrong web surface sample: ") + id);
                };
                for (auto *bytes : {&pixels, &apple.pixels}) {
                    sample(*bytes, 32, 32, changed ? 0xffddaa55 : 0xff244266);
                    sample(*bytes, 90, 90, changed ? 0xff44aa77 : 0xff244266);
                    sample(*bytes, 510, 270, 0xff244266);
                }
                save(work / (std::string(id) + ".apple.bgra"), apple.pixels);
                save(work / (std::string(id) + ".scanout.bgra"), pixels);
            };
            checkWeb("08-web", false);
            auto change = [&](int start, uint32_t color) {
                for (int row = start; row < start + 24; ++row)
                    std::fill_n(web.data() + row * 640 + start, 24, color);
                ensure(publish() == 24 * 24 * 4, "unexpected web damage size");
            };
            change(20, 0xffddaa55);
            change(78, 0xff44aa77);
            everyone(std::string("web-frame ") + name);
            revise();
            settled("web damage");
            checkWeb("09-web-damage", true);
            if (!std::getenv("READY_TEST_REFERENCE")) {
                // The setup panel shares the launcher frame and composites over
                // the native backdrop on both graphics paths.
                auto setupFrame = [&](double shift) {
                    std::ofstream(work / "setup.tmp")
                        << R"({"schema":1,"page":"library","reduceMotion":true,"setup":{"hueShift":)"
                        << shift << R"(,"surface":")" << name
                        << R"(","width":640,"height":360,"pointWidth":640,"pointHeight":360,)"
                        << R"("indicator":[240,240,100,2.5],"navigating":true,"leaving":false},"cards":[],"icons":{}})";
                    fs::rename(work / "setup.tmp", model);
                    everyone("model reload");
                    revise();
                    settled("setup surface");
                };
                setupFrame(0);
                auto checkSetup = [&](uint32_t expected) {
                    auto pixels = monitor.photo();
                    // Avoid the pointer at the centre of the virtual screen.
                    for (auto *bytes : {&pixels, &apple.pixels}) {
                        const auto offset = ((height / 2) * width + width * 2 / 5) * 4;
                        for (int c = 0; c < 3; ++c) {
                            const int actual = bytes->at(offset + c);
                            const int target = int((expected >> (8 * c)) & 255);
                            ensure(std::abs(actual - target) <= 2, "setup surface " +
                                   std::to_string(actual) + " instead of " + std::to_string(target));
                        }
                    }
                };
                checkSetup(0xff244266);
                const auto setupPixels = monitor.photo();
                const auto underlineY = height / 2 + unsigned(std::round(61 * std::atof(argv[7])));
                for (auto *bytes : {&setupPixels, static_cast<const std::vector<uint8_t> *>(&apple.pixels)})
                    for (int c = 0; c < 3; ++c)
                        ensure(bytes->at((underlineY * width + width / 2) * 4 + c) > 226, "missing setup focus line");
                const auto initialMac = apple.pixels;
                setupFrame(2.4);
                const int changedMonitor = largest(setupPixels, monitor.photo());
                const int changedWindow = largest(initialMac, apple.pixels);
                ensure(changedMonitor > 10 && changedWindow > 10,
                       "setup color change: " + std::to_string(changedMonitor) + "/" + std::to_string(changedWindow));
                checkSetup(0xff244266);
                for (int row = 170; row < 190; ++row)
                    std::fill_n(web.data() + row * 640, 640, 0xff3377aa);
                ensure(publish() > 0, "missing setup frame");
                everyone(std::string("web-frame ") + name);
                revise();
                settled("setup animation");
                checkSetup(0xff3377aa);
                // One model change should animate for multiple presents even
                // without further pixels from the launcher or background clock.
                char prior[32];
                std::snprintf(prior, sizeof(prior), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
                Writer outgoing(ReadyWebFrameCreate(prior, 640, 360), ReadyWebFrameClose);
                ensure(bool(outgoing), "create outgoing setup page");
                std::vector<uint32_t> old(640 * 360, 0xffc2483a);
                ReadyWebFramePublish(outgoing.get(), old.data(), 640 * 4, old.size() * 4);
                const auto beforeSlide = apple.frames;
                std::ofstream(work / "setup.tmp")
                    << R"({"schema":1,"page":"library","setup":{"surface":")" << name
                    << R"(","width":640,"height":360,"pointWidth":640,"pointHeight":360,"footer":290,"prior":{"surface":")" << prior
                    << R"(","width":640,"height":360,"direction":1,"footer":286}},"cards":[],"icons":{}})";
                fs::rename(work / "setup.tmp", model);
                everyone("model reload");
                revise();
                settled("setup compositor transition");
                ensure(apple.frames > beforeSlide + 2, "setup slide had no intermediate frames");
                checkSetup(0xff3377aa);
                if (fs::exists(work / "SetupPaint/Gold.frag.qsb")) {
                    const auto background = monitor.photo();
                    std::ofstream(work / "setup.tmp")
                        << R"({"schema":1,"page":"library","reduceMotion":true,"setup":{"surface":")" << name
                        << R"(","width":640,"height":360,"pointWidth":640,"pointHeight":360,)"
                        << R"("mark":{"width":550,"center":180,"color":"#6535ff"}},"cards":[],"icons":{}})";
                    fs::rename(work / "setup.tmp", model);
                    everyone("model reload");
                    revise();
                    settled("native setup shader");
                    ensure(largest(background, monitor.photo()) > 35, "missing native setup mark");
                }
                const auto beforeSetupClick = card.log.size();
                card.send("button left 1");
                card.send("button left 0");
                run(both, [&] {
                    for (size_t i = beforeSetupClick; i < card.log.size(); ++i)
                        if (card.log[i].find("\"setup\"") != std::string::npos &&
                            card.log[i].find("\"click,") != std::string::npos) return true;
                    return false;
                }, "click routed to setup", 5000);
                std::fill(web.begin(), web.end(), 0xff244266);
                publish();
                // The private browser is placed inside setup, with no modal page.
                std::ofstream(work / "login.tmp")
                    << R"({"schema":1,"page":"library","reduceMotion":true,"setup":{"pointWidth":640,"pointHeight":360,"browser":{}},)"
                    << R"("storeLogin":{"surface":")" << name
                    << R"(","width":640,"height":360,"x":0,"y":0,"displayWidth":640,"displayHeight":360,"interactive":true},"cards":[],"icons":{}})";
                fs::rename(work / "login.tmp", model);
                everyone("model reload");
                revise();
                settled("inline login");
                checkSetup(0xff244266);
                // The browser toolbar travels over its own surface. Changing
                // it must preserve the page below on both Metal and Vulkan.
                char toolbar[32];
                std::snprintf(toolbar, sizeof(toolbar), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
                Writer bar(ReadyWebFrameCreate(toolbar, 640, 60), ReadyWebFrameClose);
                ensure(bool(bar), "create browser toolbar");
                std::vector<uint32_t> row(640 * 60, 0xff433485);
                auto sendBar = [&] { return ReadyWebFramePublish(bar.get(), row.data(), 640 * 4, row.size() * 4); };
                ensure(sendBar() == row.size() * 4, "initial toolbar");
                std::ofstream(work / "web.tmp")
                    << R"({"schema":1,"page":"web","reduceMotion":true,"web":{"service":"browser","token":"bar","surface":")"
                    << name << R"(","width":640,"height":360,"bar":{"surface":")"
                    << toolbar << R"(","width":640,"height":60}},"cards":[],"icons":{}})";
                fs::rename(work / "web.tmp", model);
                everyone("model reload");
                revise();
                auto checkBar = [&](const char *id, uint32_t expected) {
                    settled(id);
                    auto pixels = monitor.photo();
                    for (auto *bytes : {&pixels, &apple.pixels}) {
                        for (int c = 0; c < 3; ++c) {
                            auto error = [&](unsigned y, uint32_t color) {
                                return std::abs(bytes->at((y * width + width / 2) * 4 + c) - int((color >> (8 * c)) & 255));
                            };
                            ensure(error(24, expected) <= 2 && error(height * 3 / 4, 0xff244266) <= 2, id);
                        }
                    }
                };
                checkBar("browser toolbar", 0xff433485);
                for (int y = 0; y < 60; ++y) std::fill_n(row.data() + 640 * y + 280, 80, 0xffcb8040);
                ensure(sendBar() == 80 * 60 * 4 && sendBar() == 0, "toolbar-only damage");
                everyone(std::string("web-frame ") + toolbar);
                revise();
                checkBar("browser toolbar redraw", 0xffcb8040);
            }
            if (!std::getenv("READY_TEST_REFERENCE")) { // a page whose pictures stay on the card
                char own[32];
                std::snprintf(own, sizeof(own), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
                Writer place(ReadyWebFrameCreate(own, 640, 360), ReadyWebFrameClose);
                ensure(bool(place), "create the page's surface");
                uint64_t serial = 0;
                const auto notice = [&](uint64_t stream) {
                    ReadyWebFramePublishImage(place.get(), stream, ++serial);
                    everyone(std::string("web-frame ") + own);
                    revise();
                };
                const auto close = [&](const std::vector<uint8_t> &bytes, double x, double y, uint32_t expected) {
                    const auto at = (size_t(y * height) * width + size_t(x * width)) * 4;
                    int most = 0;
                    for (int c = 0; c < 3; ++c) most = std::max(most, std::abs(bytes.at(at + c) - int((expected >> (8 * c)) & 255)));
                    return most <= 2;
                };
                const auto see = [&](const char *what, uint32_t color, uint32_t corner) {
                    settled(what);
                    const auto pixels = monitor.photo();
                    ensure(close(pixels, 0.6, 0.6, color) && close(pixels, 0.15, 0.2, corner), std::string("page on the card: ") + what);
                };
                const auto refusals = [&](const Client &client) {
                    return std::count_if(client.log.begin(), client.log.end(), [&](const std::string &line) {
                        return line.find("web-pixels") != std::string::npos && line.find(own + 1) != std::string::npos; });
                };
                auto page = std::make_unique<WebPage>(broker, 640, 360);
                page->show(0xff205080, 0xffd0a040);
                std::ofstream(work / "web.tmp")
                    << R"({"schema":1,"page":"web","reduceMotion":true,"web":{"service":"browser","token":"card","surface":")"
                    << own << R"(","width":640,"height":360},"cards":[],"icons":{}})";
                fs::rename(work / "web.tmp", model);
                everyone("model reload");
                notice(page->stream);
                see("first picture", 0xff205080, 0xffd0a040);
                // The Mac's renderer is on another GPU. It says so, once, and the card's never does.
                ensure(refusals(apple) == 1 && !refusals(card), "who can read the page");

                // Faster than the monitor. The images are fetched once each, and read in place.
                const auto torn = monitor.torn;
                for (unsigned i = 0; i < 120; ++i) {
                    page->show(0xff000000 | i * 2 << 16 | (255 - i) << 8 | 40, 0xff101010 + i);
                    notice(page->stream);
                    idle(both, 5);
                }
                page->show(0xff70c0a0, 0xff3010b0);
                notice(page->stream);
                see("last of many", 0xff70c0a0, 0xff3010b0);
                ensure(service.pageLoans == RK_PAGE_IMAGES && monitor.torn == torn, "page images");

                // Another size is another stream. Until its first picture the last one stays,
                // although the browser has destroyed it, and a stream that never was changes nothing.
                page = std::make_unique<WebPage>(broker, 320, 240);
                notice(page->stream);
                card.send("mouse 2 2");
                see("before the new size", 0xff70c0a0, 0xff3010b0);
                notice(0x1234567890abcdefull);
                see("unknown stream", 0xff70c0a0, 0xff3010b0);
                page->show(0xffb06020, 0xff20e0e0);
                notice(page->stream);
                see("new size", 0xffb06020, 0xff20e0e0);
                ensure(!refusals(card), "an ended stream is not a refusal");

                // Pictures that this renderer cannot have: it asks for the pixels.
                auto closed = std::make_unique<WebPage>(broker, 640, 360, false);
                closed->show(0xffffffff, 0xffffffff);
                notice(closed->stream);
                run(both, [&] { return refusals(card) == 1; }, "a refusal", 5000);
                closed->show(0xffffffff, 0xffffffff);
                notice(closed->stream);
                settled("after the refusal");
                ensure(refusals(card) == 1, "one refusal is enough");
                std::fill(web.begin(), web.end(), 0xff9040d0);
                ensure(ReadyWebFramePublish(place.get(), web.data(), 640 * 4, web.size() * 4) > 0, "pixels after pictures");
                everyone(std::string("web-frame ") + own);
                revise();
                see("pixels again", 0xff9040d0, 0xff9040d0);
                ensure(close(apple.pixels, 0.6, 0.6, 0xff9040d0), "pixels on the Mac");
                ensure(!ReadyWebFramePublish(place.get(), web.data(), 640 * 4, web.size() * 4), "the same pixels again");
                closed.reset();

                // Leaving the page gives the browser its images back.
                char last[32];
                std::snprintf(last, sizeof(last), "/rw-%08x%08x%08x", arc4random(), arc4random(), arc4random());
                std::strcpy(own, last);
                place.reset(ReadyWebFrameCreate(own, 640, 360));
                page->show(0xff406080, 0xffa0b0c0);
                std::ofstream(work / "web.tmp")
                    << R"({"schema":1,"page":"web","reduceMotion":true,"web":{"service":"browser","token":"last","surface":")"
                    << own << R"(","width":640,"height":360},"cards":[],"icons":{}})";
                fs::rename(work / "web.tmp", model);
                everyone("model reload");
                notice(page->stream);
                see("another surface", 0xff406080, 0xffa0b0c0);
                page->show(0xff406080, 0xffa0b0c0);
                ensure(page->inUse() == 2, "the page is read");
                use(pages.front());
                everyone("model reload");
                revise();
                settled("leave the page");
                page->show(0xff406080, 0xffa0b0c0);
                ensure(page->inUse() == 1, "nobody reads the page");
                std::printf("WEBPAGE pictures=121 loans=%u refused=1 returned=1\n", unsigned(service.pageLoans));
            }
            use(pages.front());
            everyone("model reload");
            revise();
            settled("leave web app");
        }

        // Nothing changes: no frame, no flip, no request. The library shows the
        // time, so a new minute may be drawn, by both, and the wait starts again.
        size_t flips, requests;
        for (unsigned attempt = 0;; ++attempt) {
            flips = monitor.shown();
            requests = size_t(service.requests);
            const auto frames = apple.frames;
            idle(both, 1500);
            if (apple.frames == frames || attempt == 2) break;
        }
        std::printf("IDLE ms=1500 flips=%zu requests=%zu\n", monitor.shown() - flips, size_t(service.requests) - requests);
        ensure(monitor.shown() == flips && service.requests == requests, "an unchanged page was drawn again");

        // The pointer moves faster than the monitor: one picture per refresh, no more.
        flips = monitor.shown();
        uint64_t moves = 0;
        for (const auto until = now() + 1500000000ull; now() < until; ++moves) {
            card.send(moves / 40 % 2 ? "mouse -4 -2" : "mouse 4 2");
            idle({&card}, 4);
        }
        std::map<uint64_t, unsigned> gaps;
        for (size_t i = flips + 1; i < monitor.flips.size(); ++i) ++gaps[monitor.flips[i] - monitor.flips[i - 1]];
        std::printf("MOTION moves=%llu flips=%zu same_refresh=%u", (unsigned long long)moves, monitor.shown() - flips, gaps[0]);
        for (const auto &[gap, count] : gaps) if (gap) std::printf(" gap%llu=%u", (unsigned long long)gap, count);
        std::puts("");
        ensure(!gaps[0], "two flips in one refresh");
        idle(both, 300);

        // A game takes the monitor and gives it back.
        const auto before = monitor.picture();
        requests = service.requests;
        {
            alignas(16384) static char memory[16384];
            auto *page = new (memory) RKScanoutPage{};
            auto *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
            ReadyScanoutMode mode;
            ensure(!rk_scanout_mode(game, &mode), "game mode");
            uint32_t buffers[2];
            for (auto &b : buffers) {
                const uint32_t pitch = width * 4;
                const size_t bytes = (size_t(pitch) * height + 16383) / 16384 * 16384;
                char name[32];
                std::snprintf(name, sizeof(name), "/rg%08x", arc4random());
                const int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
                shm_unlink(name);
                (void)ftruncate(fd, off_t(bytes));
                const RKScanoutImage image{0, 0, width, height, mode.fourcc, 0, pitch, uint32_t(bytes / 16384), 0};
                const RKScanoutFiles files{0, {-1, fd}};
                ensure(!rk_scanout_add(game, mode.epoch, &image, &files, &b), "game image");
                close(fd);
            }
            for (uint64_t i = 1; i <= 30; ++i) {
                ReadyScanoutState s;
                const auto b = buffers[i % 2];
                for (rk_scanout_read(page, &s); s.busy & (1u << b); rk_scanout_read(page, &s)) rk_scanout_sleep(page, s.sequence, 100000000);
                ensure(!rk_scanout_show(game, mode.epoch, b, i), "game frame");
            }
            idle(both, 200);
            const uint64_t during = service.requests;
            card.send("mouse 8 8");
            idle(both, 400);
            std::printf("GAME frames=30 library_requests_behind=%llu\n", (unsigned long long)(service.requests - during));
            ensure(service.requests == during && monitor.picture() != before, "the hidden library was drawn");
            card.send("mouse -8 -8");
            idle(both, 100);
            const auto asked = now();
            rk_scanout_leave(game);
            run(both, [&] { return monitor.picture() == before; }, "library after the game", 3000);
            std::printf("RETURN ms=%.1f same_picture=1\n", double(now() - asked) / 1e6);
        }
        idle(both, 500);

        // The monitor goes away, through a failed flip, and comes back.
        monitor.failing = true;
        card.send("mouse 3 3");
        run(both, [&] { return rk_scanout_lost(broker); }, "loss", 3000);
        rk_scanout_output(broker, nullptr, 0);
        idle(both, 500);
        monitor.failing = false;
        card.send("mouse -3 -3");
        const auto back = monitor.shown();
        rk_scanout_output(broker, &monitor.output, millihz);
        run(both, [&] { return monitor.shown() > back && monitor.picture() == before; }, "picture after the loss", 10000);
        idle(both, 300);
        std::printf("LOSS returned=1 flips=%zu\n", monitor.shown() - back);

        // A game of its own process, and the menu over it. `said` is the library's last word on something.
        {
            const std::string picture = std::getenv("READY_TEST_PICTURE");
            std::ifstream file(picture, std::ios::binary);
            const std::vector<uint8_t> still((std::istreambuf_iterator<char>(file)), {});
            const auto said = [&](const std::string &line) {
                const auto word = line.substr(0, line.find(' ') + 1);
                for (auto i = card.log.rbegin(); i != card.log.rend(); ++i) if (!i->rfind(word, 0)) return *i == line;
                return false;
            };
            const auto longest = [&](size_t from) { // refreshes between two flips
                uint64_t most = 0;
                for (size_t i = from + 1; i < monitor.flips.size(); ++i) most = std::max(most, monitor.flips[i] - monitor.flips[i - 1]);
                return (unsigned long long)most;
            };
            const auto overlay = [&](bool open, double later, double from) {
                everyone(std::string(open ? "overlay 1 " : "overlay 0 ") + std::to_string(now() + uint64_t(later * 1e9)) + " " + std::to_string(from));
            };
            auto game = std::make_unique<Game>(service.path);
            everyone("game 1");
            game->tell("still");
            run(both, [&] { return said("direct 1"); }, "the game on the monitor", 10000);
            idle(both, 200);
            ensure(!largest(monitor.photo(), still), "the game's own picture is not on the monitor");

            // Meanwhile the library draws its menu where nobody sees it: no flip and no picture
            // of the game. Covers of a page take their time to decode.
            idle(both, 2000);
            ensure(!service.taken && !largest(monitor.photo(), still), "a rehearsal is not for the monitor");

            // Direct: the library neither draws nor asks for anything, also when its state changes.
            game->tell("move");
            idle(both, 200);
            const uint64_t asked = service.requests;
            size_t shown = monitor.shown();
            card.send("mouse 5 5");
            idle(both, 1000);
            std::printf("DIRECT flips=%zu library_requests=%llu longest_gap=%llu\n", monitor.shown() - shown,
                        (unsigned long long)(service.requests - asked), longest(shown));
            ensure(service.requests == asked && monitor.shown() - shown > millihz / 1000 / 2, "the library works behind a game");
            card.send("mouse -5 -5");

            // Opening. The fade starts late, so the first composed frame is the game's picture alone.
            game->tell("still");
            idle(both, 200);
            shown = monitor.shown();
            const auto began = now();
            overlay(true, 0.5, 0);
            revise();
            run(both, [&] { return said("direct 0"); }, "the library on the monitor", 10000);
            const double opened = double(now() - began) / 1e6, held = double(service.held) / 1e6;
            const auto first = monitor.photo();
            std::printf("OPEN ms=%.1f picture_held_ms=%.1f longest_gap=%llu first_frame_difference=%d\n", opened, held, longest(shown), largest(first, still));
            // Nothing is built for the first time here. SwiftShader draws a frame of this size in 20 ms or less.
            ensure(width > 1280 || (opened < 70 && held < 40), "the menu was not ready to open");
            // The scene samples with a linear filter. SwiftShader is off by up to a thirtieth of a
            // texel, between neighbours that differ by 170. Another picture differs by far more.
            ensure(largest(first, still) <= 8, "the first composed frame is not the game's picture");
            run(both, [&] { return said("overlay-shown 1"); }, "overlay-shown", 3000);
            idle(both, 1000);
            everyone("cursor 400 300"); // only one of the two has followed the pointer so far
            const fs::path fixtures = argv[3];
            for (const auto &page : {pages.front(), fixtures / "06-settings.json", fixtures / "07-modal.json", work / "session.json"}) {
                game->tell("still"); // the library draws again for every picture of it
                use(page);
                everyone("model reload");
                revise();
                idle(both, 300);
                game->tell("pause");
                settled(("menu over " + page.stem().string()).c_str());
                const auto name = "1" + page.stem().string() + "-over-game";
                save(work / (name + ".apple.bgra"), apple.pixels);
                save(work / (name + ".scanout.bgra"), monitor.photo());
                std::printf("PAGE name=%s\n", name.c_str());
            }

            // The backdrop moves with the game, which keeps its pace.
            game->tell("move");
            idle(both, 300);
            shown = monitor.shown();
            const uint64_t steps = service.games;
            std::set<uint64_t> different;
            for (const auto until = now() + 1500000000ull; now() < until;) { idle(both, 5); different.insert(monitor.picture()); }
            std::printf("LIVE composed_flips=%zu different=%zu game_pictures=%llu refreshes=%u\n", monitor.shown() - shown, different.size(),
                        (unsigned long long)(service.games - steps), millihz * 3 / 2000);
            // At a larger size the software driver of either program takes every core from the other.
            ensure(different.size() > 10 && (width > 1280 || service.games - steps > millihz * 3 / 2000 * 7 / 10), "the backdrop stands still");

            // Closing: at the end of the fade the game's newest picture is back, with one flip.
            game->tell("still");
            idle(both, 300);
            shown = monitor.shown();
            const auto closing = now();
            overlay(false, 0, 1);
            run(both, [&] { return said("direct 1"); }, "the game's picture back", 5000);
            std::printf("CLOSE ms=%.1f longest_gap=%llu\n", double(now() - closing) / 1e6, longest(shown));
            ensure(said("overlay-shown 0") && now() - closing >= 240000000 && !largest(monitor.photo(), still), "closing");

            // Another mode, asked by the library, with the game running. First one that is not there.
            offerModes(broker, {{width, height, millihz}, {960, 540, 50000}});
            card.send("configure 7680 4320 60000");
            run(both, [&] { return said("configured -22"); }, "a mode that is not there", 3000);
            game->tell("move");
            idle(both, 300);
            ensure(said("direct 1") && monitor.width == width, "a refused mode changed the monitor");
            shown = monitor.shown();
            card.send("configure 960 540 50000");
            run(both, [&] { return said("configured 0") && said("monitor 960 540 50000") && said("direct 1") && monitor.shown() > shown + 5; },
                "another mode", 10000);
            overlay(true, 0, 0);
            run(both, [&] { return said("overlay-shown 1"); }, "the menu in the other mode", 10000);
            idle(both, 500);
            ensure(monitor.photo().size() == 960 * 540 * 4, "size of the other mode");
            card.send("configure " + std::to_string(width) + " " + std::to_string(height) + " " + std::to_string(millihz));
            run(both, [&] { return monitor.width == width && said("monitor " + std::to_string(width) + " " + std::to_string(height) + " " + std::to_string(millihz)); },
                "the former mode", 10000);
            idle(both, 800);
            std::printf("MODE refused=1 changed=2\n");

            // The game crashes under the open menu: the library is there as usual.
            shown = monitor.shown();
            game->crash();
            use(pages[0]);
            everyone("model reload");
            everyone("game 0");
            everyone("cursor 10 10");
            idle(both, 100);
            everyone("cursor 400 300");
            revise();
            settled("the library after a crash");
            ensure(largest(apple.pixels, monitor.photo()) < 256 && said("direct 0") && said("overlay-shown 0"), "after the crash");
            save(work / "20-after-crash.apple.bgra", apple.pixels);
            save(work / "20-after-crash.scanout.bgra", monitor.photo());
            std::printf("CRASH longest_gap=%llu\n", longest(shown));

            // The library goes with the menu open: the game has the monitor, without a mode set.
            game = std::make_unique<Game>(service.path);
            everyone("game 1");
            game->tell("still");
            run(both, [&] { return said("direct 1"); }, "the second game", 10000);
            overlay(true, 0, 0);
            run(both, [&] { return said("overlay-shown 1"); }, "its menu", 10000);
            card.channel.close();
            const auto limit = now() + 5000000000ull;
            while (largest(monitor.photo(), still)) { ensure(now() < limit, "the game after the library"); idle({&apple}, 20); }
            std::printf("LEFT same_picture=1\n");
            game->tell("quit");
            ensure(!game->end(), "the game's end");
        }

        // The client ends: the last picture stays on the monitor.
        const auto last = monitor.picture();
        card.channel.close();
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        ensure(monitor.picture() == last, "the picture left with its client");
        apple.channel.close();
    }
    std::printf("SCANOUT flips=%zu torn=%llu\n", monitor.shown(), (unsigned long long)monitor.torn);
    ensure(!monitor.torn, "a visible image was changed");
    rk_scanout_output(broker, nullptr, 0);
    rk_scanout_destroy(broker);
    return 0;
} catch (const std::exception &error) {
    std::fflush(stdout);
    std::fprintf(stderr, "LIBRARY_SCANOUT error=%s\n", error.what());
    _exit(1);
}
