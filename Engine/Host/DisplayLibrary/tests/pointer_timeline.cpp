// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyPointerTimeline.h"
#include <cassert>
#include <cstdio>

int main()
{
    ReadyPointerTimeline pointer;
    pointer.reset(100, 100);
    pointer.move(8, 4, 1920, 1080, 1000000000);
    pointer.move(8, 4, 1920, 1080, 1008000000);
    const auto mid = pointer.sample(1014000000, 120000);
    assert(mid.x > 108 && mid.x < 116 && pointer.pending());
    const auto click = pointer.sample(1014000000, 120000, true);
    assert(click.x == 116 && click.y == 108 && !pointer.pending());
    pointer.move(-999, 3000, 1920, 1080, 1030000000);
    pointer.move(5, -2, 1920, 1080, 1030000000);
    const auto boundary = pointer.sample(1030000000, 60000);
    assert(boundary.x == 5 && boundary.y == 1078);
    pointer.reset(0, 0);
    // 125 Hz mouse at 119.88 Hz with alternating early and late deliveries.
    int64_t input = 1000000000;
    unsigned frames = 0, events = 0;
    double last = 0;
    for (int i = 0; i < 1200; ++i) {
        const int64_t tick = 1000000000LL + i * 8341675LL + (i % 2 ? 400000 : -400000);
        while (input <= tick) {
            pointer.move(1, 0, 2000, 2000, input);
            ++events;
            input += 8000000;
        }
        const auto pos = pointer.sample(tick, 119880);
        assert(pos.x >= last && pos.x <= events);
        if (pos.x > last) ++frames;
        last = pos.x;
    }
    assert(frames >= 1195);
    assert(pointer.sample(input + 100000000, 119880).x == events);
    assert(!pointer.pending());
    std::puts("Passed timestamped motion, exact click, bounds, idle and refresh tests");
}
