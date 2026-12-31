// SPDX-License-Identifier: GPL-3.0-only
// CPU-only coverage and mailbox checks. No application or window handle
// is ever given to the presenter. Use QT_QPA_PLATFORM=offscreen.
#include "../ReadyHUDAtlas.hpp"
#include "ReadyHUDMailbox.hpp"
#include <QtGui/QGuiApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <thread>

static QByteArray sample(QString title)
{
    const QJsonObject rect{{"x",8},{"y",8},{"width",150},{"height",20}};
    const QJsonObject label{{"title", title}, {"rect",rect}, {"color","#ff00e080"},
        {"fontSize",13},{"weight","semibold"},{"digits",true}};
    const QJsonObject plot{{"heights", QJsonArray{.25,.75,.5}},
                           {"positions", QJsonArray{0.,.5,1.}}, {"color","#ffa03010"}};
    const QJsonObject graph{{"rect",QJsonObject{{"x",8},{"y",32},{"width",144},{"height",40}}},
                            {"lineWidth",1.2},{"label","1 s · GAME 2,78 ms"},{"lines",QJsonArray{plot}}};
    return QJsonDocument(QJsonObject{{"schema",1},{"osd", QJsonObject{
        {"width",160},{"height",80},{"margin",14},{"left",false},{"top",true},
        {"opacity",.45},{"labels",QJsonArray{label}},{"graph",graph}}}}).toJson(QJsonDocument::Compact);
}

