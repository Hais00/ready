// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLibraryClientScene.h"
#include "ReadyLibraryChannel.h"
#include "ReadyLibraryRenderer.h"
#include "ReadyFrameClock.h"
#include "ReadyGameImageItem.h"
#include "ReadyInterfaceScale.h"
#include "ReadyPointerTimeline.h"
#include "ReadyWheel.h"
#include "ReadyWebSurface.h"
#include "RHGOverlayTransition.h"

#include <QtCore/QAbstractAnimation>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QKeyEvent>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlEngine>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickRenderControl>
#include <QtQuick/QQuickRenderTarget>
#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <cstdio>
#include <pthread/qos.h>
#include <time.h>
#include <utility>

namespace {

QVariantMap readUpdatedModel(const QString &path, qint64 limit, QByteArray &previous)
{
    if (path.isEmpty()) return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    auto bytes = file.read(limit + 1);
    if (bytes.size() > limit || bytes == previous) return {};
    const auto model = QJsonDocument::fromJson(bytes).object();
    if (model.value("schema").toInt() != 1) return {};
    previous = std::move(bytes);
    return model.toVariantMap();
}

} // namespace

class ReadyLibraryClientScene::Implementation {
    const std::unique_ptr<ReadyLibraryRenderer> renderer;
    QAnimationDriver animations;
    QQmlEngine engine;
    QQuickRenderControl control;
    QQuickWindow window{&control};
    std::unique_ptr<QQuickItem> root;
    QQuickItem *colorBackdrop = nullptr;
    QTimer colorClock;
    double colorPhase = 0, colorShown = 0;
    bool colorFrozen = false, drawing = true;
    std::unique_ptr<ReadyWebSurface> web;
    std::unique_ptr<ReadyWebSurface> setup, previousSetup;
    QByteArray reportedOutputs;
    bool webHDROutput = false, webPending = false;
    unsigned webNotifications = 0;
    std::unique_ptr<ReadyWebSurface> storeLogin;
    std::unique_ptr<ReadyWebSurface> browserBar;
    std::unique_ptr<QQuickItem> performanceOSD;
    // The game's live picture behind the menu: the same item, blur and dissolve as
    // where Ready itself owns the card (DisplayLibrary.cpp).
    std::unique_ptr<ReadyGameImageItem> game;
    const QString shaders;
    QTimer pendingActions;
    const QString modelPath, performancePath;
    QByteArray modelData, performanceData;
    Action action;
    Wake wake;
    ReadyPointerTimeline motion;
    ReadyWheel wheel;
    QPointF cursor;
    Qt::MouseButtons buttons = Qt::NoButton;
    QSize pixels;
    double scale = 1;
    uint32_t refreshMilliHz = 60000;
    const bool measure = qEnvironmentVariableIntValue("READY_DISPLAY_LIBRARY_FRAME_STATS") == 1;
    PointerCounts pointerCounts;
    RHGOverlayTransition overlay{};
    RHGOverlayTransition previousOverlay{};
    QString currentPage = QStringLiteral("library");
    bool modal = false;
    bool backdrop = false;
    bool playing = false; // a game has the monitor
    bool menu = false;    // and this scene composes over it
    bool pictured = false; // `game` has its picture
    QVariantMap model;
    int rehearsal = 0;     // steps done, for this session and size
    bool rehearsing = false;
    struct Opening { uint64_t asked = 0, began = 0, polished = 0, taken = 0, synced = 0, rendered = 0, done = 0; } opening;
    unsigned slowFrames = 0;
    uint64_t modelTime = 0; // since the last frame, in ns
    qint64 pipelines = 0;
    bool inputActive = false;
    bool pointerPending = false;
    bool dirty = true;

public:
    Implementation(std::unique_ptr<ReadyLibraryRenderer> graphics, const QString &qmlPath, const QString &modelFile, const QString &performanceFile,
                   Action onAction, Wake onWake)
        : renderer(std::move(graphics)), shaders(QFileInfo(qmlPath).absolutePath()), modelPath(modelFile), performancePath(performanceFile),
          action(std::move(onAction)), wake(std::move(onWake))
    {
        animations.install();
        QObject::connect(&animations, &QAnimationDriver::started, &window, [this] { notifyWake(); });
        QObject::connect(&control, &QQuickRenderControl::renderRequested, &window, [this] { requestFrame(); });
        QObject::connect(&control, &QQuickRenderControl::sceneChanged, &window, [this] { requestFrame(); });
        renderer->attach(window);
        window.setColor(Qt::black);

        root = loadItem(QFileInfo(qmlPath).absoluteFilePath());
        const auto unreadable = [this](const QByteArray &surface) {
            if (action) action("action " + QJsonDocument(QJsonObject{{"name", "web-pixels"}, {"value", QString::fromLatin1(surface)}})
                                               .toJson(QJsonDocument::Compact));
        };
        if (auto *panel = root->findChild<QQuickItem *>(QStringLiteral("readySetupSurface")))
            setup = std::make_unique<ReadyWebSurface>(panel, *renderer, unreadable, QString{}, true);
        if (auto *prior = root->findChild<QQuickItem *>(QStringLiteral("readyPreviousSetup")))
            previousSetup = std::make_unique<ReadyWebSurface>(prior, *renderer, unreadable, QString{}, true);
        if (auto *surface = root->findChild<QQuickItem *>(QStringLiteral("readyWebSurface")))
            web = std::make_unique<ReadyWebSurface>(surface, *renderer, unreadable, shaders);
        if (auto *login = root->findChild<QQuickItem *>(QStringLiteral("readyStoreLogin")))
            storeLogin = std::make_unique<ReadyWebSurface>(login, *renderer, unreadable);
        if (auto *bar = root->findChild<QQuickItem *>(QStringLiteral("readyBrowserBar")))
            browserBar = std::make_unique<ReadyWebSurface>(bar, *renderer, unreadable);
        if (!performancePath.isEmpty()) {
            performanceOSD = loadItem(QFileInfo(qmlPath).absolutePath() + "/ReadyPerformanceOSD.qml");
            performanceOSD->setZ(5);
        }
        root->forceActiveFocus();
        pendingActions.setSingleShot(true);
        if (root->metaObject()->indexOfSignal("outboundChanged()") >= 0)
            QObject::connect(root.get(), SIGNAL(outboundChanged()), &pendingActions, SLOT(start()));
        QObject::connect(&pendingActions, &QTimer::timeout, &window, [this] { publishActions(); });
        reloadModel();
        reloadPerformance();
        const bool initialized = control.initialize();
        if (!initialized || !control.rhi() || window.rendererInterface()->graphicsApi() != renderer->api()) {
            throw std::runtime_error("initialize Ready library scene (initialized=" +
                std::to_string(initialized) + ", api=" + std::to_string(window.rendererInterface()->graphicsApi()) +
                ", rhi=" + std::to_string(control.rhi() ? int(control.rhi()->backend()) : -1) + ")");
        }
        prepareColorBackdrop();
    }

