// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyVkCommands.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>

// Each invocation owns its sample even while it drops the object lock.
// Synchronous owner callbacks finish before the sample is merged.
namespace ready_linux {
inline uint64_t now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
struct Costs {
    uint64_t calls{}, elapsed{}, contended{}, lock{}, copies{}, bytes{}, copyTime{}, heap{}, resolutions{},
        resolveTime{}, translations{}, translateTime{}, driver{}, ownerWait{}, ownerWork{};
    void add(const Costs &c) {
        ++calls;
        elapsed += c.elapsed;
        contended += c.contended;
        lock += c.lock;
        copies += c.copies;
        bytes += c.bytes;
        copyTime += c.copyTime;
        heap += c.heap;
        resolutions += c.resolutions;
        resolveTime += c.resolveTime;
        translations += c.translations;
        translateTime += c.translateTime;
        driver += c.driver;
        ownerWait += c.ownerWait;
        ownerWork += c.ownerWork;
    }
    void report(const char *op) const {
        if (!calls) return;
        std::fprintf(stderr, "READY_LINUX_VK_COST op=%s calls=%llu elapsed_ns=%llu contended=%llu lock_ns=%llu"
            " copies=%llu bytes=%llu copy_ns=%llu heap_blocks=%llu resolutions=%llu resolve_ns=%llu"
            " translations=%llu translate_ns=%llu driver_ns=%llu owner_wait_ns=%llu owner_work_ns=%llu\n",
            op, (unsigned long long)calls, (unsigned long long)elapsed, (unsigned long long)contended,
            (unsigned long long)lock, (unsigned long long)copies, (unsigned long long)bytes,
            (unsigned long long)copyTime, (unsigned long long)heap, (unsigned long long)resolutions,
            (unsigned long long)resolveTime, (unsigned long long)translations, (unsigned long long)translateTime,
            (unsigned long long)driver, (unsigned long long)ownerWait, (unsigned long long)ownerWork);
    }
};
using Totals = std::array<Costs, RVK_Count>;
struct Scope {
    Costs *&slot;
    Costs *previous;
    Scope(Costs *&active, Costs *next) : slot(active), previous(active) { slot = next; }
    ~Scope() { slot = previous; }
};
struct Sample {
    Costs costs;
    Scope scope;
    Costs &sum;
    uint64_t start;
    Sample(Costs *&active, Costs &total, uint64_t before, bool contended)
        : scope(active, &costs), sum(total), start(before) {
        costs.contended = contended;
        costs.lock = now() - start;
    }
    ~Sample() {
        costs.elapsed = now() - start;
        sum.add(costs);
    }
};
struct Timer {
    uint64_t *field;
    uint64_t start;
    explicit Timer(uint64_t *value) : field(value), start(field ? now() : 0) {}
    ~Timer() { if (field) *field += now() - start; }
};

template<typename F>
struct Function {
    F fn;
    Costs *sample;
    template<typename... A>
    decltype(auto) operator()(A... args) const {
        Timer t(sample ? &sample->driver : nullptr);
        return fn(args...);
    }
};
}
