// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyDisplayLink.h"
#include <cassert>
#include <chrono>
#include <cstdio>

int main()
{
    using Action = ReadyDisplayLink::Action;
    ReadyDrmEvents events;
    assert(events.observe(0, 0));
    events.consumed();
    assert(!events.observe(0, 100000));
    assert(!events.observe(1, 100001));
    assert(events.settling());
    assert(!events.observe(2, 100400));
    assert(!events.observe(2, 101149));
    assert(events.observe(2, 101150));
    events.consumed();
    assert(!events.observe(2, 101200));
    assert(!events.observe(UINT32_MAX, 101400));
    assert(!events.observe(0, 101600));
    assert(events.observe(0, 102350));
    ReadyDisplayLink startup;
    assert(!startup.stableReceiver(0, false, 0, true));
    assert(startup.stableReceiver(782, true, 10, true));
    assert(startup.checkIntervalMs(true, false) == 550);
    assert(startup.checkIntervalMs(false, true) == 550);
    assert(startup.checkIntervalMs(true, true) == 50);
    assert(startup.sample(60, true, true) == Action::Draw);
    assert(startup.sample(110, true, true) == Action::Draw);
    assert(startup.sample(160, true, true) == Action::Show);
    assert(startup.checkIntervalMs(true, true) == 5000);
    assert(startup.sample(200, false, false) == Action::Hold);
    assert(startup.checkIntervalMs(true, true) == 550);
    ReadyDisplayLink link;
    assert(!link.stableReceiver(1, true, 0));
    assert(!link.stableReceiver(1, false, 1500));
    assert(!link.stableReceiver(1, true, 2000));
    assert(!link.stableReceiver(2, true, 3600));
    assert(link.stableReceiver(2, true, 5200));
    assert(link.sample(5800, true, true) == Action::Draw);
    assert(link.sample(6350, true, true) == Action::Draw);
    assert(link.sample(6900, true, true) == Action::Show);
    assert(link.attached());
    // Simulate twenty power cycles without consuming any retired output.
    for (int i = 0; i < 20; ++i) {
        const int64_t now = 8000 + i * 120000;
        assert(link.sample(now, false, false) == Action::Hold);
        assert(link.suspended());
        assert(link.sample(now + 550, false, false) == Action::Hide);
        assert(!link.attached());
        assert(link.sample(now + 90000, false, false) == Action::Hold);
        assert(link.sample(now + 90550, true, false) == Action::Hold);
        assert(link.sample(now + 91100, true, true) == Action::Draw);
        assert(!link.suspended());
        assert(link.sample(now + 91650, true, true) == Action::Draw);
        assert(link.sample(now + 92200, true, true) == Action::Show);
    }
    assert(link.sample(2500000, true, false) == Action::Hold);
    assert(link.sample(2500550, true, false) == Action::Hide);
    assert(link.sample(2509999, true, false) == Action::Hold);
    assert(link.sample(2510000, true, false) == Action::Reconnect);
    assert(link.sample(2510100, false, false) == Action::Hold);
    assert(link.sample(2515000, true, false) == Action::Hold);
    assert(link.sample(2518000, true, false) == Action::Reconnect);

    ReadyDisplayLink delayed;
    assert(delayed.sample(100, true, true) == Action::Draw);
    assert(delayed.sample(700, true, true) == Action::Draw);
    assert(delayed.sample(1300, true, true) == Action::Show);
    delayed.stall(4000);
    assert(!delayed.attached() && delayed.suspended());
    assert(delayed.sample(9000, true, true) == Action::Draw);
    assert(delayed.sample(9600, true, true) == Action::Draw);
    assert(delayed.sample(10200, true, true) == Action::Show);
    assert(delayed.sample(10800, false, false) == Action::Hold);
    assert(delayed.sample(11000, true, true) == Action::Draw);
    assert(delayed.attached() && !delayed.suspended());

    // An unresponsive driver must not consume the owner's ticks or spawn
    // overlapping requests. A late error must not poison future attempts.
    using namespace std::chrono_literals;
    ReadyDisplayIO<int> io;
    std::promise<void> release;
    auto gate = release.get_future();
    auto owner = std::this_thread::get_id();
    assert(io.start([&]{ assert(std::this_thread::get_id() != owner); gate.wait(); return 17; }));
    for (int tick = 0; tick < 100; ++tick) {
        assert(io.busy() && !io.finished());
        assert(!io.start([]{ return -1; }));
    }
    auto wait = [&] {
        for (int i=0; i<1000 && !io.finished(); ++i) std::this_thread::sleep_for(1ms);
        assert(io.finished());
    };
    release.set_value();
    wait();
    assert(io.take() == 17);
    assert(io.start([]() -> int { throw std::runtime_error("temporary loss"); }));
    wait();
    try { io.take(); assert(false); } catch (const std::runtime_error &) {}
    assert(!io.busy());
    assert(io.start([]{ return 1; }));
    wait();
    assert(io.take() == 1);
    std::puts("Passed receiver settling, 20 reconnects, retraining and stalled driver isolation");
}
