// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLibraryChannel.h"
#include "ReadyLibraryClientProtocol.h"
#include "ReadyLibraryClientScene.h"
#include "ReadyLibraryRenderer.h"
#include "ReadyFrameClock.h"
#include "ReadyInterfaceScale.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSocketNotifier>
#include <QtCore/QTimer>
#include <QtGui/QGuiApplication>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <iterator>
#include <mach-o/dyld.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <time.h>
#include <utility>
#include <vector>

namespace {

using namespace ready::library;

std::filesystem::path clientExecutable()
{
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> path(size);
    if (_NSGetExecutablePath(path.data(), &size) != 0)
        throw std::runtime_error("resolve Ready library client executable");
    return std::filesystem::canonical(path.data());
}

bool flag(const QByteArray &word) { return word == "0" || word == "1"; }

class LibraryClient {
    ClientChannel &channel;
    std::unique_ptr<ReadyLibraryRenderer> graphics;
    QSize size;
    uint32_t rate;
    QSocketNotifier readSocket, writeSocket;
    QTimer frameTimer, performanceTimer, statsTimer, rehearsalTimer;
    QElapsedTimer statsClock;
    const bool measure = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
    qint64 renderNs = 0, publishNs = 0;
    unsigned ticks = 0, frames = 0;
    QFileSystemWatcher modelWatcher;
    std::unique_ptr<ReadyLibraryClientScene> scene;
    std::deque<ControlMessage> outgoing;
    size_t outgoingBytes = 0;
    const bool scanout; // the monitor paces this process, not a timer
    uint64_t revision = 0, reported = 0;
    int64_t nextFrameAt = 0;
    double scale = 1;
    QString lastPage;
    bool lastModal = false;
    bool drawing = false;
    bool rendering = false;
    bool osdPlaying = false;
    bool announced = false;
    bool menuShown = false, gameDirect = false;
    bool stopped = false;
    int status = 0;

public:
    LibraryClient(ClientChannel &connection, std::unique_ptr<ReadyLibraryRenderer> renderer, ReadyLibraryDisplay display)
        : channel(connection), graphics(std::move(renderer)), size(display.size),
          rate(ReadyFrameClock::rate(display.milliHz)),
          readSocket(channel.eventFd(), QSocketNotifier::Read),
          writeSocket(channel.eventFd(), QSocketNotifier::Write),
          scanout(channel.scanout())
    {
        writeSocket.setEnabled(false);
        frameTimer.setSingleShot(true);
        frameTimer.setTimerType(Qt::PreciseTimer);
        performanceTimer.setInterval(250);
        rehearsalTimer.setSingleShot(true);
        QObject::connect(&rehearsalTimer, &QTimer::timeout, &rehearsalTimer, [this] { guarded([this] { rehearse(); }); });
        QObject::connect(&frameTimer, &QTimer::timeout, &frameTimer, [this] {
            guarded([this] { render(); });
        });
        QObject::connect(&performanceTimer, &QTimer::timeout, &performanceTimer, [this] {
            guarded([this] { scene->input("performance reload"); });
        });
        const auto pump = [this] { guarded([this] { readCommands(); }); };
        QObject::connect(&readSocket, &QSocketNotifier::activated, &readSocket, pump);
        QObject::connect(&writeSocket, &QSocketNotifier::activated, &writeSocket, pump);

        const auto qml = qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCENE");
        const auto model = qEnvironmentVariable("READY_DISPLAY_LIBRARY_MODEL");
        const auto performance = qEnvironmentVariable("READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL");
        if (qml.isEmpty()) throw std::runtime_error("Ready library scene path is missing");

        const auto initialScale = qEnvironmentVariable("READY_DISPLAY_LIBRARY_SCALE").toDouble();
        if (readyInterfaceScale(initialScale)) scale = initialScale;
        scene = std::make_unique<ReadyLibraryClientScene>(std::move(graphics), qml, model, performance,
            [this](const QByteArray &action) { guarded([&] { send(clientAction, action); }); },
            [this] { schedule(); });
        scene->setDrawing(drawing);
        scene->setViewport(size, scale, rate);
        watch(model, "model reload");
        watch(performance, "performance reload");
        if (measure) {
            QObject::connect(&statsTimer, &QTimer::timeout, &statsTimer, [this] {
                guarded([this] { reportStats(); });
            });
            statsClock.start();
            statsTimer.start(1000);
        }
        // The owner seals the initial state with a revision followed by draw 1.
        // Never render the default model or publish an unconfigured frame.
    }

    // Ready can close the channel while the page still loads. The first action is then the
    // first to know, before the event loop runs, where a request to leave it has no effect.
    int run() const { return stopped ? status : QCoreApplication::exec(); }