// Optional repeatable packet benchmark using --performance-overlay-preview
// output. Vary just the first value. The graph and label geometry stay fixed.
// Input generation, Swift layout, GPU work and scanout are outside the timer.
static int benchmark(const char *path)
{
    QFile f(QString::fromLocal8Bit(path));
    if (!f.open(QIODevice::ReadOnly)) return 1;
    auto model = QJsonDocument::fromJson(f.readAll()).object();
    model.remove("widget");
    auto osd = model["osd"].toObject();
    auto fields = osd["labels"].toArray();
    qsizetype valueIndex = 0;
    while (valueIndex < fields.size() && !fields.at(valueIndex).toObject()["digits"].toBool()) ++valueIndex;
    if (valueIndex == fields.size()) return 1;
    auto value = fields.at(valueIndex).toObject();
    std::vector<QByteArray> samples;
    for (int i = 0; i < 10; ++i) {
        value["title"] = QString::number(80 + i);
        fields[valueIndex] = value;
        osd["labels"] = fields;
        model["osd"] = osd;
        samples.push_back(QJsonDocument(model).toJson(QJsonDocument::Compact));
    }
    const auto *api = ready_hud::api();
    void *w = api->begin("/test/bench");
    if (!w) return 1;
    ReadyHUDAtlas encoder;
    ReadyHUDScene s{};
    for (const auto &sample : samples) {
        s = encoder.build(sample, 3840, 2160, 2.);
        if (!api->publish(w, &s)) { api->end(w); return 1; }
    }
    QElapsedTimer clock;
    clock.start();
    for (unsigned i = 0; i < 1000; ++i) {
        s = encoder.build(samples[i % samples.size()], 3840, 2160, 2.);
        if (!api->publish(w, &s)) { api->end(w); return 1; }
    }
    const auto ns = clock.nsecsElapsed();
    api->end(w);
    std::printf("panel=%ux%u items=%u masks=%u update_bytes=%zu bitmap_bytes=%u mean_us=%.2f\n",
                s.width, s.height, s.count, s.atlasBytes, s.count * sizeof(ReadyHUDItem),
                s.width * s.height * 4, double(ns) / 1000000.);
    return 0;
}

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (argc == 2) return benchmark(argv[1]);
    const char *key = "/test/session-one";
    const auto *api = ready_hud::api();
    const auto channel = ready_hud::channel(key);
    const auto other = ready_hud::channel("/test/session-two");
    void *w = api->begin(key);
    assert(w && !api->begin(key));
    std::shared_ptr<const ready_hud::Snapshot> received;
    uint64_t seen = 0;
    ReadyHUDAtlas encoder;
    auto first = encoder.build(sample("FPS 360"), 3840, 2160, 2.);
    assert(first.width == 320 && first.height == 160 && first.x == 3492 && first.y == 28);
    assert(ready_hud::valid(first) && first.atlasBytes > 0);
    int masks = 0, lines = 0;
    for (unsigned i = 0; i < first.count; ++i) {
        const auto &p = first.items[i];
        if (p.kind == READY_HUD_GLYPH) {
            assert(std::any_of(first.atlas + p.offset, first.atlas + p.offset + int(p.w*p.h),
                               [](uint8_t v) { return v > 100; }));
            ++masks;
        } else if (p.kind == READY_HUD_LINE) ++lines;
    }
    assert(masks >= 18 && lines == 3);
    assert(api->publish(w, &first));
    other->read(seen, received);
    assert(!received && !seen);
    channel->read(seen, received);
    assert(received && received->revision == seen);
    // A genuinely unchanged tick reuses the upload. A hidden panel
    // followed by the same data must become visible again.
    auto retained = received;
    // The structured publisher and the original JSON publisher share the
    // same physical geometry, text, glyphs, graph markers and tint.
    const auto caption = QStringLiteral("1 s · GAME 2,78 ms").toUtf8();
    const auto strings = QByteArray("FPS 360") + caption;
    const ReadyHUDLabel field{{8,8,150,20},13,0,7,0xff00e080u,1,2};
    const ReadyHUDPoint trace[] = {{0,.25},{.5,.75},{1,.5}};
    ReadyHUDModel model{};
    model.size = sizeof(model); model.top = 1;
    model.width = 160; model.height = 80; model.margin = 14; model.opacity = .45;
    model.labels = &field; model.labelCount = 1;
    model.text = reinterpret_cast<const uint8_t *>(strings.constData()); model.textBytes = strings.size();
    model.graph = {8,32,144,40}; model.lineWidth = 1.2;
    model.caption = 7; model.captionBytes = caption.size();
    model.points = trace; model.firstCount = 3; model.firstColor = 0xffa03010u;
    const auto typed = encoder.build(model, 3840, 2160, 2.);
    assert(typed.count == retained->items.size() && typed.atlasBytes == retained->alpha->size());
    assert(!std::memcmp(typed.items, retained->items.data(), typed.count * sizeof(ReadyHUDItem)));
    assert(!std::memcmp(typed.atlas, retained->alpha->data(), typed.atlasBytes));
    for (int i = 0; i < 4; ++i) {
        auto invalid = model;
        if (i == 0) invalid.caption = UINT32_MAX;
        if (i == 1) invalid.firstCount = 4097;
        if (i == 2) invalid.text = nullptr;
        if (i == 3) invalid.size--;
        try { encoder.build(invalid, 3840, 2160, 2.); assert(false); }
        catch (const std::logic_error &) {}
    }
    const auto same = encoder.build(sample("FPS 360"), 3840, 2160, 2.);
    assert(api->publish(w, &same));
    channel->read(seen, received);
    assert(received == retained);
    assert(api->publish(w, nullptr));
    channel->read(seen, received);
    assert(!received);
    assert(api->publish(w, &same));
    channel->read(seen, received);
    assert(received && received != retained);
    const auto moved = encoder.build(sample("FPS 360"), 1920, 1080, 2.);
    assert(api->publish(w, &moved));
    channel->read(seen, received);
    assert(received->scene.x == 1572);
    const auto smaller = encoder.build(sample("FPS 360"), 1920, 1080, 1.);
    assert(api->publish(w, &smaller));
    channel->read(seen, received);
    assert(received->scene.width == 160 && received->items[1].h < retained->items[1].h);
    retained = received;
    const auto second = encoder.build(sample("FPS 306"), 3840, 2160, 2.);
    assert(api->publish(w, &second));
    channel->read(seen, received);
    assert(received != retained && received->alpha == retained->alpha);
    assert(received->scene.items != retained->scene.items);
    const auto third = encoder.build(sample("GPU 71 °C"), 3840, 2160, 2.);
    assert(api->publish(w, &third));
    channel->read(seen, received);
    assert(received->alpha != retained->alpha && received->atlasRevision != retained->atlasRevision);
    auto bad = third;
    bad.atlasBytes = 0;
    assert(!api->publish(w, &bad));
    auto item = third.items[0];
    item.x = NAN;
    bad = third;
    bad.items = &item;
    bad.count = 1;
    assert(!api->publish(w, &bad));
    // A scaled panel can be much narrower than a two-series caption.
    const auto both = QByteArray("FPS 360") + QStringLiteral("1 s · GAME 123,45 · OUT 123,45 ms").toUtf8();
    auto narrow = model;
    narrow.text = reinterpret_cast<const uint8_t *>(both.constData());
    narrow.textBytes = both.size();
    narrow.captionBytes = both.size() - narrow.caption;
    ReadyHUDAtlas preview;
    for (double ratio : {.75, 1., 1.5, 2., 2.25, 3., 4.}) { // television at 200 %
        for (double width : {86., 102., 144.}) {
            narrow.graph.width = width;
            for (int tick = 0; tick < 2; ++tick) {
                const auto panel = preview.build(narrow, 1920, 1080, ratio);
                assert(ready_hud::valid(panel));
                unsigned letters = 0;
                for (uint32_t j = 0; j < panel.count; ++j) {
                    const auto &p = panel.items[j];
                    if (p.kind != READY_HUD_GLYPH || p.color != 0xe5ffffffu) continue;
                    // Core Text can pad a glyph mask with transparent columns.
                    for (int row = 0; row < int(p.h); ++row) {
                        for (int col = 0; col < int(p.w); ++col) {
                            if (!panel.atlas[p.offset + row * int(p.w) + col]) continue;
                            assert(p.x + col >= std::floor(narrow.graph.x * ratio));
                            assert(p.x + col < std::ceil((narrow.graph.x + width) * ratio));
                        }
                    }
                    ++letters;
                }
                assert(letters >= 20);
            }
        }
    }
    // Updates may be coalesced, but a reader must never see a partially
    // populated primitive list or a pointer into the producer's storage.
    std::atomic<bool> done{false};
    std::thread producer([&] {
        auto varying = third;
        for (unsigned i = 0; i < 10000; ++i) {
            varying.x = int(i % 512);
            assert(api->publish(w, &varying));
        }
        done = true;
    });
    do {
        channel->read(seen, received);
        assert(received && ready_hud::valid(received->scene));
    } while (!done);
    producer.join();
    api->end(w);
    channel->read(seen, received);
    assert(!received);
    assert(ready_hud::valid(retained->scene));
    std::puts("Qt atlas masks, graph, session isolation, immutable snapshots, validation and concurrent updates passed");
}
