// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyHUDScene.h"
#include "ReadyHUDModel.h"
#include "ReadyInterfaceScale.h"
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QGlyphRun>
#include <QtGui/QImage>
#include <QtGui/QRawFont>
#include <QtGui/QTextLayout>
#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>
#include <stdexcept>
#include <vector>

// The producer owns no Vulkan resources or QML objects. Only immutable
// coverage and quads reach the presenter. QRawFont and glyph runs always
// stay on the thread that generated them, including when GCD changes threads.
class ReadyHUDAtlas {
    struct Glyph {
        int left, top, width, height;
        uint32_t offset;
    };
    using Key = std::tuple<QString, QString, int, int, quint32>;
    std::map<Key, Glyph> glyphs;
    std::vector<uint8_t> alpha;
    std::vector<ReadyHUDItem> items;
    // Keep at most one shaped run per label position. The key includes
    // geometry and style, and the cache never holds thread-local font objects.
    struct Label {
        QString title;
        QRectF rect;
        int pixels = 0;
        QFont::Weight weight = QFont::Normal;
        bool digits = false, right = false;
        uint32_t color = 0;
        std::vector<ReadyHUDItem> quads;
    };
    std::vector<Label> shaped;
    size_t cursor = 0;

    const Glyph &glyph(const QRawFont &font, const Key &key) {
        const auto found = glyphs.find(key);
        if (found != glyphs.end()) return found->second;
        const auto id = std::get<4>(key);
        const auto bounds = font.boundingRect(id);
        auto mask = font.alphaMapForGlyph(id, QRawFont::PixelAntialiasing);
        if (!mask.isNull() && mask.format() != QImage::Format_Alpha8)
            mask = mask.convertToFormat(QImage::Format_Alpha8);
        // Some font backends return a non-empty, entirely transparent
        // image for a space. Preserve its advance without drawing a quad.
        bool visible = false;
        for (int row = 0; row < mask.height() && !visible; ++row) {
            const auto *pixels = mask.constScanLine(row);
            visible = std::any_of(pixels, pixels + mask.width(), [](uint8_t v){ return v != 0; });
        }
        if (!visible) return glyphs.emplace(key, Glyph{}).first->second;
        const Glyph g{int(std::floor(bounds.left())), int(std::floor(bounds.top())),
                      mask.width(), mask.height(), uint32_t(alpha.size())};
        const auto size = size_t(g.width) * g.height;
        if (alpha.size() + size > READY_HUD_ATLAS_LIMIT || glyphs.size() >= 8192)
            throw std::length_error("HUD glyph capacity");
        for (int row = 0; row < g.height; ++row) {
            const auto *pixels = mask.constScanLine(row);
            alpha.insert(alpha.end(), pixels, pixels + g.width);
        }
        // Keep the append-only prefix word aligned across publications.
        alpha.resize((alpha.size() + 3) & ~size_t(3), 0);
        return glyphs.emplace(key, g).first->second;
    }

    void text(const QString &title, const QRectF &rect, int pixels, QFont::Weight weight,
              bool digits, uint32_t color, bool alignRight = false) {
        if (title.isEmpty()) return;
        if (pixels < 1 || pixels > 160 || title.size() > 512) throw std::length_error("HUD label");
        if (cursor == shaped.size()) shaped.emplace_back();
        auto &slot = shaped[cursor++];
        if (slot.pixels == pixels && slot.weight == weight && slot.digits == digits &&
            slot.color == color && slot.right == alignRight && slot.rect == rect && slot.title == title) {
            items.insert(items.end(), slot.quads.begin(), slot.quads.end());
            return;
        }
        const auto start = items.size();
        QFont font;
        font.setPixelSize(pixels);
        font.setWeight(weight);
        if (digits) font.setFeature("tnum", 1);
        QTextLayout layout(title, font);
        QTextLine line;
        for (;;) {
            layout.beginLayout();
            line = layout.createLine();
            if (line.isValid()) line.setLineWidth(32768);
            layout.endLayout();
            if (!line.isValid()) return;
            // Only the graph caption is right-aligned. Keep the requested
            // size in the cache key so unchanged compact panels stay cheap.
            if (!alignRight || line.naturalTextWidth() <= rect.width() - 2) break;
            if (font.pixelSize() <= 1 || rect.width() <= 2) return;
            const auto fit = int(std::floor(font.pixelSize() * (rect.width() - 2) / line.naturalTextWidth()));
            font.setPixelSize(std::clamp(fit, 1, font.pixelSize() - 1));
            layout.setFont(font);
        }
        const auto left = alignRight ? rect.right() - line.naturalTextWidth() : rect.left();
        const auto top = rect.top() + (rect.height() - line.height()) * .5;
        for (const auto &run : layout.glyphRuns()) {
            const auto raw = run.rawFont();
            const auto ids = run.glyphIndexes();
            const auto positions = run.positions();
            if (!raw.isValid() || ids.size() != positions.size()) throw std::runtime_error("HUD glyph run");
            Key key{raw.familyName(), raw.styleName(), qRound(raw.pixelSize() * 64), raw.weight(), 0};
            for (qsizetype i = 0; i < ids.size(); ++i) {
                std::get<4>(key) = ids.at(i);
                const auto &g = glyph(raw, key);
                if (!g.width || !g.height) continue;
                items.push_back({float(std::round(left + positions[i].x()) + g.left),
                                 float(std::round(top + positions[i].y()) + g.top),
                                 float(g.width), float(g.height), color, READY_HUD_GLYPH, g.offset, 0});
            }
        }
        slot.pixels = 0;
        slot.title = title;
        slot.rect = rect;
        slot.weight = weight;
        slot.digits = digits;
        slot.color = color;
        slot.right = alignRight;
        slot.quads.assign(items.begin() + start, items.end());
        slot.pixels = pixels;
    }