    // After a flip, a loss or a return of the monitor.
    void flipped()
    {
        guarded([this] {
            if (const auto shown = scene->shown(); shown != reported) {
                reported = shown;
                send(clientShown, "shown " + QByteArray::number(qulonglong(shown)));
            }
            follow();
            if (scene->needsTick()) schedule();
        });
    }

    void publish(const QByteArray &pixels, QSize extent, uint64_t value)
    {
        if (!channel.publish({reinterpret_cast<const uint8_t *>(pixels.constData()), uint32_t(extent.width()),
                              uint32_t(extent.height()), uint32_t(extent.width()) * 4, 0, size_t(pixels.size()), value}))
            stop(0);
    }

    void receive(const std::vector<ControlMessage> &messages)
    {
        guarded([&] {
            for (const auto &message : messages)
                if (!stopped && message.kind == clientCommand)
                    command(QByteArray::fromRawData(message.data.data(), qsizetype(message.data.size())));
        });
    }

private:
    static QByteArray describe(const ReadyLibraryDisplay &display)
    {
        return "monitor " + QByteArray::number(display.size.width()) + " " + QByteArray::number(display.size.height()) + " " +
            QByteArray::number(display.milliHz);
    }

    // What the owner's page says besides the flips. It wakes this process, nothing polls.
    void follow()
    {
        if (const auto display = scene->displayChanged()) {
            size = display->size;
            rate = ReadyFrameClock::rate(display->milliHz);
            send(clientShown, describe(*display));
            if (!display->outputs.isEmpty()) send(clientShown, "display-capabilities " + display->outputs);
            scene->setViewport(size, scale, rate);
        }
        if (const bool direct = scene->gameDirect(); direct != gameDirect) {
            gameDirect = direct;
            send(clientShown, direct ? "direct 1" : "direct 0");
        }
        if (!menuShown && scanout && drawing && !rehearsalTimer.isActive()) rehearsalTimer.start(0); // does nothing when there is nothing to do
        if (const bool shown = scene->menuShown(); shown != menuShown) {
            menuShown = shown;
            if (shown) std::fprintf(stderr, "%s\n", scene->menuReport().c_str());
            send(clientShown, shown ? "overlay-shown 1" : "overlay-shown 0");
        }
    }

    void rehearse()
    {
        if (!drawing || rendering) return;
        if (const auto next = scene->rehearse()) rehearsalTimer.start(*next);
    }

    void watch(const QString &path, const QByteArray &command)
    {
        if (path.isEmpty()) return;
        const QString parent = QFileInfo(path).absolutePath();
        if (!modelWatcher.directories().contains(parent)) modelWatcher.addPath(parent);
        if (QFileInfo::exists(path)) modelWatcher.addPath(path);
        // Swift replaces both files atomically, often in the same folder.
        // Re-arm the replaced file without rereading the entire catalog
        // on every sensor update. Resume always reads the latest state.
        const auto reload = [this, path, command](const QString &changed) {
            const bool attached = modelWatcher.files().contains(path);
            if (changed != path && attached) return;
            if (!attached && !modelWatcher.addPath(path)) return;
            if (drawing) guarded([&] { scene->input(command); });
        };
        QObject::connect(&modelWatcher, &QFileSystemWatcher::directoryChanged, &modelWatcher, reload);
        QObject::connect(&modelWatcher, &QFileSystemWatcher::fileChanged, &modelWatcher, reload);
    }

    template <class Work> void guarded(Work work)
    {
        if (stopped) return;
        try {
            work();
        } catch (const std::exception &error) {
            std::fprintf(stderr, "READY_LIBRARY_CLIENT %s\n", error.what());
            channel.sendControl({clientError, error.what()});
            stop(1);
        }
    }

    void stop(int code)
    {
        stopped = true;
        status = code;
        readSocket.setEnabled(false);
        writeSocket.setEnabled(false);
        frameTimer.stop();
        performanceTimer.stop();
        statsTimer.stop();
        rehearsalTimer.stop();
        QCoreApplication::exit(code);
    }

    void reportStats()
    {
        const auto pointer = scene->takePointerCounts();
        char report[512];
        const int length = std::snprintf(report, sizeof(report),
            "READY_LIBRARY_CLIENT cadence target_millihz=%u elapsed_ms=%lld ticks=%u frames=%u "
            "mouse_events=%llu mouse_samples=%llu render_us=%lld publish_us=%lld",
            rate, static_cast<long long>(statsClock.restart()), std::exchange(ticks, 0), std::exchange(frames, 0),
            static_cast<unsigned long long>(pointer.events), static_cast<unsigned long long>(pointer.samples),
            static_cast<long long>(std::exchange(renderNs, 0) / 1000),
            static_cast<long long>(std::exchange(publishNs, 0) / 1000));
        if (length > 0 && size_t(length) < sizeof(report))
            send(clientStats, QByteArray(report, length));
    }

