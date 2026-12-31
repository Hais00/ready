// SPDX-License-Identifier: GPL-3.0-only
// No GUI or device. Exercise mailbox replacement and flip accounting.
#include "../ReadyLibraryRenderer.h"
#include <cassert>
#include <cstdio>

int main()
{
    const ReadyWebPicture first{1, 50}, second{1, 51}, resized{2, 1};
    assert(second.follows(first) && !first.follows(first));
    assert(!first.follows(second) && !resized.follows(second) && !first.follows({}));
    assert(!readyWebCanLead(0, 4, 5)); // no normal flip waiting
    assert(!readyWebCanLead(1, 0, 1)); // no confirmed image
    assert(!readyWebCanLead(1, 4, 4) && !readyWebCanLead(1, 5, 4));
    for (uint32_t image : {1u, 2u, 4u}) {
        assert(readyWebCanLead(image, 4, 5));
        assert(!readyWebCanLead(image, 4, 6)); // old queued image superseded
        assert(readyWebCanLead(image, 5, 6));
    }
    for (uint32_t two : {3u, 5u, 6u})
        assert(!readyWebCanLead(two, 4, 5));

    ReadyWebFrameStats stats;
    auto &c = stats.counts;
    stats.submit(first, 3, false);
    stats.submit(second, 1, true);
    stats.observe(first, 0); // the owner reported only the later serial
    stats.observe(second, 10000000);
    stats.submit(second, 0, false); // Qt animated a cursor over unchanged content
    stats.observe(second, 20000000);
    assert(c.notifications == 4 && c.submitted == 3 && c.sampled == 2 && c.prerendered == 1);
    assert(c.unobserved == 1 && c.flips == 2 && c.distinct == 1);
    assert(c.firstFlip == 10000000 && c.lastFlip == 20000000);
    c = {};
    stats.submit(second, 0, false); // keep identity across reporting windows
    stats.observe(second, 30000000);
    assert(c.flips == 1 && !c.sampled && !c.distinct);
    stats.submit(resized, 1, false);
    stats.observe(resized, 40000000);
    stats.observe({}, 50000000); // unrelated library frame
    assert(c.flips == 2 && c.sampled == 1 && c.distinct == 1 && c.lastFlip == 40000000);
    std::puts("Passed web draw lead limit, stream change and distinct observed flip counters");
}