    static uint32_t rgba(const QJsonValue &value) {
        const auto color = QColor::fromString(value.toString());
        if (!color.isValid()) throw std::invalid_argument("HUD color");
        return color.rgba();
    }

    static QRectF frame(ReadyHUDBox r, double scale) {
        if (!(std::abs(r.x) <= 16384 && std::abs(r.y) <= 16384 &&
              r.width >= 0 && r.width <= 16384 && r.height >= 0 && r.height <= 16384))
            throw std::invalid_argument("HUD rectangle");
        return {r.x*scale, r.y*scale, r.width*scale, r.height*scale};
    }

    static QString string(const ReadyHUDModel &m, uint32_t offset, uint32_t length) {
        if (offset > m.textBytes || length > m.textBytes - offset || length > 2048)
            throw std::length_error("HUD string");
        return QString::fromUtf8(reinterpret_cast<const char *>(m.text + offset), length);
    }

    void graph(const ReadyHUDModel &m, double scale) {
        if (!m.firstCount && !m.secondCount) return;
        if (!m.points || m.firstCount > 4096 || m.secondCount > 4096 || !(m.lineWidth > 0 && m.lineWidth <= 64))
            throw std::length_error("HUD graph");
        const auto rect = frame(m.graph, scale);
        items.push_back({float(rect.x()), float(rect.y()), float(rect.width()), float(rect.height()),
                         0x14ffffffu, READY_HUD_RECT, 0, float(3 * scale)});
        const float width = float(std::max(1., m.lineWidth * scale));
        auto *point = m.points;
        for (int line = 0; line < 2; ++line) {
            const auto count = line ? m.secondCount : m.firstCount;
            const auto color = line ? m.secondColor : m.firstColor;
            float px = 0, py = 0;
            for (uint32_t i = 0; i < count; ++i, ++point) {
                const float xx = float(rect.x() + rect.width() * std::clamp(point->position, 0., 1.));
                const float yy = float(rect.bottom() - std::max(1., rect.height()-12*scale) * std::clamp(point->height, 0., 1.));
                if (i) items.push_back({px, py, xx, yy, color, READY_HUD_LINE, 0, width});
                px = xx;
                py = yy;
            }
            if (count) items.push_back({px,py,px,py,color,READY_HUD_LINE,0,float(3*scale)});
        }
        text(string(m, m.caption, m.captionBytes), {rect.x(),rect.y(),rect.width()-3*scale,12*scale},
             qRound(9*scale), QFont::Medium, true, 0xe5ffffffu, true);
    }

public:
    // The returned spans are borrowed until the next call on this encoder.
    ReadyHUDScene build(const ReadyHUDModel &m, int width, int height, double scale) {
        if (m.size != sizeof(m) || !m.labels || !m.text || !m.labelCount || m.labelCount > 512 ||
            m.textBytes > 256 * 1024 || width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
            !(readyInterfaceScale(scale) && m.width > 0 && m.width <= 16384 && m.height > 0 &&
              m.height <= 16384 && std::isfinite(m.margin) && std::isfinite(m.opacity)))
            throw std::invalid_argument("HUD input");
        const int pw = int(std::ceil(m.width * scale)), ph = int(std::ceil(m.height * scale));
        const int margin = qRound(std::clamp(m.margin, 0., 128.) * scale);
        const auto opacity = uint32_t(qRound(255 * std::clamp(m.opacity, 0., 1.)));
        items.clear();
        cursor = 0;
        items.push_back({0, 0, float(pw), float(ph), opacity << 24, READY_HUD_RECT, 0, float(6*scale)});
        for (uint32_t i = 0; i < m.labelCount; ++i) {
            const auto &label = m.labels[i];
            if (!std::isfinite(label.fontSize)) throw std::invalid_argument("HUD font");
            const auto size = std::clamp(label.fontSize, 1., 64.);
            text(string(m, label.offset, label.length), frame(label.box, scale), qRound(size * scale),
                 label.weight == 1 ? QFont::Bold : label.weight == 2 ? QFont::DemiBold : QFont::Normal,
                 label.digits != 0, label.color);
            if (items.size() > READY_HUD_ITEM_LIMIT) throw std::length_error("HUD item capacity");
        }
        graph(m, scale);
        shaped.resize(cursor);
        if (items.size() > READY_HUD_ITEM_LIMIT) throw std::length_error("HUD item capacity");
        return {m.left ? margin : width - pw - margin, m.top ? margin : height - ph - margin,
                uint32_t(pw), uint32_t(ph), items.data(), uint32_t(items.size()),
                alpha.data(), uint32_t(alpha.size())};
    }