    ~Implementation()
    {
        colorClock.stop();
        if (colorBackdrop) QObject::disconnect(colorBackdrop, nullptr, &window, nullptr);
        colorBackdrop = nullptr;
        pendingActions.stop();
        game.reset();
        performanceOSD.reset();
        previousSetup.reset();
        setup.reset();
        web.reset();
        browserBar.reset();
        storeLogin.reset();
        root.reset();
        window.setRenderTarget({});
        renderer->release();
        control.invalidate();
        animations.uninstall();
    }

    void setViewport(QSize size, double value, uint32_t milliHz)
    {
        if (!size.isValid() || size.isEmpty() || size.width() > 8192 || size.height() > 8192 ||
            !readyInterfaceScale(value))
            throw std::invalid_argument("invalid Ready library viewport");
        refreshMilliHz = ReadyFrameClock::rate(milliHz);
        if (size == pixels && value == scale) return;
        endRehearsal();
        rehearsal = 0;
        // The same place on a monitor whose interface has another size.
        const auto place = size == pixels ? std::optional(cursor * scale / value) : std::nullopt;
        if (size != pixels) renderer->resize(control.rhi(), size);
        pixels = size;
        scale = value;
        // Qt spreads size / scale, rounded to points, over the whole target.
        window.resize(size / scale);
        root->setSize(window.size());
        if (root->metaObject()->indexOfProperty("pixelSize") >= 0) root->setProperty("pixelSize", QSizeF(size));
        // The UI's projection is laid out in logical points. GPU output size
        // and Ready scale can both change independently of the Mac window.
        if (action && model.value("wantsViewport").toBool()) {
            const auto value = QString::number(window.width()) + ',' + QString::number(window.height());
            const QJsonObject viewport{{"name", "viewport"}, {"value", value}};
            action("action " + QJsonDocument(viewport).toJson(QJsonDocument::Compact));
        }
        if (performanceOSD) performanceOSD->setSize(window.size());
        if (game) game->setSize(window.size());
        updateColorClock();
        const auto point = place.value_or(QPointF(window.width() / 2.0, window.height() / 2.0));
        setCursor(point.x(), point.y());
    }

    void setBackdrop(bool liveGame)
    {
        if (backdrop == liveGame) return;
        backdrop = liveGame;
        if (!menu) overlay = previousOverlay = {};
        window.setColor(liveGame ? Qt::transparent : Qt::black);
        root->setProperty("liveGameBackdrop", liveGame);
        root->setProperty("gameOverlayProgress", liveGame ? 0.0 : 1.0);
        root->setVisible(!liveGame);
        requestFrame();
    }

    void setDrawing(bool on)
    {
        drawing = on;
        updateColorClock();
    }

    void setGame(bool on)
    {
        if (playing == on) return;
        playing = on;
        updateColorClock();
        rehearsal = 0;
        endRehearsal();
        if (!playing) closeMenu();
        requestFrame();
    }

