// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. Pass the signed presenter and a fresh private telemetry path.
// Uses the same function table as the actual resident, without an OpenPCI lease.
#include "../ReadyLinuxStream.h"
#include "ReadyTelemetry.h"
#include <algorithm>
#include <array>
#include <thread>
#include <cassert>
#include <cstdio>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

static uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

int main(int argc, char **argv)
{
    if (argc != 3 || !ready_telemetry_create(argv[2])) return 2;
    void *lib = dlopen(argv[1], RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!lib) { std::fprintf(stderr, "%s\n", dlerror()); return 3; }
    auto entry = reinterpret_cast<decltype(&ready_linux_stats_api_v1)>(dlsym(lib, "ready_linux_stats_api_v1"));
    assert(entry);
    const auto *api = entry();
    void *counters = api->begin(nullptr, argv[2], 119993);
    auto *reader = ready_telemetry_reader_open(argv[2]);
    auto *writer = ready_telemetry_writer_open(argv[2]);
    assert(counters && reader && writer);
    assert(!unlink(argv[2])); // mappings remain valid after session file retirement
    constexpr VkExtent2D extent = {3840, 2160};
    constexpr unsigned batch = 1000000, warmup = 10000;
    for (unsigned i = 0; i < warmup; ++i) api->accepted(counters, extent);
    std::array<double, 9> present{}, window{};
    ReadyTelemetryStreamFrame frame{};
    frame.bytes = 400000;
    for (unsigned j = 0; j < present.size(); ++j) {
        const auto start = now();
        for (unsigned i = 0; i < batch; ++i) api->accepted(counters, extent);
        const auto middle = now();
        for (unsigned i = 0; i < batch; ++i) {
            // The host counter can repeat at sub-tick intervals in a tight
            // loop. Real drawable presentation times are distinct.
            frame.shown_ns = std::max(frame.shown_ns + 1, now());
            ready_telemetry_metal_result(writer, &frame);
        }
        const auto end = now();
        present[j] = double(middle - start) / batch;
        window[j] = double(end - middle) / batch;
    }
    // An out-of-order callback is retained for sorting on the reader.
    frame.shown_ns = 1;
    ready_telemetry_metal_result(writer, &frame);
    assert(ready_telemetry_metal_status(reader) == 1);
    frame.shown_ns = 0;
    ready_telemetry_metal_result(writer, &frame);
    assert(ready_telemetry_metal_status(reader) == 2);
    api->end(counters);
    auto count = ready_telemetry_frame_count(reader);
    assert(count == warmup + batch * present.size());
    assert(ready_telemetry_stream_count(reader) == batch * window.size() + 1);
    // Race two callback threads. The reader can order late timestamps
    // but cannot recover a sample lost by concurrent publication.
    const auto publish = [&](uint64_t base) {
        ReadyTelemetryStreamFrame entry{};
        for (uint64_t i = 0; i < 1000; ++i) {
            entry.shown_ns = base + 2 * i;
            ready_telemetry_metal_result(writer, &entry);
        }
    };
    const auto start = now();
    std::thread a(publish, start), b(publish, start + 1);
    a.join();
    b.join();
    assert(ready_telemetry_stream_count(reader) == batch * window.size() + 2001);
    ReadyTelemetryStreamFrame callbacks[2000];
    uint64_t offset = batch * window.size() + 1;
    assert(ready_telemetry_read_stream(reader, &offset, callbacks, 2000) == 2000);
    std::sort(std::begin(callbacks), std::end(callbacks),
              [](auto lhs, auto rhs) { return lhs.shown_ns < rhs.shown_ns; });
    for (unsigned i = 0; i < 2000; ++i) assert(callbacks[i].shown_ns == start + i);
    uint64_t next = 0, times[32];
    assert(ready_telemetry_read_frames(reader, &next, times, 32) == 32 && next > 32);
    assert(std::is_sorted(times, times + 32));
    ReadyTelemetryStreamInfo info{};
    assert(ready_telemetry_read_stream_info(reader, &info) && info.transport == READY_STREAM_DISPLAY);
    assert(info.output_width == extent.width && info.output_height == extent.height && info.refresh_hz == 119.993);
    std::sort(present.begin(), present.end());
    std::sort(window.begin(), window.end());
    std::printf("READY_STATS_COST rounds=%zu batch=%u accepted_ns=%.2f metal_result_ns=%.2f\n",
                present.size(), batch, present[4], window[4]);
    ready_telemetry_writer_close(writer);
    ready_telemetry_reader_close(reader);
    dlclose(lib);
}
