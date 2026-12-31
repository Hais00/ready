// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QSize>
#include <QtQuick/QQuickRenderTarget>
#include <QtQuick/QQuickWindow>
#include <rhi/qrhi.h>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

struct ReadyLibraryDisplay {
    QSize size;
    uint32_t milliHz;
    QByteArray outputs; // JSON for Ready's settings, empty when unknown
};

// The newest top-down picture for the scene. The games use BGRA8.
// An external page may use AB30. Native and layout feed createFrom().
struct ReadyLibraryPicture {
    quint64 native;
    int layout;
    QSize size;
    bool hdr = false; // AB30, BT.2020 PQ
    bool wideSDR = false; // AB3S, BT.2020 primaries with sRGB transfer
    uint64_t pageSerial = 0; // the actual take(), which may be ahead of the notification
};

struct ReadyWebPicture {
    uint64_t stream = 0, serial = 0;
    explicit operator bool() const { return stream && serial; }
    bool differs(ReadyWebPicture other) const { return stream != other.stream || serial != other.serial; }
    bool follows(ReadyWebPicture previous) const
    {
        return previous && previous.stream == stream && serial > previous.serial;
    }
};

// One additional submission for the current completed flip, only when
// the single queued image is the library's last submission. If the owner
// supersedes it, serial cannot advance again until the next real flip.
inline bool readyWebCanLead(uint32_t queued, uint64_t flipped, uint64_t submitted)
{
    return flipped && submitted > flipped && submitted - flipped == 1 && queued && !(queued & (queued - 1));
}

// The page serial and monitor serial count different things. Count a
// picture only on an observed flip, never infer it from a later serial.
struct ReadyWebFrameStats {
    struct Window {
        unsigned notifications = 0, submitted = 0, sampled = 0, prerendered = 0;
        unsigned flips = 0, distinct = 0, unobserved = 0;
        uint64_t firstFlip = 0, lastFlip = 0;
    } counts;
    ReadyWebPicture sampled{}, displayed{};

    void submit(ReadyWebPicture page, unsigned notifications, bool early)
    {
        counts.notifications += notifications;
        if (!page) return;
        ++counts.submitted;
        if (page.differs(sampled)) ++counts.sampled;
        if (early) ++counts.prerendered;
        sampled = page;
    }
    void observe(ReadyWebPicture page, uint64_t when)
    {
        if (!page) return;
        if (!when) { ++counts.unobserved; return; }
        if (!counts.flips++) counts.firstFlip = when;
        counts.lastFlip = when;
        if (page.differs(displayed)) ++counts.distinct;
        displayed = page;
    }
};

// Where the library's scene is drawn. Everything that decides a pixel is above
// this interface: QML, fonts, shaders, scale, color and the target's format.
// All calls run on the Qt main thread, after QQuickRenderControl::initialize()
// unless noted.
class ReadyLibraryRenderer {
public:
    virtual ~ReadyLibraryRenderer() = default;

    virtual QSGRendererInterface::GraphicsApi api() const = 0;
    // Of a renderer with a display of its own. Nothing while that is missing.
    virtual std::optional<ReadyLibraryDisplay> display() { return std::nullopt; }
    virtual void attach(QQuickWindow &) = 0; // before initialize()
    virtual void resize(QRhi *, QSize) = 0;
    // False while a new picture could not reach the display any sooner.
    virtual bool ready() { return true; }
    virtual bool readyForWeb(ReadyWebPicture) { return ready(); }
    virtual void webStats(ReadyWebPicture, unsigned) {}
    virtual bool hdrOutput() const { return false; }
    // The display has no picture of this scene and needs one.
    virtual bool stale() const { return false; }
    virtual QRhiTextureRenderTarget *begin() = 0;
    virtual void record(QRhi *, QRhiCommandBuffer &) = 0; // the frame's last commands
    virtual void present(uint64_t revision) = 0;          // the GPU has finished it
    // The last revision that reached the monitor. Zero when somebody else shows the frames.
    virtual uint64_t shown() { return 0; }