    void schedule(int idle = 0)
    {
        if (!drawing || rendering || stopped || frameTimer.isActive()) return;
        if (scanout) {
            // A finished flip calls again. Nothing is drawn ahead of it.
            if (scene && scene->canDraw()) frameTimer.start(idle);
            return;
        }
        const auto now = int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        const int64_t wait = std::max<int64_t>(0, nextFrameAt - now);
        frameTimer.start(int((wait + 999999) / 1000000));
    }

    void render()
    {
        rendering = true;
        readCommands();
        if (stopped || !drawing) {
            rendering = false;
            return;
        }
        const auto now = int64_t(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        const int64_t period = (1000000000000LL + rate / 2) / rate;
        // Drop missed deadlines after a stall without accumulating render work.
        if (now - nextFrameAt > period) nextFrameAt = now;
        nextFrameAt += period;

        QElapsedTimer stage;
        if (measure) {
            ++ticks;
            stage.start();
        }
        const auto frame = scene->tick(revision);
        if (stopped) return;
        if (frame) {
            if (measure) {
                ++frames;
                publishNs += frame->presentNs;
                renderNs += stage.nsecsElapsed() - frame->presentNs;
            }
            if (!announced || frame->page != lastPage || frame->modal != lastModal) {
                const auto state = QJsonDocument(QJsonObject{{"page", frame->page}, {"modal", frame->modal}})
                                       .toJson(QJsonDocument::Compact);
                send(clientState, (announced ? "page " : "ready ") + state);
                announced = true;
                lastPage = frame->page;
                lastModal = frame->modal;
            }
            if (!stopped) flush();
        }
        rendering = false;
        if (scanout) follow(); // a menu that has closed is seen at once
        // A transition that has not begun yet changes nothing: do not spin until it does.
        if (scene->needsTick()) schedule(frame ? 0 : 2);
    }

    void send(uint32_t kind, const QByteArray &line)
    {
        constexpr size_t limit = 256 * 1024;
        if (size_t(line.size()) > limit - outgoingBytes)
            throw std::runtime_error("Ready library owner is not draining control messages");
        outgoing.push_back({kind, std::string(line.constData(), size_t(line.size()))});
        outgoingBytes += size_t(line.size());
        flush();
    }

    void flush()
    {
        while (!outgoing.empty()) {
            const auto sent = channel.sendControl(outgoing.front());
            if (sent == SendResult::disconnected) return stop(0);
            if (sent == SendResult::invalid) throw std::runtime_error("invalid Ready library client message");
            if (sent == SendResult::wouldBlock) break;
            outgoingBytes -= outgoing.front().data.size();
            outgoing.pop_front();
        }
        writeSocket.setEnabled(channel.wantsWrite() || !outgoing.empty());
    }

    void readCommands()
    {
        std::vector<ControlMessage> messages;
        if (!channel.pump(messages)) return stop(0);
        receive(messages);
        if (!stopped) flush();
    }

    void command(const QByteArray &line)
    {
        if (line.startsWith("controller-live ") || line.startsWith("controller-maps ") || line.startsWith("keyboard ") ||
            line.startsWith("keyboard-focus "))
            return scene->input(line);
        const auto parts = line.simplified().split(' ');
        if (parts.size() < 2) return;
        const auto &name = parts[0];
        const auto &value = parts[1];
        if (name == "draw" && parts.size() == 2 && flag(value)) {
            const bool enabled = value == "1";
            if (drawing == enabled) return;
            drawing = enabled;
            scene->setDrawing(enabled);
            if (drawing) {
                nextFrameAt = 0;
                scene->input("model reload");
                scene->input("performance reload");
                scene->requestFrame();
                if (osdPlaying) performanceTimer.start();
            } else {
                frameTimer.stop();
                performanceTimer.stop();
                scene->input("focus 0");
            }
        } else if (name == "scale" && parts.size() == 2) {
            bool valid = false;
            const auto requested = value.toDouble(&valid);
            if (valid && readyInterfaceScale(requested)) {
                scale = requested;
                scene->setViewport(size, scale, rate);
            }
        } else if (name == "revision" && parts.size() == 2) {
            bool valid = false;
            const auto next = value.toULongLong(&valid);
            if (valid && next > revision) {
                revision = next;
                scene->requestFrame();
            }
        } else if (name == "backdrop" && parts.size() == 2 && flag(value)) {
            scene->setBackdrop(value == "1");
        } else if (name == "game" && parts.size() == 2 && flag(value)) {
            scene->setGame(value == "1");
        } else if (name == "configure" && (parts.size() == 4 || parts.size() == 5)) {
            bool valid[3];
            const std::array<uint32_t, 3> mode{value.toUInt(&valid[0]), parts[2].toUInt(&valid[1]), parts[3].toUInt(&valid[2])};
            const int status = valid[0] && valid[1] && valid[2] ?
                scene->configure(parts.size() == 5 ? parts[4].toStdString() : std::string(), mode) : -22;
            send(clientShown, "configured " + QByteArray::number(status));
            follow();
        } else if (name == "osd" && parts.size() == 2 && flag(value)) {
            osdPlaying = value == "1";
            scene->setOSD(osdPlaying);
            if (osdPlaying && drawing) performanceTimer.start();
            else performanceTimer.stop();
        } else if (name == "overlay" && parts.size() == 4 && flag(value)) {
            bool validTime = false, validOpacity = false;
            const auto start = parts[2].toULongLong(&validTime);
            const auto opacity = parts[3].toDouble(&validOpacity);
            if (validTime && validOpacity && opacity >= 0.0 && opacity <= 1.0)
                scene->setOverlay(value == "1", start, opacity);
        } else if (name == "cursor" && parts.size() == 3) {
            bool validX = false, validY = false;
            const auto x = value.toDouble(&validX);
            const auto y = parts[2].toDouble(&validY);
            if (validX && validY && std::isfinite(x) && std::isfinite(y))
                scene->setCursor(x, y);
        } else {
            scene->input(line);
        }
    }
};

// The monitor can be off when the library starts. Ready's messages are kept.
std::optional<ReadyLibraryDisplay> awaitDisplay(ReadyLibraryRenderer &renderer, ClientChannel &channel, std::vector<ControlMessage> &early)
{
    for (bool told = false;; told = true) {
        const auto display = renderer.display();
        if (!told || display) { // see LibraryClient::describe()
            const auto line = "monitor " + std::to_string(display ? display->size.width() : 0) + " " +
                std::to_string(display ? display->size.height() : 0) + " " + std::to_string(display ? display->milliHz : 0);
            if (channel.sendControl({clientShown, line}) != SendResult::accepted) return std::nullopt;
            if (display && !display->outputs.isEmpty() &&
                channel.sendControl({clientShown, "display-capabilities " + display->outputs.toStdString()}) != SendResult::accepted)
                return std::nullopt;
        }
        if (display) return display;
        pollfd ready{channel.eventFd(), short(POLLIN | (channel.wantsWrite() ? POLLOUT : 0)), 0};
        (void)poll(&ready, 1, 500);
        std::vector<ControlMessage> messages;
        const bool alive = channel.pump(messages);
        early.insert(early.end(), std::make_move_iterator(messages.begin()), std::make_move_iterator(messages.end()));
        if (!alive || early.size() > 4096) return std::nullopt;
    }
}

} // namespace

int main(int argc, char **argv)
{
    ClientChannel channel;
    try {
        std::string error;
        const auto executable = clientExecutable();
        channel = ClientChannel::connectFromArguments(argc, argv, error, (executable.parent_path() / "ReadyEngine").string());
        if (!channel) throw std::runtime_error(error);

        // No window, no Dock and the same font engine for both renderers. The Cocoa
        // plugin sets the system font with a tighter tracking: every text moves.
        qputenv("QT_QPA_PLATFORM", "offscreen");
        qunsetenv("QSG_RHI_BACKEND");
        qunsetenv("QT_QUICK_BACKEND");
        int qtArgc = 1;
        char *qtArgv[] = {argv[0], nullptr};
        QGuiApplication app(qtArgc, qtArgv);
        app.setQuitOnLastWindowClosed(false);
        LibraryClient *running = nullptr;
        std::vector<ControlMessage> early;
        std::unique_ptr<ReadyLibraryRenderer> renderer;
        std::optional<ReadyLibraryDisplay> display;
        if (channel.scanout()) {
            const auto frameworks = executable.parent_path().parent_path() / "Frameworks";
            renderer = readyScanoutRenderer((frameworks / "libvulkan.1.dylib").string(), (frameworks / "ReadyGPUClient.dylib").string(),
                                            [&running] { if (running) running->flipped(); });
            display = awaitDisplay(*renderer, channel, early);
            if (!display) return 0; // Ready has ended
        } else {
            renderer = readyAppleRenderer([&running](const QByteArray &pixels, QSize size, uint64_t revision) {
                running->publish(pixels, size, revision);
            });
            display = {QSize(int(channel.width()), int(channel.height())), channel.refreshMilliHz()};
        }
        LibraryClient client(channel, std::move(renderer), *display);
        running = &client;
        client.receive(early);
        return client.run();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "READY_LIBRARY_CLIENT %s\n", error.what());
        if (channel) channel.sendControl({clientError, error.what()});
        return 1;
    }
}
