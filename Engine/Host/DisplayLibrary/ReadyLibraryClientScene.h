// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QSize>
#include <QtCore/QString>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

class ReadyLibraryRenderer;
struct ReadyLibraryDisplay;

// All calls run on the Qt main thread in the library client process.
class ReadyLibraryClientScene {
public:
    struct PresentedFrame {
        QString page;
        bool modal;
        qint64 presentNs;
    };

    struct PointerCounts {
        uint64_t events = 0;
        uint64_t samples = 0;
    };

    using Action = std::function<void(const QByteArray &)>;
    using Wake = std::function<void()>;

    ReadyLibraryClientScene(std::unique_ptr<ReadyLibraryRenderer> renderer, const QString &qmlPath, const QString &modelPath,
                            const QString &performancePath, Action action, Wake wake);
    ~ReadyLibraryClientScene();

    void setViewport(QSize pixels, double scale, uint32_t milliHz);
    void setBackdrop(bool liveGame);
    void setOverlay(bool wanted, uint64_t startNs, double initialOpacity);
    // Where the renderer can compose: with a game on the monitor and no menu wanted,
    // this scene draws nothing. setOverlay() then opens and closes the menu over it.
    void setGame(bool playing);
    void setDrawing(bool enabled);
    void setOSD(bool playing);
    void setCursor(double x, double y);
    void input(const QByteArray &line);
    void requestFrame();
    bool needsTick() const;
    bool canDraw(); // false until the display has taken the former picture
    uint64_t shown();
    bool menuShown() const;  // on the monitor, over the game's picture or in place of it
    // With a game in front and no menu: one step of drawing the menu unseen, so that
    // nothing is built for the first time when it opens. Milliseconds to the next step.
    std::optional<int> rehearse();
    bool gameDirect() const; // the game's own picture is on the monitor
    // After a change of the display. A value when its size or rate is another one.
    std::optional<ReadyLibraryDisplay> displayChanged();
    int configure(const std::string &connector, const std::array<uint32_t, 3> &mode);
    std::optional<PresentedFrame> tick(uint64_t revision);
    std::string menuReport(); // how the opening went, once, when it is on the monitor
    PointerCounts takePointerCounts();

private:
    class Implementation;
    std::unique_ptr<Implementation> scene;
};