    // The menu over a game, of a renderer that can read the game's pictures. After
    // compose(true) the next picture of this scene takes the display from the game.
    // compose(false) gives it back with the game's own newest picture.
    virtual bool canCompose() const { return false; }
    virtual void compose(bool) {}
    // What was taken before is the game's again. The GPU has finished every frame.
    // From here to the next take() the game has one image less: ask as late as possible.
    virtual std::optional<ReadyLibraryPicture> take() { return std::nullopt; }
    virtual bool available() const { return false; } // take() will very likely have one
    // A picture of nobody, of the same kind, to draw the menu once where no one sees it.
    // begin() and record() then work on a spare image and rehearsed() replaces present().
    // Nothing while that would be in the way.
    virtual std::optional<ReadyLibraryPicture> rehearse() { return std::nullopt; }
    virtual void rehearsed(bool last) { (void)last; }
    virtual bool fresh() const { return false; }    // the game has shown a newer one
    virtual void sample(QRhiCommandBuffer &) {}     // the frame's first commands, when the scene uses the picture
    virtual bool composed() const { return false; } // a picture since compose(true) has reached the monitor
    virtual bool direct() const { return false; }   // the game's own picture is on the monitor
    virtual void prepare() {}                       // after any change of the display, before it matters
    // A web page that another program of this card has drawn, by its stream (ReadyPagePort.h).
    // 0: `picture` is the newest, and good until the next call or leavePage(). What an
    // earlier call gave for the same image is the same. -11: none yet, -116: the stream has
    // ended. What was given before stays good then. Anything else: this renderer cannot
    // read the stream. The GPU has finished every frame.
    virtual int page(uint64_t stream, ReadyLibraryPicture &picture) { (void)stream, (void)picture; return -95; }
    virtual void leavePage(uint64_t) {}         // no texture of its pictures is left
    virtual void samplePages(QRhiCommandBuffer &) {} // among the frame's first commands, always
    // Another output or mode. 0, or a negative Linux error when nothing changed.
    virtual int configure(const std::string &, const std::array<uint32_t, 3> &) { return -95; }
    virtual void release() = 0; // before the render control is invalidated
};

// A color image and Qt Quick depth buffer. The HDR monitor lease uses
// extended sRGB in RGBA16F before the final BT.2020 PQ conversion.
struct ReadyLibraryTarget {
    std::unique_ptr<QRhiTexture> color;
    std::unique_ptr<QRhiRenderBuffer> depth;
    std::unique_ptr<QRhiRenderPassDescriptor> pass;
    std::unique_ptr<QRhiTextureRenderTarget> target;

    ReadyLibraryTarget(QRhi *rhi, QSize size, bool readable, quint64 native = 0, bool hdr = false)
        : color(rhi->newTexture(hdr ? QRhiTexture::RGBA16F : QRhiTexture::BGRA8, size, 1, readable ?
                                QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource : QRhiTexture::RenderTarget)),
          depth(rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, size))
    {
        if (!(native ? color->createFrom({native, 0}) : color->create()) || !depth->create())
            throw std::runtime_error("create Ready library render buffers");
        target.reset(rhi->newTextureRenderTarget(
            QRhiTextureRenderTargetDescription(QRhiColorAttachment(color.get()), depth.get())));
        pass.reset(target->newCompatibleRenderPassDescriptor());
        target->setRenderPassDescriptor(pass.get());
        if (!target->create()) throw std::runtime_error("create Ready library render target");
    }
};

// Offscreen on the Mac's own GPU. Each finished frame is handed out as tightly
// packed, top-down, premultiplied BGRA8.
using ReadyLibraryPixelsReady = std::function<void(const QByteArray &, QSize, uint64_t revision)>;
// READY_LIBRARY_TEST_GAME, test only, names a file with a game's picture to compose over.
std::unique_ptr<ReadyLibraryRenderer> readyAppleRenderer(ReadyLibraryPixelsReady);

// On the external card, with this process's own ICD and VkDevice, straight into
// the images that its monitor scans out. `wake` runs on the Qt main thread after
// a flip, a loss or a return of the monitor.
std::unique_ptr<ReadyLibraryRenderer> readyScanoutRenderer(const std::string &loader, const std::string &backend,
                                                           std::function<void()> wake);
