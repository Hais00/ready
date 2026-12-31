// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyLibraryChannel.h"
#include "ReadyLibraryClientProtocol.h"
#include "ReadyLibraryPresenter.h"
#include "RHGOverlayTransition.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QSocketNotifier>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <time.h>
#include <utility>

extern char **environ;

// Ready's end of the external library. The helper owns every library QML item.
// With a plane, the owner of the display sees one transparent plane, plus
// actions. Without one, the helper shows its frames on the card's monitor by
// itself, as a client of the process named in READY_LIBRARY_OWNER, and only
// input and actions pass here. No frame arrival calls the Vulkan driver or waits
// for the producer.
class ReadyLibraryProcess final : public QObject {
#ifdef READY_LIBRARY_PROCESS_TEST
    friend struct ReadyLibraryProcessTest;
#endif
    using Channel = ready::library::OwnerChannel;
    using Message = ready::library::ControlMessage;
    using Result = ready::library::SendResult;
    struct Launch {
        Channel connection;
        std::string error;
    };

    ReadyLibraryPresenter *const plane;
    const QSize extent;
    const uint32_t rate;
    std::function<void(const QByteArray &)> notify;
    std::function<void()> changed;
    std::function<void(const QString &, bool)> page;
    Channel channel;
    QThread *bootstrap = nullptr;
    std::unique_ptr<QSocketNotifier> incoming, outgoing;
    QTimer watchdog, retry;
    QElapsedTimer health;
    std::deque<Message> pending;
    std::deque<QByteArray> early;
    size_t pendingBytes = 0;
    uint64_t revision = 1, appliedRevision = 0, consumed = 0;
    bool wanted = false, backdrop = false, menu = false, osd = false;
    bool fresh = false, focused = false, failed = false, stopping = false;
    const bool measure = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
    unsigned failures = 0;
    double zoom;
    QByteArray controller, maps, keyboard, keyboardFocus;
    QString failure;
    bool playing = false, overMenu = false; // a game on the card's monitor, the menu over it
    RHGOverlayTransition motion{};

