// SPDX-License-Identifier: GPL-3.0-only
// What every thread of a game was doing when its pictures stopped. Only Ready's
// private measurement turns it on, with READY_STALL_LOG=<path and first part of the
// file names> in the host's environment. The guest sees none of it.
//
// Each process of the session writes <prefix>.<pid>.txt. The one that shows pictures
// watches their times. When one is late it tells the others through <prefix>.page, and
// all of them look at their threads until the next picture: the Linux system call or
// Vulkan call each is in and since when, the native and the Windows call stacks, the
// CPU used between two looks, and which thread ended each wait.
#pragma once

#include <atomic>
#include <cstdint>
#include <mach/mach_time.h>

struct GuestThread;
extern thread_local GuestThread *CurrentGuestThread;
struct lkd_sysreq;

namespace ReadyStallLog {
extern bool Active;                                   // set before the first guest thread, never cleared
inline uint64_t Ticks() { return mach_absolute_time(); }

void Start();                                         // once per host process that runs a guest
void AfterFork();                                     // in the copy, before its guest goes on
void Entered(GuestThread *thread, uint64_t began);    // a Linux system call
void Left(GuestThread *thread, const lkd_sysreq &call, int64_t result, uint64_t began);

// A Vulkan command of the guest, from here to the end of the scope.
class Vulkan {
public:
    explicit Vulkan(uint32_t command) : command(command), began(Active ? enter(command) : 0) {}
    ~Vulkan() { if (began) leave(command, status, began); }
    Vulkan(const Vulkan &) = delete;
    int32_t status = 0;
private:
    static uint64_t enter(uint32_t command);
    static void leave(uint32_t command, int32_t status, uint64_t began);
    const uint32_t command;
    const uint64_t began;
};
}
