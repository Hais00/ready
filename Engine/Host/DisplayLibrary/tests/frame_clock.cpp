// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyFrameClock.h"
#include <cassert>
#include <initializer_list>
#include <cmath>
#include <cstdio>

int main()
{
    for (unsigned rate : {23976u, 30000u, 59939u, 60000u, 75000u, 119880u, 120000u, 144000u, 165000u, 240000u}) {
        ReadyFrameClock clock;
        int64_t now = 0;
        for (unsigned i = 0; i < 30000; ++i) {
            const int delay = clock.nextDelayMs(now, rate);
            assert(delay >= 0);
            now += delay * 1000000LL;
            const double expected = (i + 1) * 1.0e12 / rate;
            assert(std::abs(now - expected) < 520000);
            // Variable render + KMS submit time is part of each frame.
            now += (i % 7) * 500000LL;
        }
    }
    ReadyFrameClock clock;
    assert(clock.nextDelayMs(0, 0) == 17);
    assert(clock.nextDelayMs(17000000, 119880) == 8);
    assert(clock.nextDelayMs(25000000, 119880) == 9);
    assert(clock.nextDelayMs(10000000000LL, 119880) == 0);
    assert(clock.nextDelayMs(10000000000LL, 119880) <= 9);
    assert(clock.nextDelayMs(10002000000LL, 60000) == 17);
    assert(clock.nextDelayMs(10019000000LL, UINT32_MAX) == 16);
    std::puts("Passed fractional refresh, render cost, stalls and live mode switches");
}