    void setOverlay(bool wanted, uint64_t startNs, double initialOpacity)
    {
        if (playing && renderer->canCompose()) {
            if (!menu && !wanted) return;
            if (!std::exchange(menu, true)) {
                endRehearsal();
                opening = {clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
                overlay = previousOverlay = {};
                renderer->compose(true);
            }
        } else if (!backdrop) return;
        const auto now = uptimeSeconds();
        if (now >= overlay.began) previousOverlay = overlay;
        overlay = {initialOpacity, wanted ? 1.0 : 0.0, startNs * 1.0e-9, RHG_OVERLAY_TRANSITION_SECONDS};
        requestFrame();
    }

    void setOSD(bool playing)
    {
        if (!performanceOSD) return;
        performanceOSD->setProperty("playing", playing);
        if (playing) reloadPerformance();
        requestFrame();
    }

    void setCursor(double x, double y)
    {
        const QPointF point(std::clamp(x, 0.0, std::max(window.width() - 1.0, 0.0)),
                            std::clamp(y, 0.0, std::max(window.height() - 1.0, 0.0)));
        motion.reset(point.x(), point.y());
        pointerPending = false;
        moveCursor(point);
        requestFrame();
    }

    void requestFrame()
    {
        dirty = true;
        notifyWake();
    }

    bool animatedSetup() const
    {
        return drawing && !playing && !colorFrozen && model.contains("setup") &&
               !model.value("reduceMotion").toBool();
    }

    bool needsTick() const
    {
        return !pixels.isEmpty() && (dirty || renderer->stale() || pointerPending || animations.isRunning() || animatedSetup() ||
                          ((backdrop || menu) && uptimeSeconds() < overlay.began + overlay.duration) ||
                          (menu && (renderer->fresh() || closed())));
    }
    bool menuShown() const { return menu && renderer->composed(); }
    bool gameDirect() const { return renderer->direct(); }
    int configure(const std::string &connector, const std::array<uint32_t, 3> &mode) { return renderer->configure(connector, mode); }
    std::optional<ReadyLibraryDisplay> displayChanged()
    {
        renderer->prepare();
        const auto now = renderer->display();
        if (!now || pixels.isEmpty()) return std::nullopt;
        if (now->size == pixels && ReadyFrameClock::rate(now->milliHz) == refreshMilliHz && reportedOutputs == now->outputs)
            return std::nullopt;
        reportedOutputs = now->outputs;
        return now;
    }

    bool canDraw()
    {
        if (pixels.isEmpty()) return false;
        if (webPending && web && !playing && !menu && !backdrop && !rehearsing && currentPage == "web") {
            if (const auto next = web->pendingPicture()) return renderer->readyForWeb(next);
        }
        return renderer->ready();
    }
    uint64_t shown() { return renderer->shown(); }

    std::optional<PresentedFrame> tick(uint64_t revision)
    {
        if (animations.isRunning()) animations.advance();
        if (animatedSetup() && renderer->ready()) {
            advanceColor();
            dirty = true;
        }
        if (menu && closed()) closeMenu();
        const bool wanted = menu && !pixels.isEmpty() && renderer->ready() && behind();
        if (backdrop) {
            const auto opacity = RHGOverlayTransitionTrackValue(overlay, previousOverlay, uptimeSeconds());
            if (root->property("gameOverlayProgress").toDouble() != opacity) {
                root->setProperty("gameOverlayProgress", opacity);
                root->setVisible(opacity > 0);
                dirty = true;
            }
            if (game) game->setOverlayProgress(float(opacity), overlay.to > 0);
        }
        flushPointer();
        if (!(dirty || renderer->stale()) || !canDraw()) return std::nullopt;

        dirty = webPending = false;
        draw(wanted);
        if (measure) renderer->webStats(web && currentPage == "web" && !playing ? web->picture() : ReadyWebPicture{},
                                        std::exchange(webNotifications, 0));
        QElapsedTimer stage;
        if (measure) stage.start();
        renderer->present(revision);
        const auto presentNs = measure ? stage.nsecsElapsed() : 0;
        publishActions();
        return PresentedFrame{currentPage, modal, presentNs};
    }

    void input(const QByteArray &line);
    PointerCounts takePointerCounts() { return std::exchange(pointerCounts, {}); }

    std::optional<int> rehearse()
    {
        constexpr int steps = 4;
        if (!playing || menu || rehearsal >= steps || pixels.isEmpty() || !renderer->canCompose()) return std::nullopt;
        const auto picture = renderer->rehearse();
        if (!picture) return std::nullopt; // the next change of the display asks again
        const auto began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        // The game is starting beside this. The thread's own class is back before input is read.
        const auto quality = qos_class_self();
        (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        rehearsing = true;
        const int step = rehearsal++;
        // First every kind of element that the menu can have, then its present page. Half
        // open and open are different pipelines.
        if (step == 0) root->setProperty("libraryModel", sampler());
        if (step == 2) root->setProperty("libraryModel", model);
        attach(*picture);
        setBackdrop(true);
        const double opacity = step % 2 ? 1 : 0.5;
        root->setProperty("gameOverlayProgress", opacity);
        root->setVisible(true);
        game->setOverlayProgress(float(opacity), true);
        draw(false);
        renderer->rehearsed(step == steps - 1);
        if (step == steps - 1) endRehearsal();
        (void)pthread_set_qos_class_self_np(quality == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_USER_INITIATED : quality, 0);
        std::fprintf(stderr, "READY_LIBRARY_MENU rehearsal=%d/%d ms=%.1f\n", step + 1, steps, double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6);
        if (step == steps - 1) return std::nullopt;
        return step == 1 ? 500 : 30; // covers of the page are decoded meanwhile
    }

    std::string menuReport()
    {
        if (!opening.done || !renderer->composed()) return {};
        const auto ms = [](uint64_t from, uint64_t to) { return double(to - from) / 1e6; };
        char text[320];
        std::snprintf(text, sizeof(text), "READY_LIBRARY_MENU open_ms=%.1f before_frame=%.1f polish=%.1f take=%.1f sync=%.1f render=%.1f gpu=%.1f "
                      "picture_held_to_show=%.1f rehearsed=%d", ms(opening.asked, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)), ms(opening.asked, opening.began),
                      ms(opening.began, opening.polished), ms(opening.polished, opening.taken), ms(opening.taken, opening.synced),
                      ms(opening.synced, opening.rendered), ms(opening.rendered, opening.done), ms(opening.taken, opening.done), rehearsal);
        opening = {};
        return text;
    }

private:
    void prepareColorBackdrop()
    {
        colorBackdrop = root->findChild<QQuickItem *>(QStringLiteral("readyColorBackdrop"));
        if (!colorBackdrop) return; // Compatible with a scene that predates the background.
        QString path = shaders + "/ready-color-bends.frag.qsb";
        if (!QFileInfo(path).isReadable()) path = shaders + "/ready-color-backdrop.frag.qsb";
        if (!QFileInfo(path).isReadable()) {
            colorBackdrop = nullptr;
            return;
        }
        bool phaseValid = false;
        const double phase = qEnvironmentVariable("READY_COLOR_BACKDROP_PHASE").toDouble(&phaseValid);
        phaseValid = phaseValid && std::isfinite(phase);
        colorFrozen = phaseValid || qEnvironmentVariable("READY_COLOR_BACKDROP_MOTION") == QStringLiteral("0");
        colorBackdrop->setProperty("phase", phaseValid ? std::max(0.0, phase) : 0.0);
        root->setProperty("backdropShader", QUrl::fromLocalFile(path));
        root->setProperty("backdropAvailable", true);
        colorClock.setTimerType(Qt::PreciseTimer);
        colorClock.setInterval(42);
        QObject::connect(&colorClock, &QTimer::timeout, &window, [this] {
            if (!renderer->ready()) return;
            advanceColor();
            requestFrame();
        });
        QObject::connect(colorBackdrop, &QQuickItem::visibleChanged, &window, [this] { updateColorClock(); });
        updateColorClock();
    }

    void advanceColor()
    {
        const double now = uptimeSeconds();
        colorPhase += std::clamp(now - colorShown, 0.0, 0.06);
        colorShown = now;
        if (colorBackdrop) colorBackdrop->setProperty("phase", colorPhase);
    }

    void updateColorClock()
    {
        if (drawing && colorBackdrop && !animatedSetup() && !colorFrozen && !playing && !model.value("reduceMotion").toBool() &&
            !pixels.isEmpty() && colorBackdrop->isVisible()) {
            if (!colorClock.isActive()) colorClock.start();
        } else {
            colorClock.stop();
        }
    }

    // One frame into the renderer's next image, up to the end of the GPU's work.
    void draw(bool take)
    {
        Opening time{opening.asked, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
        const auto mark = [](uint64_t &at) { at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); };
        auto target = QQuickRenderTarget::fromRhiRenderTarget(renderer->begin());
        target.setDevicePixelRatio(scale);
        window.setRenderTarget(target);
        // A monitor can change dynamic range without changing size or
        // publishing another page texture.
        if (web && webHDROutput != renderer->hdrOutput()) {
            webHDROutput = renderer->hdrOutput();
            web->update();
        }
        control.polishItems();
        control.beginFrame();
        auto *commands = control.commandBuffer();
        if (!commands) throw std::runtime_error("begin Ready library frame");
        mark(time.polished);
        // Only now: the game draws with one image less from here on.
        if (take) {
            if (const auto picture = renderer->take()) attach(*picture);
            else detach();
        }
        mark(time.taken);
        control.sync();
        renderer->samplePages(*commands);
        if (pictured) {
            renderer->sample(*commands);
            game->recordOverlayBlur(commands);
        }
        mark(time.synced);
        control.render();
        renderer->record(control.rhi(), *commands);
        mark(time.rendered);
        control.endFrame();
        mark(time.done);
        if (control.rhi()->isDeviceLost()) throw std::runtime_error("Ready library graphics device lost");
        const auto spent = std::exchange(modelTime, 0);
        if (menu && opening.asked && !opening.done) opening = time;
        else if (time.done - time.began + spent > 50000000 && slowFrames++ < 50)
            std::fprintf(stderr, "%s slow frame ms=%.1f model=%.1f sync=%.1f render=%.1f gpu=%.1f pipelines=%lld page=%s\n", menu ? "READY_LIBRARY_MENU" : "READY_LIBRARY",
                         double(time.done - time.began) / 1e6, double(spent) / 1e6, double(time.synced - time.taken) / 1e6, double(time.rendered - time.synced) / 1e6,
                         double(time.done - time.rendered) / 1e6, (long long)(control.rhi()->statistics().totalPipelineCreationTime - pipelines), qPrintable(currentPage));
        pipelines = control.rhi()->statistics().totalPipelineCreationTime;
    }

    // A page with every element of ReadyProjectedPage, and the letters at its sizes.
    QVariantMap sampler() const
    {
        QVariantList elements;
        const auto add = [&](const char *role, const QString &title, int width, int height, QVariantMap more = {}) {
            const int index = int(elements.size());
            QVariantMap node{{"id", index + 1}, {"role", QString::fromLatin1(role)}, {"title", title}, {"x", 20 + 400 * (index % 2)}, {"y", 16 + 24 * index},
                {"width", width}, {"height", height}, {"enabled", true}, {"fontSize", 14}, {"value", 1}, {"minimum", 0}, {"maximum", 2}, {"color", "#ffffff"},
                {"fill", "#323232"}, {"stroke", "#3c4a42"}, {"alignment", "left"}, {"borderWidth", 1}, {"text", title}};
            for (auto i = more.cbegin(); i != more.cend(); ++i) node[i.key()] = i.value();
            elements.append(node);
        };
        const QString letters = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz 0123456789 àèéìòù .,:;!?%°/()’“”·+-");
        for (const int points : {11, 12, 13, 14, 16, 20, 24})
            for (const bool bold : {false, true})
                add("text", letters, 780, 30, {{"fontSize", points}, {"bold", bold}, {"fill", "transparent"}, {"wraps", true}});
        const QVariantList options{QVariantMap{{"title", "Uno"}, {"enabled", true}}, QVariantMap{{"title", "Due"}, {"enabled", true}}};
        const QVariantList rows{QVariantMap{{"kind", "header"}, {"title", "Oggi"}}, QVariantMap{{"kind", "file"}, {"title", "File"}, {"detail", "1 KB"}, {"badge", "1"}}};
        for (const char *role : {"button", "toggle", "checkbox", "slider", "progress", "input", "card"}) add(role, QStringLiteral("Prova"), 160, 30);
        add("toggle", {}, 44, 24, {{"fill", "#00000000"}});
        for (const char *role : {"menu", "segments"}) add(role, QStringLiteral("Prova"), 200, 30, {{"options", options}});
        add("list", {}, 300, 90, {{"rows", rows}});
        auto page = model;
        page["page"] = QStringLiteral("session");
        page.remove("modalPage");
        page["nativePage"] = QVariantMap{{"width", 820}, {"height", 820}, {"background", "#191919"}, {"version", "rehearsal"}, {"elements", elements}};
        return page;
    }

    void endRehearsal()
    {
        if (!std::exchange(rehearsing, false)) return;
        if (rehearsal <= 2) root->setProperty("libraryModel", model);
        detach();
        setBackdrop(false);
        dirty = true; // what the library shows after the game is another picture
    }

    bool closed() const { return overlay.to == 0 && uptimeSeconds() >= overlay.began + overlay.duration; }

    void closeMenu()
    {
        if (!std::exchange(menu, false)) return;
        const auto began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const double late = closed() ? (uptimeSeconds() - overlay.began - overlay.duration) * 1000 : -1; // -1: the game has gone
        renderer->compose(false);
        std::fprintf(stderr, "READY_LIBRARY_MENU closed after_fade_ms=%.1f request_ms=%.1f\n", late, double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6);
        opening = {};
        detach();
        setBackdrop(false);
        overlay = previousOverlay = {};
        dirty = false; // it is the game's monitor again. If not, the renderer is stale
    }

    // Whether the frame about to be drawn takes the game's newest picture, once per frame of
    // this scene. Without one, because the game has gone or its images could not be had, the
    // menu is the library as usual.
    bool behind()
    {
        if (!renderer->fresh() && pictured) return false;
        const bool available = renderer->available();
        if (available) {
            if (!game) place();
            dirty = true;
        } else detach();
        setBackdrop(available);
        return available;
    }

    void place()
    {
        game = std::make_unique<ReadyGameImageItem>(shaders);
        game->setParentItem(window.contentItem());
        game->setZ(-1);
        game->setSize(window.size()); // Qt maps this to the whole target: pixel for pixel
    }

    void attach(const ReadyLibraryPicture &picture)
    {
        if (!game) place();
        // The item passes it on to QRhi, which knows what kind of object it is.
        game->setFrameImage(VkImage(picture.native), VkImageLayout(picture.layout), VK_FORMAT_B8G8R8A8_UNORM, picture.size);
        pictured = true;
    }

    void detach()
    {
        if (!std::exchange(pictured, false)) return;
        game->setFrameImage(VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_FORMAT_UNDEFINED, {}); // its blur stays ready
        dirty = true;
    }

    static double uptimeSeconds() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1.0e-9; }

