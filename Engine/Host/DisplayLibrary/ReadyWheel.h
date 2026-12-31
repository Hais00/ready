// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArrayList>
#include <QtCore/QCoreApplication>
#include <QtGui/QWheelEvent>
#include <QtQuick/QQuickWindow>
#include <algorithm>
#include <chrono>
#include <cmath>

// Convert the Ready input stream at the Qt boundary. Flickable uses
// angleDelta for ordinary wheels, even if a pixel delta is present.
class ReadyWheel {
    QPointF remainder;
    quint64 lastMs = 0;
    bool gesture = false;

public:
    void reset() { remainder = {}; gesture = false; }

    bool deliver(QQuickWindow &window, const QPointF &cursor, Qt::MouseButtons buttons,
                 const QByteArrayList &parts)
    {
        if (parts.size() != 2 && parts.size() != 3 && parts.size() != 5) return false;
        bool validX = true, validY = false;
        const double x = parts.size() == 2 ? 0 : parts[1].toDouble(&validX);
        const double y = parts.size() == 2 ? 24 * parts[1].toDouble(&validY) : parts[2].toDouble(&validY);
        if (!validX || !validY || !std::isfinite(x) || !std::isfinite(y)) return false;
        const auto kind = parts.size() == 5 ? parts[3] : QByteArray("step");
        const bool step = kind == "step";
        Qt::ScrollPhase phase = Qt::NoScrollPhase;
        if (kind == "begin") phase = gesture ? Qt::ScrollUpdate : Qt::ScrollBegin;
        else if (kind == "update") phase = gesture ? Qt::ScrollUpdate : Qt::ScrollBegin;
        else if (kind == "momentum") phase = gesture ? Qt::ScrollMomentum : Qt::ScrollBegin;
        else if (kind == "end") phase = Qt::ScrollEnd;
        else if (!step && kind != "pixel") return false;

        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        quint64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        if (parts.size() == 5) {
            bool valid = false;
            const double seconds = parts[4].toDouble(&valid);
            if (!valid || !std::isfinite(seconds) || seconds < 0 || seconds > 1e10) return false;
            if (seconds > 0) ms = quint64(seconds * 1000);
        }

        if (step || phase == Qt::ScrollBegin || phase == Qt::ScrollEnd) remainder = {};
        const QPointF delta = phase == Qt::ScrollEnd ? QPointF{} :
            QPointF(std::clamp(x, -2048.0, 2048.0), std::clamp(y, -2048.0, 2048.0)) + remainder;
        const QPoint pixels = delta.toPoint();
        if (!step) remainder = delta - QPointF(pixels);
        const auto detent = [](double value) { return value > 0 ? 120 : value < 0 ? -120 : 0; };
        const QPoint angle = step ? QPoint(detent(x), detent(y)) : pixels * 2;
        if (angle.isNull() && phase != Qt::ScrollBegin && phase != Qt::ScrollEnd) return false;
        gesture = phase != Qt::NoScrollPhase && phase != Qt::ScrollEnd;
        QWheelEvent event(cursor, cursor, pixels, angle, buttons, Qt::NoModifier, phase, false,
                          step ? Qt::MouseEventNotSynthesized : Qt::MouseEventSynthesizedBySystem);
        // Multiple messages can reach the same Qt tick. A zero elapsed
        // time makes Flickable discard a movement.
        lastMs = std::max(lastMs + 1, ms);
        event.setTimestamp(lastMs);
        event.ignore();
        QCoreApplication::sendEvent(&window, &event);
        return event.isAccepted();
    }
};