    // Compatibility for the v1 JSON publisher and standalone preview tool.
    ReadyHUDScene build(const QByteArray &model, int width, int height, double scale) {
        if (model.size() > 256 * 1024) throw std::length_error("HUD model");
        const auto doc = QJsonDocument::fromJson(model).object();
        if (doc["schema"].toInt() != 1) throw std::invalid_argument("HUD schema");
        const auto osd = doc["osd"].toObject(), g = osd["graph"].toObject();
        auto box = [](const QJsonObject &o) {
            const auto r = o.value("rect").toObject();
            return ReadyHUDBox{r["x"].toDouble(),r["y"].toDouble(),r["width"].toDouble(),r["height"].toDouble()};
        };
        std::vector<ReadyHUDLabel> labels;
        std::vector<ReadyHUDPoint> points;
        QByteArray pool;
        for (const auto &v : osd["labels"].toArray()) {
            const auto o = v.toObject();
            const auto field = o["title"].toString().toUtf8();
            const auto weight = o["weight"].toString();
            labels.push_back({box(o),o["fontSize"].toDouble(),uint32_t(pool.size()),uint32_t(field.size()),
                rgba(o["color"]),uint32_t(o["digits"].toBool()),weight == "bold" ? 1u : weight == "semibold" ? 2u : 0u});
            pool += field;
        }
        ReadyHUDModel m{};
        m.size = sizeof(m);
        m.left = osd["left"].toBool(); m.top = osd["top"].toBool();
        m.width = osd["width"].toDouble(); m.height = osd["height"].toDouble();
        m.margin = osd["margin"].toDouble(); m.opacity = osd["opacity"].toDouble();
        m.graph = box(g); m.lineWidth = g["lineWidth"].toDouble();
        m.caption = pool.size();
        pool += g["label"].toString().toUtf8();
        m.captionBytes = uint32_t(pool.size()) - m.caption;
        const auto lines = g["lines"].toArray();
        if (lines.size() > 2) throw std::length_error("HUD series");
        for (int i = 0; i < lines.size(); ++i) {
            const auto line = lines[i].toObject();
            const auto x = line["positions"].toArray(), y = line["heights"].toArray();
            if (x.size() != y.size() || x.size() > 4096) throw std::length_error("HUD points");
            (i ? m.secondCount : m.firstCount) = x.size();
            (i ? m.secondColor : m.firstColor) = rgba(line["color"]);
            for (int j = 0; j < x.size(); ++j) points.push_back({x[j].toDouble(),y[j].toDouble()});
        }
        m.labels = labels.data(); m.labelCount = labels.size();
        m.text = reinterpret_cast<const uint8_t *>(pool.constData()); m.textBytes = pool.size();
        m.points = points.data();
        return build(m, width, height, scale);
    }
};