    std::unique_ptr<QQuickItem> loadItem(const QString &path)
    {
        // The scenes' texts follow Ready's language (ReadyStrings.js), set before the first scene loads.
        if (!engine.globalObject().hasProperty("readyLanguage"))
            engine.globalObject().setProperty("readyLanguage", QString::fromUtf8(qgetenv("READY_LANGUAGE")));
        QQmlComponent component(&engine, QUrl::fromLocalFile(path));
        std::unique_ptr<QObject> content(component.create());
        auto *item = qobject_cast<QQuickItem *>(content.get());
        if (!item) throw std::runtime_error("load Ready library scene: " + component.errorString().toStdString());
        item->setParentItem(window.contentItem());
        content.release();
        return std::unique_ptr<QQuickItem>(item);
    }

    void notifyWake() { if (wake) wake(); }

    void flushPointer(bool exact = false)
    {
        if (!pointerPending) return;
        const auto point = motion.sample(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), refreshMilliHz,
                                         exact || buttons != Qt::NoButton);
        pointerPending = motion.pending();
        if (moveCursor(QPointF(point.x, point.y)) && measure) ++pointerCounts.samples;
    }

    bool moveCursor(QPointF point)
    {
        if (cursor == point) return false;
        cursor = point;
        root->setProperty("pointerX", cursor.x());
        root->setProperty("pointerY", cursor.y());
        if (inputActive) mouse(QEvent::MouseMove, Qt::NoButton, buttons);
        requestFrame();
        return true;
    }

    void reloadModel()
    {
        const auto began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto updated = readUpdatedModel(modelPath, 16 * 1024 * 1024, modelData);
        if (updated.isEmpty()) return;
        model = std::move(updated);
        currentPage = model.value("page", QStringLiteral("library")).toString();
        // Home names the page it replaces until its transition is over. The
        // launcher may already have unlinked the surface: keep the mapping.
        const auto page = currentPage == "web" || currentPage == "library" ? model.value("web").toMap() : QVariantMap{};
        const auto panel = model.value("setup").toMap();
        if (previousSetup) previousSetup->setSource(panel.value("prior").toMap());
        if (setup) setup->setSource(panel);
        if (web) web->setSource(page);
        if (browserBar) browserBar->setSource(page.value("bar").toMap());
        if (storeLogin) storeLogin->setSource(model.value("storeLogin").toMap());
        modal = model.value("modalPage").typeId() == QMetaType::QVariantMap;
        if (!rehearsing || rehearsal > 2) root->setProperty("libraryModel", model); // or when that is over
        modelTime += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began;
        updateColorClock();
        requestFrame();
    }

    void reloadPerformance()
    {
        const auto model = readUpdatedModel(performancePath, 256 * 1024, performanceData);
        if (model.isEmpty()) return;
        if (performanceOSD) performanceOSD->setProperty("performance", model);
        if (root->property("livePerformance").isValid()) root->setProperty("livePerformance", model);
        requestFrame();
    }

    void updateState(const char *property, const QByteArray &json)
    {
        if (size_t(json.size()) > ready::library::kControlPayload || !root->property(property).isValid()) return;
        const auto state = QJsonDocument::fromJson(json);
        if (!state.isObject()) return;
        root->setProperty(property, state.object().toVariantMap());
        requestFrame();
    }

    void publishActions()
    {
        if (!action || root->metaObject()->indexOfMethod("takeActions()") < 0) return;
        QVariant pending;
        if (!QMetaObject::invokeMethod(root.get(), "takeActions", Qt::DirectConnection,
                                       Q_RETURN_ARG(QVariant, pending))) return;
        const auto text = pending.toString().toUtf8();
        if (text.isEmpty() || text.size() > 32768) return;
        for (const auto &value : QJsonDocument::fromJson(text).array()) {
            if (!value.isObject()) continue;
            const auto json = QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact);
            if (!json.isEmpty() && json.size() <= 2048) action("action " + json);
        }
    }

    static int keyboard(int mac);
    static int navigation(const QByteArray &word);

    void mouse(QEvent::Type type, Qt::MouseButton button, Qt::MouseButtons state)
    {
        buttons = state;
        QMouseEvent event(type, cursor, cursor, cursor, button, state, Qt::NoModifier);
        QCoreApplication::sendEvent(&window, &event);
    }

    void sendKey(int key, bool pressed, const char *name, const QString &text = {},
                 Qt::KeyboardModifiers modifiers = Qt::NoModifier)
    {
        root->setProperty("inputKind", QString::fromUtf8(name));
        QKeyEvent event(pressed ? QEvent::KeyPress : QEvent::KeyRelease, key, modifiers, text);
        QCoreApplication::sendEvent(&window, &event);
    }
};

