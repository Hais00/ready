// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. No Vulkan loader, driver, drawable or OpenPCI access.
#include "../ReadyLinuxOutputQueue.hpp"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <future>
#include <vector>

using namespace std::chrono_literals;

namespace {
struct Payload {
    unsigned code = 0;
    bool complete = false;
};
using Queue = ReadyLinuxOutputQueue<Payload>;

ReadyLinuxOutputPolicy policy(unsigned mode, unsigned limit, unsigned async = READY_ASYNC_ON)
{
    return ReadyLinuxOutputPolicy({0, 0, limit, mode, async});
}

void limits(unsigned limit, unsigned mode)
{
    Queue q;
    std::vector<unsigned> results;
    std::atomic<bool> owned{false};
    const auto owner = std::this_thread::get_id();
    assert(q.start(policy(mode, limit), [&](Payload &f) {
        assert(owner != std::this_thread::get_id() && !f.complete);
        f.complete = true;
        assert(owned.exchange(false));
        return VK_SUCCESS;
    }, [&](Payload &f) {
        assert(owner != std::this_thread::get_id() && f.complete);
        results.push_back(f.code);
        return VK_SUCCESS;
    }));
    constexpr unsigned count = 2048;
    for (unsigned i = 1; i <= count; ++i) {
        assert(q.submit([&](Payload &frame) {
            assert(owner == std::this_thread::get_id() && !owned.exchange(true));
            frame = {i, false};
            return VK_SUCCESS;
        }) == VK_SUCCESS);
    }
    const auto stats = q.shutdown();
    assert(stats.status == VK_SUCCESS && !owned);
    assert(stats.submitted == count && stats.delivered == count && !stats.replaced);
    assert(stats.peak && stats.peak <= limit && results.size() == count);
    for (unsigned i = 0; i < count; ++i) assert(results[i] == i + 1);
}

void mailbox(unsigned limit)
{
    // Keep the first presentation busy. Later submissions may replace
    // pending packets but must not overwrite the active decoder's bytes.
    std::promise<void> blocked, resume;
    std::vector<unsigned> results;
    Queue q;
    assert(q.start(policy(READY_MODE_MAILBOX, limit),
        [](Payload &p) { p.complete = true; return VK_SUCCESS; },
        [&](Payload &p) {
            if (p.code == 1) {
                blocked.set_value();
                resume.get_future().wait();
                assert(p.code == 1);
            }
            assert(p.complete);
            results.push_back(p.code);
            return VK_SUCCESS;
        }));
    const auto submit = [&](unsigned id) {
        assert(q.submit([&](Payload &p) { p = {id, false}; return VK_SUCCESS; }) == VK_SUCCESS);
    };
    submit(1);
    assert(blocked.get_future().wait_for(2s) == std::future_status::ready);
    for (unsigned i = 2; i <= 100; ++i) submit(i);
    resume.set_value();
    const auto stats = q.shutdown();
    assert(stats.submitted == 100 && stats.delivered + stats.replaced == stats.submitted);
    assert(stats.status == VK_SUCCESS && stats.peak == limit);
    assert(results.size() == stats.delivered && results.front() == 1 && results.back() == 100);
    // For depth 3 the last fence can still be in flight on resume.
    assert(stats.delivered <= limit && (results.size() < 3 || results[1] == 99));
}

// Automatic presentation: the game turns VSync off and on again while the queue runs.
// FIFO delivers every frame in order; Mailbox may drop waiting frames; FIFO again is ordered.
void switching()
{
    std::promise<void> blocked, resume;
    std::vector<unsigned> results;
    Queue q;
    assert(q.start(policy(READY_MODE_MAILBOX, 2),
        [](Payload &p) { p.complete = true; return VK_SUCCESS; },
        [&](Payload &p) {
            if (p.code == 101) {
                blocked.set_value();
                resume.get_future().wait();
            }
            results.push_back(p.code);
            return VK_SUCCESS;
        }));
    const auto submit = [&](unsigned id) {
        assert(q.submit([&](Payload &p) { p = {id, false}; return VK_SUCCESS; }) == VK_SUCCESS);
    };
    assert(q.running());
    q.setMailbox(false);
    for (unsigned i = 1; i <= 100; ++i) submit(i);
    auto stats = q.drain();
    assert(!stats.replaced && stats.delivered == 100);
    q.setMailbox(true);
    submit(101);
    assert(blocked.get_future().wait_for(2s) == std::future_status::ready);
    for (unsigned i = 102; i <= 200; ++i) submit(i);
    resume.set_value();
    stats = q.drain();
    assert(stats.replaced > 0 && stats.delivered + stats.replaced == 200);
    q.setMailbox(false);
    const auto before = stats.replaced;
    for (unsigned i = 201; i <= 300; ++i) submit(i);
    stats = q.shutdown();
    assert(stats.replaced == before && stats.status == VK_SUCCESS);
    for (size_t i = 1; i < results.size(); ++i) assert(results[i] > results[i - 1]);
    assert(results.back() == 300);
    for (unsigned i = 1; i <= 100; ++i) assert(results[i - 1] == i);
    assert(results[results.size() - 100] == 201);
}

void busyBeforeEncoding()
{
    Queue q;
    std::promise<void> blocked, finish;
    assert(q.start(policy(READY_MODE_FIFO, 3),
        [&](Payload &p) {
            if (p.code == 1) {
                blocked.set_value();
                finish.get_future().wait();
            }
            return VK_SUCCESS;
        }, [](Payload &) { return VK_SUCCESS; }));
    unsigned calls = 0;
    auto submit = [&](Payload &p) { p.code = ++calls; return VK_SUCCESS; };
    assert(q.submit(submit, true) == VK_SUCCESS);
    assert(blocked.get_future().wait_for(2s) == std::future_status::ready);
    assert(q.submit(submit, true) == VK_NOT_READY && calls == 1);
    finish.set_value();
    assert(q.drain().delivered == 1);
    assert(q.submit(submit, true) == VK_SUCCESS && calls == 2);
    assert(q.shutdown().delivered == 2);
}

void errors()
{
    for (bool failFence : {true, false}) {
        Queue q;
        auto policy2 = policy(READY_MODE_FIFO, 2);
        assert(q.start(policy2,
            [=](Payload &) { return failFence ? VK_ERROR_DEVICE_LOST : VK_SUCCESS; },
            [=](Payload &) { assert(!failFence); return VK_NOT_READY; }));
        assert(q.submit([](Payload &) { return VK_ERROR_OUT_OF_DATE_KHR; }) == VK_ERROR_OUT_OF_DATE_KHR);
        assert(q.drain().submitted == 0);
        auto submit = [](Payload &) { return VK_SUCCESS; };
        assert(q.submit(submit) == VK_SUCCESS);
        const auto error = failFence ? VK_ERROR_DEVICE_LOST : VK_ERROR_SURFACE_LOST_KHR;
        assert(q.drain().status == error);
        assert(q.submit(submit) == error);
        assert(!q.shutdown().delivered);
        assert(q.submit(submit) == VK_ERROR_SURFACE_LOST_KHR);
    }
}
}

int main()
{
    const auto automatic = policy(READY_MODE_AUTO, 0, READY_ASYNC_AUTO);
    assert(!automatic.asynchronous && automatic.mode == READY_MODE_FIFO && automatic.flight == 1);
    const auto mail = policy(READY_MODE_MAILBOX, 0, READY_ASYNC_AUTO);
    assert(mail.asynchronous && mail.flight == 2 && mail.mode == READY_MODE_MAILBOX);
    const auto sync = policy(READY_MODE_MAILBOX, 3, READY_ASYNC_OFF);
    assert(!sync.asynchronous && sync.flight == 1 && sync.mode == READY_MODE_FIFO);
    assert(policy(READY_MODE_FIFO, 3, READY_ASYNC_AUTO).asynchronous);
    for (unsigned depth : {1u, 2u, 3u}) {
        limits(depth, READY_MODE_FIFO);
        limits(depth, READY_MODE_IMMEDIATE);
        if (depth > 1) mailbox(depth);
    }
    switching();
    busyBeforeEncoding();
    errors();
    std::puts("Ready Linux return queue passed: 1..3 flights, ordered FIFO/immediate, mailbox, switching, drain and faults");
}
