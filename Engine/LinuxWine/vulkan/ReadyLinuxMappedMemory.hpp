// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../bridge/ReadyLinuxResident.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

// Keep a baseline for coherent maps which must use staging. A submission
// on an unrelated queue must not overwrite data a previous GPU command has
// already produced. Likewise an unrelated fence must not erase a guest write.
class ReadyLinuxMappedMemory {
    std::vector<uint8_t> baseline;
    static constexpr size_t block = READY_LINUX_SNAPSHOT_BYTES;
    static constexpr size_t span = 64 * block;
    struct Ticket {
        uint64_t id = 0;
        uint64_t cold = UINT64_MAX;
        uint64_t clean = 0;
    };
    std::vector<Ticket> tickets;
    ReadyLinuxGuard watch = nullptr;
    uint64_t origin = 0;
    uint64_t skipped = 0;
    enum Phase { Observe, Arm, Check } phase = Observe;

    uint64_t request(size_t index, uint32_t op, uint64_t arg) const
    {
        const auto start = index * span;
        const auto size = std::min(span, baseline.size() - start) / block * block;
        return watch(origin + start, uint32_t(size), op, arg);
    }

    void startUpload()
    {
        if (phase == Observe) return;
        for (size_t i = 0; i < tickets.size(); ++i) {
            auto &t = tickets[i];
            if (phase == Arm) {
                // Arm *before* one last full comparison. Even a write
                // racing this transition must reach a subsequent submit.
                if (!t.id && t.cold) t.id = request(i, READY_LINUX_GUARD_ARM, t.cold);
            } else if (t.id) {
                t.clean = request(i, READY_LINUX_GUARD_CHECK, t.id) & t.cold;
                t.cold = t.clean;
                if (!t.clean) {
                    request(i, READY_LINUX_GUARD_RELEASE, t.id);
                    t.id = 0;
                }
            }
        }
    }

public:
    void begin(const void *mapping, size_t size, uint64_t guest = 0, ReadyLinuxGuard guard = nullptr)
    {
        reset();
        const auto *start = static_cast<const uint8_t *>(mapping);
        baseline.assign(start, start + size);
        if (guard && guest && !(guest % 4096) && size >= block && size <= UINT64_MAX - guest) {
            origin = guest;
            watch = guard;
            tickets.resize(std::min<size_t>(64, (size / block + 63) / 64));
        }
    }

    uint64_t skippedBytes() const { return skipped; }

    void reset()
    {
        for (size_t i = 0; i < tickets.size(); ++i)
            if (tickets[i].id) request(i, READY_LINUX_GUARD_RELEASE, tickets[i].id);
        tickets.clear();
        watch = nullptr;
        origin = skipped = 0;
        phase = Observe;
        std::vector<uint8_t>().swap(baseline);
    }

    bool transfer(const ReadyLinuxMemory &memory, uint64_t address, void *mapping, bool upload,
                  ReadyLinuxSnapshot snapshot = nullptr, size_t offset = 0, size_t length = SIZE_MAX)
    {
        std::array<uint8_t, 16384> scratch;
        auto *native = static_cast<uint8_t *>(mapping);
        if (address > UINT64_MAX - baseline.size() || (watch && address != origin) || offset > baseline.size())
            return false;
        const auto limit = offset + std::min(length, baseline.size() - offset);
        const bool fullUpload = upload && watch && !offset && limit == baseline.size();
        if (fullUpload) startUpload();
        for (size_t base = offset; base < limit;) {
            auto *ticket = fullUpload && base / span < tickets.size() ? &tickets[base / span] : nullptr;
            const auto bit = uint64_t(1) << (base % span / block);
            if (ticket && (ticket->clean & bit) && base % block == 0 && limit - base >= block) {
                skipped += block;
                base += block;
                continue;
            }
            size_t count = std::min(scratch.size(), limit - base);
            const uint8_t *copy = nullptr;
            if (snapshot && upload) {
                const auto bytes = std::min(block - base % block, limit - base);
                copy = static_cast<const uint8_t *>(snapshot(address + base, bytes));
                if (copy) count = bytes;
            }
            auto *prior = baseline.data() + base;
            auto *local = native + base;
            const auto guest = address + base;
            base += count;
            if (!upload && !std::memcmp(local, prior, count)) continue;
            if (!copy) {
                if (memory.read(guest, scratch.data(), count)) return false;
                copy = scratch.data();
            }
            if (upload && !std::memcmp(copy, prior, count)) continue;
            if (ticket) ticket->cold &= ~bit;
            const auto changed = [&](size_t i) {
                if (upload) return copy[i] != prior[i];
                return local[i] != prior[i] && copy[i] == prior[i];
            };
            for (size_t i = 0; i < count;) {
                if (upload && count - i >= 256 && !std::memcmp(copy + i, prior + i, 256)) { i += 256; continue; }
                if (!changed(i)) { ++i; continue; }
                const size_t start = i;
                do { ++i; } while (i < count && changed(i));
                // Every write is a request to the guest. A picture read back
                // differs in all but a few bytes of each pixel, so cross short
                // gaps that neither side has touched. A longer one could
                // belong to another allocation that the guest is filling.
                for (size_t gap = i; !upload && gap < count && gap - i < 16 && copy[gap] == prior[gap]; ++gap)
                    if (changed(gap)) i = gap + 1;
                const size_t bytes = i - start;
                if (upload) std::memcpy(local + start, copy + start, bytes);
                else if (memory.write(guest + start, local + start, bytes)) return false;
                std::memcpy(prior + start, local + start, bytes);
            }
        }
        if (fullUpload) phase = phase == Observe ? Arm : Check;
        return true;
    }
};
