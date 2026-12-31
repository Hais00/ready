// SPDX-License-Identifier: GPL-3.0-only
// Ready's side when another process owns the card: the resident display module's
// own entry point, the real client and a simulated monitor. No GPU is opened.
#define READY_LIBRARY_PROCESS_TEST 1
#define READY_RESIDENT_DISPLAY_MODULE 1
#include "../DisplayLibrary.cpp"
#include "scanout_monitor.hpp"
#include <fstream>

namespace {
void *control;
ReadyResidentDisplaySend sendLine;
std::vector<std::string> events;
Panel *monitor;
int pictures, applied, rejected;
bool other;

void received(void *, const char *line)
{
    events.emplace_back(line);
    const std::string text(line);
    const auto settings = [](const char *mode, double scale) {
        const auto json = QJsonDocument(QJsonObject{{"mode", mode}, {"scale", scale}}).toJson(QJsonDocument::Compact);
        sendLine(control, ("configure-output " + json.toBase64()).constData());
    };
    // Another size of the interface, another mode, its own again, then one it does not have.
    // The library stays the same process and is visible all the time.
    if (text == "READY_DISPLAY_LIBRARY visible" && ++pictures == 1) settings("", 1.5);
    else if (text == "READY_DISPLAY_LIBRARY configuration-applied") {
        if (++applied == 1) settings("960x540@50.000", 1);
        else if (applied == 2) { other = monitor->width == 960; settings("", 1); }
        else settings("1920x1080@60.000", 1);
    } else if (text == "READY_DISPLAY_LIBRARY configuration-rejected") {
        ++rejected;
        // The size alone, as Settings sends it while the user chooses. Only a real one counts.
        for (const char *input : {"interface-scale 9", "interface-scale nan", "interface-scale ", "interface-scale 2"}) sendLine(control, input);
        for (const char *input : {"focus 1", "key 124 1", "key 124 0", "key 36 1", "key 36 0"}) sendLine(control, input);
    } else if (text.find("\"hub-primary\"") != std::string::npos) sendLine(control, "quit");
}
}

namespace {
// The same end of the library with a game beside it, as Ready uses it.
void beside(int argc, char **argv, Panel &screen, Service &service)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    std::vector<QByteArray> heard;
    ReadyLibraryProcess library(nullptr, QSize(), 60000, 1, [&](const QByteArray &line) { heard.push_back(line); }, [] {},
                                [](const QString &, bool) {});
    const auto turn = [] { QCoreApplication::processEvents(); usleep(2000); };
    const auto await = [&](const QByteArray &line, const char *what) {
        const auto limit = now() + 20000000000ull;
        for (;;) {
            for (size_t i = 0; i < heard.size(); ++i) if (heard[i] == line) { heard.erase(heard.begin(), heard.begin() + long(i) + 1); return; }
            ensure(now() < limit && !library.unavailable(), what);
            turn();
        }
    };
    const auto settle = [&](const char *what) {
        for (const auto limit = now() + 20000000000ull; library.waiting(); turn()) ensure(now() < limit && !library.unavailable(), what);
    };
    library.configure(true, false, true, false);
    settle("a first picture");
    Game game(service.path);
    library.setGame(true);
    game.tell("move");
    await("direct 1", "the game");
    library.setMenu(true);
    await("direct 0", "the menu");
    await("overlay-shown 1", "the menu is shown");
    service.cut(); // the next client finds the menu open
    await("overlay-shown 1", "the menu of the next client");
    library.setMenu(false);
    await("overlay-shown 0", "the menu closes");
    const auto still = service.requests.load();
    const auto flips = screen.shown();
    const auto until = now() + 700000000ull;
    while (now() < until) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    ensure(service.requests == still && screen.shown() > flips + 20, "the library works behind the game");
    library.setOutput("DP-1", 1, 1, 1);
    await("configured -22", "an answer");
    game.crash();
    library.setGame(false);
    settle("the library after the game");
    std::printf("BESIDE flips=%zu\n", screen.shown() - flips);
}
}

