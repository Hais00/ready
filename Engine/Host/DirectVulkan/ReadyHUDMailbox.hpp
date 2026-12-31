// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyHUDScene.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// The process-local key is the existing per-session layer path. No packet
// is written to that path, and no Vulkan handles leave the device owner.
namespace ready_hud {
using Coverage = std::vector<uint8_t>;
struct Snapshot {
    ReadyHUDScene scene{};
    std::vector<ReadyHUDItem> items;
    std::shared_ptr<const Coverage> alpha;
    uint64_t revision{}, atlasRevision{};
};

inline bool valid(const ReadyHUDScene &s)
{
    if (!s.items || !s.count || s.count > READY_HUD_ITEM_LIMIT ||
        !s.width || !s.height || s.width > 16384 || s.height > 16384 ||
        s.x < -16384 || s.y < -16384 || s.x > 16384 || s.y > 16384 ||
        s.atlasBytes > READY_HUD_ATLAS_LIMIT || s.atlasBytes % 4 ||
        (s.atlasBytes && !s.atlas)) return false;
    for (uint32_t i = 0; i < s.count; ++i) {
        const auto &p = s.items[i];
        if (p.kind > READY_HUD_LINE || !(std::abs(p.x) <= 32768 && std::abs(p.y) <= 32768 &&
            std::abs(p.w) <= 32768 && std::abs(p.h) <= 32768 &&
            p.parameter >= 0 && p.parameter <= 1024)) return false;
        if (p.kind == READY_HUD_LINE) continue;
        if (p.w < 1 || p.h < 1) return false;
        if (p.kind == READY_HUD_GLYPH &&
            (p.w != std::floor(p.w) || p.h != std::floor(p.h) ||
             uint64_t(p.offset) + uint64_t(p.w) * uint64_t(p.h) > s.atlasBytes)) return false;
    }
    return true;
}

class Channel {
    std::mutex guard;
    std::shared_ptr<const Snapshot> last, previous;
    std::atomic<uint64_t> version{0};
public:
    std::atomic<bool> failed{false};
    std::atomic<bool> writer{false};

    // Keep the previous update for another tick, so the usual last
    // reference to its vector is dropped on the producer thread.
    void publish(std::shared_ptr<Snapshot> next) {
        std::shared_ptr<const Snapshot> retired;
        std::lock_guard lock(guard);
        const auto revision = version.load(std::memory_order_relaxed) + 1;
        if (next) next->revision = revision;
        retired = std::move(previous);
        previous = std::move(last);
        last = std::move(next);
        version.store(revision, std::memory_order_release);
    }

    void read(uint64_t &seen, std::shared_ptr<const Snapshot> &snapshot) {
        if (seen == version.load(std::memory_order_acquire)) return;
        std::unique_lock lock(guard, std::try_to_lock);
        if (!lock.owns_lock()) return;
        snapshot = last;
        seen = version.load(std::memory_order_relaxed);
    }
};

inline std::shared_ptr<Channel> channel(const char *key)
{
    static std::mutex guard;
    static std::unordered_map<std::string, std::weak_ptr<Channel>> channels;
    std::lock_guard lock(guard);
    for (auto it = channels.begin(); it != channels.end();) {
        if (it->second.expired()) it = channels.erase(it);
        else ++it;
    }
    auto &entry = channels[key];
    auto result = entry.lock();
    if (!result) entry = result = std::make_shared<Channel>();
    return result;
}

// One serial producer per session. Glyphs are append-only for its lifetime.
struct Writer {
    std::shared_ptr<Channel> target;
    std::shared_ptr<const Coverage> alpha;
    uint64_t atlasRevision = 0;
    std::shared_ptr<const Snapshot> last;
    bool publish(const ReadyHUDScene &s) {
        if (target->failed || !valid(s)) return false;
        // A capped counter without a graph can keep the same text for
        // many ticks. Leave all recorded draws and GPU data untouched.
        if (last && last->scene.count == s.count && last->scene.atlasBytes == s.atlasBytes &&
            last->scene.x == s.x && last->scene.y == s.y && last->scene.width == s.width &&
            last->scene.height == s.height &&
            !std::memcmp(last->scene.items, s.items, s.count * sizeof(ReadyHUDItem))) return true;
        auto next = std::make_shared<Snapshot>();
        if (!alpha || alpha->size() != s.atlasBytes) {
            static std::atomic<uint64_t> atlasSerial{0};
            auto copy = std::make_shared<Coverage>();
            if (s.atlasBytes) copy->assign(s.atlas, s.atlas + s.atlasBytes);
            alpha = std::move(copy);
            atlasRevision = ++atlasSerial;
        }
        next->items.assign(s.items, s.items + s.count);
        next->alpha = alpha;
        next->atlasRevision = atlasRevision;
        next->scene = s;
        next->scene.items = next->items.data();
        next->scene.atlas = next->alpha->data();
        last = next;
        target->publish(std::move(next));
        return true;
    }
};

inline const ReadyHUDPublisherAPI *api()
{
    static const ReadyHUDPublisherAPI table = {
        [](const char *name) -> void * {
            if (!name || name[0] != '/') return nullptr;
            try {
                auto p = std::make_unique<Writer>();
                p->target = channel(name);
                if (p->target->failed || p->target->writer.exchange(true)) return nullptr;
                return p.release();
            } catch (...) { return nullptr; }
        },
        [](void *handle, const ReadyHUDScene *s) -> int {
            if (!handle) return 0;
            auto &w = *static_cast<Writer *>(handle);
            if (!s) { w.last.reset(); w.target->publish({}); return 1; }
            try { return w.publish(*s) ? 1 : 0; }
            catch (...) { return 0; }
        },
        [](void *handle) {
            std::unique_ptr<Writer> w(static_cast<Writer *>(handle));
            if (w) {
                w->target->publish({});
                w->target->writer.store(false, std::memory_order_release);
            }
        }
    };
    return &table;
}
} // namespace ready_hud
