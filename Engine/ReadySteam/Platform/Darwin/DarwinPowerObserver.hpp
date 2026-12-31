// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace readysteam::platform::darwin {

class DarwinPowerObserver final {
public:
    struct Callbacks {
        std::function<void()> on_will_sleep;
        std::function<void()> on_did_wake;
    };

    DarwinPowerObserver() = default;
    ~DarwinPowerObserver();

    DarwinPowerObserver(const DarwinPowerObserver&) = delete;
    DarwinPowerObserver& operator=(const DarwinPowerObserver&) = delete;

    bool start(Callbacks callbacks);
    void stop() noexcept;
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    static void power_callback(void* refcon, io_service_t service, natural_t message_type, void* message_arg);
    void handle_power_message(natural_t message_type, void* message_arg);
    void run_loop_thread();

    std::mutex mutex_;
    std::condition_variable ready_cv_;
    Callbacks callbacks_;
    std::thread thread_;

    CFRunLoopRef run_loop_{nullptr};
    IONotificationPortRef notify_port_{nullptr};
    io_connect_t root_port_{IO_OBJECT_NULL};
    io_object_t notifier_{IO_OBJECT_NULL};

    bool thread_ready_{false};
    bool registration_ok_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
};

} // namespace readysteam::platform::darwin