struct ReadyLibraryProcessTest {
    // A client that takes longer to start than Ready waits for: it ends, the next one gets the monitor.
    static void slow(int argc, char **argv, const std::filesystem::path &work)
    {
        QGuiApplication app(argc, argv);
        app.setQuitOnLastWindowClosed(false);
        const auto once = work / "slow";
        std::ofstream(once).put('1');
        setenv("READY_TEST_SLOW", once.c_str(), 1);
        const auto began = now();
        const auto until = [&](const std::function<bool()> &done, const char *what) {
            for (const auto limit = now() + 25000000000ull; !done(); usleep(2000)) {
                if (now() >= limit) { // no way back: everything behind this waits for the client
                    std::fprintf(stderr, "LIBRARY_DIRECT timeout: %s\n", what);
                    _exit(1);
                }
                QCoreApplication::processEvents();
            }
        };
        auto library = std::make_unique<ReadyLibraryProcess>(nullptr, QSize(), 60000, 1, [](const QByteArray &) {}, [] {},
                                                             [](const QString &, bool) {});
        library->patience = 2000;
        library->configure(true, false, true, false);
        until([&] { return library->failures == 1; }, "a slow client is given up");
        library->patience = 20000;
        ensure(!std::filesystem::exists(once) && ready::library::OwnerChannel::children() == 1, "the slow client still runs");
        until([&] { return !library->waiting(); }, "a client after the slow one");
        const auto shown = now();
        ensure(library->failures == 1 && ready::library::OwnerChannel::children() == 1, "one client");
        library.reset();
        until([] { return !ready::library::OwnerChannel::children(); }, "the end of the last client");
        std::printf("SLOW shown_ms=%llu left_ms=%llu\n", (shown - began) / 1000000, (now() - shown) / 1000000);
        unsetenv("READY_TEST_SLOW");
    }
};

int main(int argc, char **argv)
try {
    ensure(argc == 2, "work directory");
    Panel screen(1280, 720, 60000);
    monitor = &screen;
    RKScanout *broker = brokerFor(screen);
    offerModes(broker, {{1280, 720, 60000}, {1280, 720, 59940}, {960, 540, 50000}});
    rk_scanout_output(broker, &screen.output, screen.millihz);
    int status;
    {
        Service service(broker, std::filesystem::path(argv[1]) / "direct.sock");
        setenv("READY_TEST_SCANOUT", service.path.c_str(), 1);
        const ReadyResidentDisplayClient client{nullptr, [](void *, void *value, ReadyResidentDisplaySend send) { control = value; sendLine = send; },
                                                received};
        status = ready_resident_display_embed_v2(argv[0], std::getenv("READY_DISPLAY_LIBRARY_MODEL"), &client);
        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the client notices the end of its channel
        beside(argc, argv, screen, service);
        ReadyLibraryProcessTest::slow(argc, argv, argv[1]);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    ensure(!status && !control && screen.shown() >= 1 && !screen.torn, "direct library");
    const auto told = [](const char *part) {
        return std::any_of(events.begin(), events.end(), [part](const std::string &line) { return line.find(part) != std::string::npos; });
    };
    ensure(told("\"millimeters\":[600,340]"), "the monitor's size");
    // Points of the page: 1.5 pixels each, one in each of the two modes, then two.
    for (const char *page : {"\"853,480\"", "\"960,540\"", "\"1280,720\"", "\"640,360\""}) ensure(told(page), page);
    ensure(pictures == 1 && applied == 3 && rejected == 1 && other && screen.width == 1280, "settings of the monitor");
    std::printf("DIRECT status=%d events=%zu flips=%zu applied=%d rejected=%d\n", status, events.size(), screen.shown(), applied, rejected);
    rk_scanout_output(broker, nullptr, 0);
    rk_scanout_destroy(broker);
    return 0;
} catch (const std::exception &error) {
    std::fprintf(stderr, "LIBRARY_DIRECT error=%s\n", error.what());
    std::fflush(stdout);
    _exit(1);
}