void ReadyLibraryClientScene::Implementation::input(const QByteArray &line)
{
    if (line.startsWith("web-frame ")) {
        const auto surface = line.mid(10);
        if (setup && setup->refresh(surface)) { requestFrame(); return; }
        if (storeLogin && storeLogin->refresh(surface)) { requestFrame(); return; }
        if (web && web->refresh(surface)) {
            webPending = true;
            if (measure) ++webNotifications;
            requestFrame();
        } else if (browserBar && browserBar->refresh(surface)) requestFrame();
        return;
    }
    if (line.startsWith("controller-live ")) return updateState("liveController", line.mid(16));
    if (line.startsWith("controller-maps ")) return updateState("liveControllerMaps", line.mid(16));
    if (line.startsWith("keyboard ")) return updateState("keyboardPicture", line.mid(9));
    if (line.startsWith("keyboard-focus ")) return updateState("keyboardSelection", line.mid(15));
    const auto parts = line.simplified().split(' ');
    if (parts.size() < 2) return;
    const auto &kind = parts[0];
    if (kind == "mouse" && (parts.size() == 3 || parts.size() == 4)) {
        if (!inputActive) return;
        bool validX = false, validY = false;
        const double dx = parts[1].toDouble(&validX), dy = parts[2].toDouble(&validY);
        if (!validX || !validY || !std::isfinite(dx) || !std::isfinite(dy)) return;
        const int64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const double timestamp = parts.size() == 4 ? parts[3].toDouble() * 1.0e9 : 0;
        const auto time = timestamp > 0 && timestamp <= double(now) && now - timestamp < 100000000
            ? int64_t(timestamp) : now;
        if (measure) ++pointerCounts.events;
        motion.move(dx, dy, window.width() - 1.0, window.height() - 1.0, time);
        pointerPending = true;
        notifyWake();
        return;
    }
    if (kind != "performance" && kind != "model") flushPointer(true);
    if (kind == "model" && parts[1] == "reload") {
        reloadModel();
        return;
    }
    if (kind == "performance" && parts[1] == "reload") {
        reloadPerformance();
        return;
    }
    if (kind == "focus") {
        inputActive = parts[1] == "1";
        if (!inputActive) wheel.reset();
        root->setProperty("inputActive", inputActive);
        if (!inputActive && buttons) {
            if (auto *grabber = window.mouseGrabberItem()) grabber->ungrabMouse();
            buttons = Qt::NoButton;
        }
        requestFrame();
        return;
    }
    if (!inputActive) return;
    if (kind == "button") {
        const auto button = parts[1] == "right" ? Qt::RightButton
            : parts[1] == "middle" ? Qt::MiddleButton : Qt::LeftButton;
        const bool down = (parts.size() > 2 ? parts[2] : parts[1]) == "1";
        const auto state = down ? buttons | button : buttons & ~Qt::MouseButtons(button);
        const bool doubleClick = down && parts.size() > 3 && parts[3] == "2";
        if (down) root->setProperty("inputKind", QStringLiteral("Mouse"));
        mouse(doubleClick ? QEvent::MouseButtonDblClick
                          : down ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease, button, state);
    } else if (kind == "wheel") {
        wheel.deliver(window, cursor, buttons, parts);
    } else if (kind == "shortcut" && parts[1] == "search") {
        if (root->metaObject()->indexOfProperty("searchOpen") >= 0)
            root->setProperty("searchOpen", true);
    } else if (kind == "shortcut" && parts[1] == "profiles") {
        const QVariant name = QStringLiteral("profiles");
        const QVariant value = QString();
        if (root->metaObject()->indexOfMethod("action(QVariant,QVariant)") >= 0)
            QMetaObject::invokeMethod(root.get(), "action", Q_ARG(QVariant, name), Q_ARG(QVariant, value));
    } else if (kind == "key" && parts.size() >= 3) {
        int key = keyboard(parts[1].toInt());
        QString text = parts.size() >= 4 ? QString::fromUtf8(QByteArray::fromBase64(parts[3])) : QString();
        const unsigned flags = parts.size() > 4 ? parts[4].toUInt() : 0;
        Qt::KeyboardModifiers modifiers;
        if (flags & 1) modifiers |= Qt::ShiftModifier;
        if (flags & 2) modifiers |= Qt::AltModifier;
        if (flags & 4) modifiers |= Qt::MetaModifier;
        if (flags & 8) {
            if (text.size() != 1 || text.front() < QLatin1Char('a') || text.front() > QLatin1Char('z')) return;
            key = text.front().toUpper().unicode();
            text.clear();
            modifiers |= Qt::ControlModifier;
        }
        if (!key && text.isEmpty()) return;
        sendKey(key ? key : Qt::Key_unknown, parts[2] == "1", "Tastiera", text, modifiers);
    } else if (kind == "type" && parts.size() == 3) {
        // The on-screen keyboard: the controller stays the kind of input.
        const int key = keyboard(parts[1].toInt());
        const QString text = parts[2] == "-" ? QString() : QString::fromUtf8(QByteArray::fromBase64(parts[2]));
        if (!key && text.isEmpty()) return;
        sendKey(key ? key : Qt::Key_unknown, true, "Controller", text);
        sendKey(key ? key : Qt::Key_unknown, false, "Controller", text);
    } else if (kind == "controller" || kind == "test-controller") {
        const int key = navigation(parts[1]);
        if (key) {
            sendKey(key, true, "Controller");
            sendKey(key, false, "Controller");
        }
    } else {
        return;
    }
    requestFrame();
    publishActions();
}

