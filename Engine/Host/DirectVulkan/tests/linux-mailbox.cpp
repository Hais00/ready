// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyLinuxMailbox.hpp"
#include <cassert>
#include <cstdio>
#include <future>
#include <thread>

int main()
{
    const auto a = reinterpret_cast<VkImage>(1);
    const auto b = reinterpret_cast<VkImage>(2);
    const auto c = reinterpret_cast<VkImage>(3);
    ReadyLinuxMailbox m;
    m.interval = 100;
    m.offer({a, VK_FORMAT_B8G8R8A8_UNORM, {3840, 2160}, 1000});
    assert(m.delay(1000) == 0 && m.take(1000).image == a);
    m.offer({b, VK_FORMAT_B8G8R8A8_UNORM, {3840, 2160}, 1020});
    m.offer({c, VK_FORMAT_R8G8B8A8_UNORM, {1280, 720}, 1060});
    assert(m.delay(1060) == 40);
    auto selected = m.take(1109);
    assert(selected.image == c && selected.entered == 1060 && selected.extent.width == 1280);
    assert(m.delay(1109) == 91); // no accumulated drift
    assert(!m.take(1200).image);
    m.offer({a, VK_FORMAT_R8G8B8A8_UNORM, {1280,720}, 5000});
    assert(m.take(5000).image == a && m.delay(5000) == 100);
    assert(m.offered == 4 && m.replaced == 1 && m.selected == 3);

    // 360 producer frames over one second. A 144 Hz sink must only pay
    // for the latest candidate at each deadline, plus the final flush.
    ReadyLinuxMailbox paced;
    paced.interval = 6944444;
    for (unsigned i = 0; i < 360; ++i) {
        const uint64_t now = uint64_t(i) * 1000000000 / 360;
        paced.offer({i % 2 ? a : b, VK_FORMAT_B8G8R8A8_UNORM, {3840,2160}, now});
        if (!paced.delay(now)) assert(paced.take(now).entered == now);
    }
    assert(paced.offered == 360 && paced.selected == 144 && paced.replaced == 215);
    assert(paced.take(1000000000).image == a && paced.offered == paced.selected + paced.replaced);

    ReadyLinuxImageRead lease;
    unsigned notifications = 0;
    lease.setResume([&] { ++notifications; });
    std::thread signal([&] { lease.ready(); });
    signal.join();
    lease.setResume({});
    lease.ready();
    assert(notifications == 1);
    assert(lease.begin(a) && !lease.begin(b));
    assert(!lease.wait(a, 0) && !lease.wait(a, 100000));
    assert(lease.wait(b, 0));
    std::promise<void> blocked;
    auto consumer = std::async(std::launch::async, [&] {
        blocked.set_value();
        assert(lease.wait(a, UINT64_MAX));
    });
    blocked.get_future().wait();
    assert(consumer.wait_for(std::chrono::milliseconds(2)) == std::future_status::timeout);
    lease.end();
    consumer.get();
    assert(lease.begin(b) && lease.wait(a, 0));
    lease.end();
    std::puts("Pre-encode selection, resize, idle, deadlines and image lease passed");
}