    static double uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1.0e-9; }
    void sendMenu()
    {
        send(QByteArray(overMenu ? "overlay 1 " : "overlay 0 ") + QByteArray::number(qulonglong(motion.began * 1.0e9)) + " " +
             QByteArray::number(motion.from, 'g', 10));
    }

    ready::library::SpawnOptions options() const
    {
        ready::library::SpawnOptions opts;
        const QString path = QCoreApplication::applicationDirPath() + "/ReadyLibraryClient";
        const QFileInfo file(path);
        if (!file.isExecutable() || !file.isFile() || file.isSymLink())
            throw std::runtime_error("Missing signed ReadyLibraryClient beside ReadyEngine");
        opts.executable = QFile::encodeName(file.absoluteFilePath()).toStdString();
        opts.width = uint32_t(extent.width());
        opts.height = uint32_t(extent.height());
        opts.refreshMilliHz = rate;
        opts.environment.emplace_back("PATH=/usr/bin:/bin");
        if (!plane) {
            // The owner of the card needs its profile, the card and the mode.
            opts.scanout = true;
            opts.launcher = qgetenv("READY_LIBRARY_OWNER").toStdString();
            const QByteArray socket = qgetenv("READY_GPU_SERVICE");
            opts.service = !socket.isEmpty(); // a client of the owner that already runs, beside the games
            if (opts.service) opts.launcherArguments = {"--join", socket.toStdString(), "library"};
            else opts.launcherArguments = {"--program", qgetenv("QT_VULKAN_LIB").toStdString(), qgetenv("READY_LIBRARY_OWNER_BACKEND").toStdString()};
            for (char **entry = environ; *entry; ++entry)
                if (!std::strncmp(*entry, "READY_", 6) && std::strncmp(*entry, "READY_DISPLAY_LIBRARY_", 22))
                    opts.environment.emplace_back(*entry);
        }
        opts.environment.emplace_back("READY_DISPLAY_LIBRARY_SCALE=" + QByteArray::number(zoom, 'g', 12).toStdString());
        // Do not inherit a Wine prefix, a store environment, a GPU profile,
        // driver selectors, credentials or control descriptors.
        for (const char *key : {"HOME", "TMPDIR", "LANG", "LC_ALL", "LC_CTYPE",
                 "READY_DISPLAY_LIBRARY_SCENE", "READY_DISPLAY_LIBRARY_MODEL",
                 "READY_DISPLAY_LIBRARY_PERFORMANCE_MODEL", "READY_DISPLAY_LIBRARY_FRAME_STATS"}) {
            const QByteArray value = qgetenv(key);
            if (!value.isEmpty()) opts.environment.emplace_back(std::string(key) + "=" + value.toStdString());
        }
        // The scanout child already receives these via the owner's READY_ settings.
        // Keep the offscreen client's diagnostic clock options explicit as well.
        if (plane) {
            for (const char *key : {"READY_LANGUAGE", "READY_COLOR_BACKDROP_MOTION", "READY_COLOR_BACKDROP_PHASE"}) {
                const QByteArray value = qgetenv(key);
                if (!value.isEmpty()) opts.environment.emplace_back(std::string(key) + "=" + value.toStdString());
            }
        }
        return opts;
    }

    void resetConnection()
    {
        watchdog.stop();
        if (incoming) incoming->setEnabled(false);
        if (outgoing) outgoing->setEnabled(false);
        channel.close();
        pending.clear();
        early.clear();
        pendingBytes = 0;
        framePending = false;
        fresh = false;
        if (plane) {
            plane->setVisible(false);
            plane->clearFrame();
        }
        consumed = appliedRevision = 0;
    }

    void lost(const QString &reason)
    {
        if (stopping || retry.isActive() || failed) return;
        resetConnection();
        if (!health.isValid() || health.elapsed() > 20000) {
            failures = 0;
            health.start();
        }
        ++failures;
        failure = reason.left(256);
        std::fprintf(stderr, "READY_LIBRARY_PROCESS unavailable=%u reason=%s\n",
                     failures, qPrintable(failure));
        if (failures >= 3) failed = true;
        else if (wanted) retry.start(150 * failures);
        changed();
    }

    void start()
    {
        if (stopping || !wanted || channel || bootstrap || retry.isActive() || failed) return;
        ready::library::SpawnOptions config;
        try { config = options(); }
        catch (const std::exception &error) { return lost(QString::fromUtf8(error.what())); }
        auto result = std::make_shared<Launch>();
        bootstrap = QThread::create([result, config = std::move(config)] {
            try { result->connection = Channel::spawn(config, result->error); }
            catch (const std::exception &error) { result->error = error.what(); }
        });
        bootstrap->setObjectName("Ready library admission");
        // Admission owns only the detached config and connection. Dropping
        // this scene disconnects the continuation without blocking the UI.
        connect(bootstrap, &QThread::finished, bootstrap, &QObject::deleteLater);
        connect(bootstrap, &QThread::finished, this, [this, result] {
            bootstrap = nullptr;
            if (stopping) return;
            if (!result->connection) return lost(QString::fromStdString(result->error));
            channel = std::move(result->connection);
            incoming = std::make_unique<QSocketNotifier>(channel.eventFd(), QSocketNotifier::Read);
            outgoing = std::make_unique<QSocketNotifier>(channel.eventFd(), QSocketNotifier::Write);
            outgoing->setEnabled(false);
            auto activate = [this] { pump(); };
            connect(incoming.get(), &QSocketNotifier::activated, this, activate);
            connect(outgoing.get(), &QSocketNotifier::activated, this, activate);
            std::fprintf(stderr, "READY_LIBRARY_PROCESS connected width=%d height=%d rate=%u\n",
                         extent.width(), extent.height(), rate);
            replay();
        }, Qt::QueuedConnection);
        bootstrap->start();
    }

    void flush()
    {
        if (!channel) return;
        while (!pending.empty()) {
            auto result = channel.sendControl(pending.front());
            if (result == Result::wouldBlock) break;
            if (result != Result::accepted) return lost("control channel closed");
            pendingBytes -= pending.front().data.size();
            pending.pop_front();
        }
        outgoing->setEnabled(channel.wantsWrite() || !pending.empty());
    }

    void send(const QByteArray &data)
    {
        if (!channel || stopping || data.isEmpty()) return;
        if (size_t(data.size()) > ready::library::kControlPayload ||
            pending.size() >= 4096 || size_t(data.size()) > 2 * ready::library::kControlPayload - pendingBytes)
            return lost("input backlog exceeded");
        pendingBytes += size_t(data.size());
        pending.push_back({ready::library::clientCommand, data.toStdString()});
        flush();
    }

    void state(double opacity, uint64_t startNs)
    {
        if (!channel) return;
        if (!wanted) send("draw 0");
        send(backdrop ? "backdrop 1" : "backdrop 0");
        if (backdrop) send(QByteArray(menu ? "overlay 1 " : "overlay 0 ") +
            QByteArray::number(startNs) + " " + QByteArray::number(opacity, 'g', 10));
        send(osd ? "osd 1" : "osd 0");
        send("revision " + QByteArray::number(revision));
        if (wanted) {
            send("draw 1");
            // A single hint covers all replacements. If an old hint was
            // drained while suspended, retire its stale revision now.
            if (channel.frameAvailable()) {
                framePending = true;
                changed();
            }
        }
        watch();
    }

    void replayInput()
    {
        if (!controller.isEmpty()) send(controller);
        if (!maps.isEmpty()) send(maps);
        if (!keyboard.isEmpty()) send(keyboard);
        if (!keyboardFocus.isEmpty()) send(keyboardFocus);
        send(focused ? "focus 1" : "focus 0");
    }

    void replay()
    {
        send("scale " + QByteArray::number(zoom, 'g', 12));
        if (wanted) replayInput();
        if (playing) send("game 1");
        if (overMenu) {
            motion = {1, 1, uptime(), 0}; // it was open before this client
            sendMenu();
        }
        state(menu ? 1.0 : 0.0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        auto events = std::exchange(early, {});
        for (const auto &event : events) send(event);
    }

    // A client without a monitor has nothing to show, nor has one behind a game. It is not stuck.
    // Nor is one that still loads its page from a busy disk: another one would read it all again.
    void watch()
    {
        if (wanted && channel && monitor && (!playing || overMenu))
            watchdog.start(plane ? 10000 : appliedRevision ? 20000 : patience);
        else watchdog.stop();
    }

    void shown(uint64_t value)
    {
        if (value != revision) return;
        appliedRevision = value;
        watchdog.stop();
        if (std::exchange(fresh, true)) return;
        std::fprintf(stderr, "READY_LIBRARY_PROCESS first-frame revision=%llu scanout=1\n", (unsigned long long)revision);
        changed();
    }

    void pump()
    {
        if (!channel || stopping) return;
        std::vector<Message> messages;
        const bool connected = channel.pump(messages);
        for (const auto &message : messages) {
            const QByteArray line = QByteArray::fromStdString(message.data);
            if (message.kind == ready::library::clientError) return lost("client reported a rendering error");
            if (line.contains('\0') || line.contains('\n') || line.contains('\r')) return lost("bad control record");
            if (message.kind == ready::library::clientAction) {
                if (!line.startsWith("action ") || line.size() > 2055) return lost("invalid action");
                const auto action = QJsonDocument::fromJson(line.mid(7));
                if (!action.isObject()) return lost("invalid action JSON");
                notify("action " + action.toJson(QJsonDocument::Compact));
            } else if (message.kind == ready::library::clientState) {
                if (!(line.startsWith("page ") || line.startsWith("ready ")) || line.size() > 4096)
                    return lost("invalid page notification");
                const auto status = QJsonDocument::fromJson(line.mid(line.indexOf(' ') + 1));
                if (!status.isObject()) return lost("invalid page JSON");
                page(status.object()["page"].toString(), status.object()["modal"].toBool());
            } else if (message.kind == ready::library::clientShown && !plane) {
                const auto words = line.split(' ');
                if (words.size() == 2 && words[0] == "shown") shown(words[1].toULongLong());
                else if (words.size() == 4 && words[0] == "monitor") {
                    monitor = words[1].toInt() > 0;
                    watch();
                    notify(line);
                } else if (line.startsWith("display-capabilities ") && line.size() <= 8192) {
                    const auto offer = QJsonDocument::fromJson(line.mid(21));
                    if (!offer.isObject()) return lost("invalid display capabilities");
                    notify("display-capabilities " + offer.toJson(QJsonDocument::Compact));
                } else if (words.size() == 2 && (words[0] == "direct" || words[0] == "overlay-shown" || words[0] == "configured")) {
                    notify(words[0] + " " + QByteArray::number(words[1].toInt()));
                } else return lost("invalid display message");
            } else if (message.kind == ready::library::clientStats && measure) {
                static const QRegularExpression record(QStringLiteral(
                    "^READY_LIBRARY_CLIENT cadence target_millihz=[0-9]+ elapsed_ms=[0-9]+ ticks=[0-9]+ "
                    "frames=[0-9]+ mouse_events=[0-9]+ mouse_samples=[0-9]+ render_us=[0-9]+ publish_us=[0-9]+$"));
                if (line.size() > 512 || !record.match(QString::fromLatin1(line)).hasMatch())
                    return lost("invalid cadence statistics");
                std::fprintf(stderr, "%s\n", line.constData());
            } else return lost("unknown control message");
        }
        if (!connected) return lost("client exited");
        flush();
        // One wake can cover many replacements. Copy the newest one on
        // the next display draw, never once for every notification.
        if (wanted && channel && channel.frameAvailable()) framePending = true;
    }

    bool framePending = false;
    bool monitor = true;
    int patience = 60000; // for the first picture of a client on the card's monitor
public:
    ReadyLibraryProcess(ReadyLibraryPresenter *item, QSize size, uint32_t hz, double scale,
                        std::function<void(const QByteArray &)> deliver, std::function<void()> invalidate,
                        std::function<void(const QString &, bool)> announce)
        : plane(item), extent(size), rate(hz), notify(std::move(deliver)),
          changed(std::move(invalidate)), page(std::move(announce)), zoom(scale)
    {
        if (plane) plane->setVisible(false);
        watchdog.setSingleShot(true);
        retry.setSingleShot(true);
        connect(&watchdog, &QTimer::timeout, this, [this] {
            // A sleeping receiver or paused title may not have requested
            // a draw yet. A matching surface still proves client liveness.
            if (channel.frameAvailable()) framePending = true;
            consume();
            if (wanted && appliedRevision != revision) lost("no frame for current state");
        });
        connect(&retry, &QTimer::timeout, this, [this] {
            // The next owner can only claim the card when the last one has left it.
            if (!plane && Channel::children()) { retry.start(200); return; }
            try { start(); }
            catch (const std::exception &e) { lost(QString::fromUtf8(e.what())); }
        });
    }

    ~ReadyLibraryProcess() override
    {
        stopping = true;
        retry.stop();
        resetConnection();
    }

    static bool accepts(const QByteArray &line)
    {
        for (const char *word : {"mouse ", "key ", "button ", "wheel ", "focus ", "shortcut ", "controller ",
                                 "test-controller ", "controller-live ", "controller-maps ", "web-frame ",
                                 "keyboard ", "keyboard-focus ", "type "})
            if (line.startsWith(word)) return true;
        return line == "performance reload" || line == "model reload";
    }

    void configure(bool visible, bool behind, bool showMenu, bool showOSD, double opacity = 1.0,
                   uint64_t startNs = 0)
    {
        if (wanted == visible && backdrop == behind && menu == showMenu && osd == showOSD) return;
        const bool resume = !wanted && visible;
        const bool replace = backdrop != behind || wanted != visible ||
            (behind && menu && !showMenu && opacity <= 0.0);
        wanted = visible;
        backdrop = behind;
        menu = showMenu;
        osd = showOSD;
        if (replace) {
            fresh = false;
            if (plane) plane->setVisible(false);
            early.clear();
        }
        ++revision;
        if (resume && channel) replayInput();
        if (channel) state(opacity, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        else if (wanted) start();
    }

    // Ready's side of a game on the card's monitor, for a client without a plane. The
    // library keeps running behind it. "direct" and "overlay-shown" come back through
    // `notify`, after the monitor has changed.
    void setGame(bool on)
    {
        if (plane || playing == on) return;
        playing = on;
        overMenu = false;
        motion = {};
        if (!channel) return;
        send(on ? "game 1" : "game 0");
        send("revision " + QByteArray::number(++revision));
        watch();
    }

    // The transition of the Mac's own window over a game, see ReadyGameOverlayMotion.h.
    // Closing in the middle of opening starts from the opacity that is there.
    void setMenu(bool open)
    {
        if (plane || !playing || overMenu == open) return;
        overMenu = open;
        const double start = uptime() + RHG_OVERLAY_TRANSITION_LEAD_SECONDS;
        motion = {RHGOverlayTransitionValue(motion, start), open ? 1.0 : 0.0, start, RHG_OVERLAY_TRANSITION_SECONDS};
        if (!channel) return;
        sendMenu();
        if (open) send("revision " + QByteArray::number(++revision));
        watch();
    }

    // Ready's lines for the two above.
    bool session(const QByteArray &line)
    {
        if (line == "game 1" || line == "game 0") setGame(line.endsWith('1'));
        else if (line == "overlay 1" || line == "overlay 0") setMenu(line.endsWith('1'));
        else if (line == "overlay toggle") setMenu(!overMenu);
        else return false;
        return true;
    }

    // Another mode without another owner. The answer is "configured <status>", then a
    // "monitor" and "display-capabilities" when it changed. Zeros: the output's own mode.
    void setOutput(const QByteArray &connector, uint32_t width, uint32_t height, uint32_t milliHz)
    {
        send("configure " + QByteArray::number(width) + " " + QByteArray::number(height) + " " + QByteArray::number(milliHz) +
             (connector.isEmpty() ? QByteArray() : " " + connector));
    }

    void setScale(double scale)
    {
        zoom = scale;
        if (!channel) return;
        send("scale " + QByteArray::number(zoom, 'g', 12));
        send("revision " + QByteArray::number(++revision));
        watch();
    }

    void input(const QByteArray &line)
    {
        if (size_t(line.size()) > ready::library::kControlPayload) return;
        if (line.startsWith("controller-live ")) controller = line;
        else if (line.startsWith("controller-maps ")) maps = line;
        else if (line.startsWith("keyboard ")) keyboard = line;
        else if (line.startsWith("keyboard-focus ")) keyboardFocus = line;
        else if (line.startsWith("focus ")) focused = line == "focus 1";
        else if (!channel && wanted && !failed && line.size() <= 4096) {
            // Only keep events from the current launch. Discard a partial
            // sequence on overload rather than replaying half a gesture.
            if (early.size() == 128) early.clear();
            early.push_back(line);
            return;
        }
        if (wanted) send(line);
    }

    void consume()
    {
        if (!plane || !wanted || !framePending || !channel) return;
        framePending = false;
        auto lease = channel.acquireLatest();
        if (!lease) {
            if (!channel) lost("invalid shared frame");
            return;
        }
        const auto frame = lease.view();
        if (frame.revision != revision) return;
        if (frame.sequence <= consumed || frame.width != unsigned(extent.width()) ||
            frame.height != unsigned(extent.height())) return lost("inconsistent image extent");
        const bool different = plane->updateFrame({frame.pixels, frame.size, frame.width, frame.height,
                                                   frame.stride, frame.sequence});
        if (!plane->hasFrame()) return lost("invalid client surface");
        consumed = frame.sequence;
        appliedRevision = frame.revision;
        watchdog.stop();
        if (different || !fresh) changed();
        if (!fresh) {
            fresh = true;
            plane->setVisible(true);
            std::fprintf(stderr, "READY_LIBRARY_PROCESS first-frame revision=%llu sequence=%llu backdrop=%d\n",
                         revision, consumed, backdrop);
        }
    }
    bool waiting() const { return wanted && !fresh; }
    bool unavailable() const { return failed; }
};
