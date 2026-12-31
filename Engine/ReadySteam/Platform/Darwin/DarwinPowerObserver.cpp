// SPDX-License-Identifier: GPL-3.0-only
#include "Darwin/DarwinPowerObserver.hpp"

#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

namespace readysteam::platform::darwin {

DarwinPowerObserver::~DarwinPowerObserver() {
    stop();
}

bool DarwinPowerObserver::start(Callbacks callbacks) {
    stop();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks_ = std::move(callbacks);
        thread_ready_ = false;
        registration_ok_ = false;
        stopping_.store(false, std::memory_order_release);
    }

    thread_ = std::thread(&DarwinPowerObserver::run_loop_thread, this);

    std::unique_lock<std::mutex> lock(mutex_);
    ready_cv_.wait(lock, [this]() { return thread_ready_; });
    const bool ok = registration_ok_;
    lock.unlock();

    if (!ok) {
        stop();
        return false;
    }
    return true;
}

void DarwinPowerObserver::stop() noexcept {
    stopping_.store(true, std::memory_order_release);

    CFRunLoopRef rl = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rl = run_loop_;
        if (rl) {
            CFRetain(rl);
        }
    }
    if (rl) {
        CFRunLoopStop(rl);
        CFRelease(rl);
    }

    if (thread_.joinable()) {
        thread_.join();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    callbacks_ = {};
    run_loop_ = nullptr;
    running_.store(false, std::memory_order_release);
}

void DarwinPowerObserver::power_callback(
    void* refcon,
    io_service_t /*service*/,
    natural_t message_type,
    void* message_arg) {
    if (!refcon) {
        return;
    }
    static_cast<DarwinPowerObserver*>(refcon)->handle_power_message(message_type, message_arg);
}

void DarwinPowerObserver::handle_power_message(natural_t message_type, void* message_arg) {
    switch (message_type) {
        case kIOMessageCanSystemSleep:
            if (root_port_ != IO_OBJECT_NULL) {
                IOAllowPowerChange(root_port_, reinterpret_cast<intptr_t>(message_arg));
            }
            break;

        case kIOMessageSystemWillSleep: {
            std::function<void()> cb;
            if (!stopping_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                cb = callbacks_.on_will_sleep;
            }
            if (cb) {
                try {
                    cb();
                } catch (...) {
                }
            }
            if (root_port_ != IO_OBJECT_NULL) {
                IOAllowPowerChange(root_port_, reinterpret_cast<intptr_t>(message_arg));
            }
            break;
        }

        case kIOMessageSystemHasPoweredOn: {
            std::function<void()> cb;
            if (!stopping_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(mutex_);
                cb = callbacks_.on_did_wake;
            }
            if (cb) {
                try {
                    cb();
                } catch (...) {
                }
            }
            break;
        }

        default:
            break;
    }
}

void DarwinPowerObserver::run_loop_thread() {
    IONotificationPortRef port = nullptr;
    io_object_t notifier = IO_OBJECT_NULL;
    io_connect_t root_port = IORegisterForSystemPower(
        this,
        &port,
        &DarwinPowerObserver::power_callback,
        &notifier);

    if (root_port == IO_OBJECT_NULL || !port || notifier == IO_OBJECT_NULL) {
        if (notifier != IO_OBJECT_NULL) {
            IODeregisterForSystemPower(&notifier);
        }
        if (port) {
            IONotificationPortDestroy(port);
        }
        if (root_port != IO_OBJECT_NULL) {
            IOServiceClose(root_port);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        registration_ok_ = false;
        thread_ready_ = true;
        ready_cv_.notify_all();
        return;
    }

    CFRunLoopRef rl = CFRunLoopGetCurrent();
    CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(port);
    CFRunLoopAddSource(rl, source, kCFRunLoopDefaultMode);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        root_port_ = root_port;
        notify_port_ = port;
        notifier_ = notifier;
        run_loop_ = rl;
        registration_ok_ = true;
        thread_ready_ = true;
        running_.store(true, std::memory_order_release);
        ready_cv_.notify_all();
    }

    if (!stopping_.load(std::memory_order_acquire)) {
        CFRunLoopRun();
    }

    running_.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        run_loop_ = nullptr;
    }

    CFRunLoopRemoveSource(rl, source, kCFRunLoopDefaultMode);
    if (notifier_ != IO_OBJECT_NULL) {
        IODeregisterForSystemPower(&notifier_);
        notifier_ = IO_OBJECT_NULL;
    }
    if (notify_port_) {
        IONotificationPortDestroy(notify_port_);
        notify_port_ = nullptr;
    }
    if (root_port_ != IO_OBJECT_NULL) {
        IOServiceClose(root_port_);
        root_port_ = IO_OBJECT_NULL;
    }
}

} // namespace readysteam::platform::darwin
