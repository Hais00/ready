// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyKmsSwapchain.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>

// Compare intact blocking commits against commits with a pre-wait on the
// very same sync_file. Polling does not consume or close the descriptor.
class ReadyKmsTiming {
    using Clock = std::chrono::steady_clock;
    static uint64_t ns(Clock::duration elapsed) {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    }
public:
    struct Distribution {
        std::array<uint32_t, 4096> bins{};
        uint64_t count = 0, sum = 0, peak = 0;
        void add(uint64_t value) {
            const auto bin = value / 10000;
            ++bins[bin < bins.size() ? bin : bins.size() - 1];
            ++count;
            sum += value;
            if (peak < value) peak = value;
        }
        unsigned percentile(unsigned pct) const {
            uint64_t n = 0;
            for (unsigned i = 0; i < bins.size(); ++i)
                if ((n += bins[i]) * 100 >= count * pct) return i * 10;
            return 0;
        }
        void report(const char *phase) const {
            if (!count) return;
            std::fprintf(stderr, "READY_LINUX_KMS_TIME phase=%s n=%llu mean_us=%.2f p50_us=%u p90_us=%u p99_us=%u max_us=%llu\n",
                         phase, (unsigned long long)count, double(sum) / count / 1000.,
                         percentile(50), percentile(90), percentile(99), (unsigned long long)(peak / 1000));
        }
    };
private:
    Distribution blocking, render, ready, split;
    Clock::time_point first;
    uint64_t attempted = 0, errors = 0;
public:
    explicit ReadyKmsTiming(Clock::time_point start = Clock::now()) : first(start) {}
    int measure(ReadyKmsImmediate commit, const ReadyKmsOutput &output, uint32_t fb, int fd) {
        using namespace std::chrono;
        const auto start = Clock::now();
        if (start - first < seconds(20) || start - first >= seconds(80))
            return commit(&output, fb, fd);
        // Reverse pair order to avoid coupling samples to odd/even frames.
        const auto index = attempted++ % 4;
        const bool prewait = index == 1 || index == 2;
        const int signaled = prewait && fd >= 0 ? output.wait_fence(fd, 5000000000ull) : 1;
        const auto submitted = prewait ? Clock::now() : start;
        const int status = commit(&output, fb, fd);
        const auto end = Clock::now();
        if (signaled <= 0 || status) ++errors;
        else if (prewait) {
            render.add(ns(submitted - start));
            ready.add(ns(end - submitted));
            split.add(ns(end - start));
        } else blocking.add(ns(end - start));
        return status;
    }
    ~ReadyKmsTiming() {
        std::fprintf(stderr, "READY_LINUX_KMS_TIME attempted=%llu excluded=%llu\n",
                     (unsigned long long)attempted, (unsigned long long)errors);
        blocking.report("blocking");
        render.report("render_fence");
        ready.report("commit_ready");
        split.report("split_total");
    }
};

// Track only the final presentation stage. End the sample at the actual
// return of the blocking commit, before any wakeup of the owner thread.
// The owner drains the single worker before destroying these distributions.
class ReadyKmsFlight {
    using Clock = std::chrono::steady_clock;
    Clock::time_point first;
    ReadyKmsTiming::Distribution lead, commit, flight;
public:
    explicit ReadyKmsFlight(Clock::time_point start = Clock::now()) : first(start) {}
    int measure(ReadyKmsImmediate fn, const ReadyKmsOutput &output, uint32_t fb, int fd,
                Clock::time_point entered) {
        using namespace std::chrono;
        const auto start = Clock::now();
        int result = fn(&output, fb, fd);
        const auto end = Clock::now();
        if (!result && entered - first >= seconds(20) && entered - first < seconds(80)) {
            lead.add(duration_cast<nanoseconds>(start - entered).count());
            commit.add(duration_cast<nanoseconds>(end - start).count());
            flight.add(duration_cast<nanoseconds>(end - entered).count());
        }
        return result;
    }
    ~ReadyKmsFlight() {
        lead.report("before_commit");
        commit.report("commit_with_fence");
        flight.report("present_to_completion");
    }
};