int ReadyLibraryClientScene::Implementation::keyboard(int mac)
{
    switch (mac) {
    case 36: return Qt::Key_Return;
    case 48: return Qt::Key_Tab;
    case 49: return Qt::Key_Space;
    case 51: return Qt::Key_Backspace;
    case 53: return Qt::Key_Escape;
    case 76: return Qt::Key_Enter;
    case 115: return Qt::Key_Home;
    case 116: return Qt::Key_PageUp;
    case 117: return Qt::Key_Delete;
    case 119: return Qt::Key_End;
    case 121: return Qt::Key_PageDown;
    case 123: return Qt::Key_Left;
    case 124: return Qt::Key_Right;
    case 125: return Qt::Key_Down;
    case 126: return Qt::Key_Up;
    default: return 0;
    }
}

int ReadyLibraryClientScene::Implementation::navigation(const QByteArray &word)
{
    if (word == "left") return Qt::Key_Left;
    if (word == "right") return Qt::Key_Right;
    if (word == "up") return Qt::Key_Up;
    if (word == "down") return Qt::Key_Down;
    if (word == "activate") return Qt::Key_Return;
    if (word == "cancel") return Qt::Key_Escape;
    if (word == "tab-previous") return Qt::Key_PageUp;
    if (word == "tab-next") return Qt::Key_PageDown;
    if (word == "alphabet") return Qt::Key_F35; // no keyboard has it
    return 0;
}

ReadyLibraryClientScene::ReadyLibraryClientScene(std::unique_ptr<ReadyLibraryRenderer> renderer, const QString &qmlPath, const QString &modelPath,
                                                const QString &performancePath, Action action, Wake wake)
{
    QQuickWindow::setSceneGraphBackend("rhi");
    QQuickWindow::setGraphicsApi(renderer->api());
    scene = std::make_unique<Implementation>(std::move(renderer), qmlPath, modelPath, performancePath, std::move(action), std::move(wake));
}

ReadyLibraryClientScene::~ReadyLibraryClientScene() = default;

void ReadyLibraryClientScene::setViewport(QSize pixels, double scale, uint32_t milliHz)
{
    scene->setViewport(pixels, scale, milliHz);
}

void ReadyLibraryClientScene::setBackdrop(bool liveGame) { scene->setBackdrop(liveGame); }
void ReadyLibraryClientScene::setOverlay(bool wanted, uint64_t startNs, double initialOpacity)
{
    scene->setOverlay(wanted, startNs, initialOpacity);
}
void ReadyLibraryClientScene::setGame(bool playing) { scene->setGame(playing); }
void ReadyLibraryClientScene::setDrawing(bool enabled) { scene->setDrawing(enabled); }
void ReadyLibraryClientScene::setOSD(bool playing) { scene->setOSD(playing); }
void ReadyLibraryClientScene::setCursor(double x, double y) { scene->setCursor(x, y); }
void ReadyLibraryClientScene::input(const QByteArray &line) { scene->input(line); }
void ReadyLibraryClientScene::requestFrame() { scene->requestFrame(); }
bool ReadyLibraryClientScene::needsTick() const { return scene->needsTick(); }
bool ReadyLibraryClientScene::canDraw() { return scene->canDraw(); }
uint64_t ReadyLibraryClientScene::shown() { return scene->shown(); }
bool ReadyLibraryClientScene::menuShown() const { return scene->menuShown(); }
std::optional<int> ReadyLibraryClientScene::rehearse() { return scene->rehearse(); }
std::string ReadyLibraryClientScene::menuReport() { return scene->menuReport(); }
bool ReadyLibraryClientScene::gameDirect() const { return scene->gameDirect(); }
std::optional<ReadyLibraryDisplay> ReadyLibraryClientScene::displayChanged() { return scene->displayChanged(); }
int ReadyLibraryClientScene::configure(const std::string &connector, const std::array<uint32_t, 3> &mode)
{
    return scene->configure(connector, mode);
}
std::optional<ReadyLibraryClientScene::PresentedFrame> ReadyLibraryClientScene::tick(uint64_t revision)
{
    return scene->tick(revision);
}
ReadyLibraryClientScene::PointerCounts ReadyLibraryClientScene::takePointerCounts()
{
    return scene->takePointerCounts();
}
