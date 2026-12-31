// SPDX-License-Identifier: GPL-3.0-only
// Follow the guest supervisor and preserve the FEX/LKD region ceiling on
// Darwin. Start a fresh monitor in each child because kqueues do not fork.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>

namespace arm64 {
namespace {
bool tooManyRegions()
{
    mach_vm_address_t cursor = 0;
    for (unsigned count = 0; count <= 200000; ++count) {
        mach_vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_short_info_data_64_t region {};
        mach_msg_type_number_t words = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &cursor, &size, &depth,
                reinterpret_cast<vm_region_recurse_info_t>(&region), &words) != KERN_SUCCESS)
            return false;
        if (!size || __builtin_add_overflow(cursor, size, &cursor))
            return false;
    }
    return true;
}

void* monitor(void* arg)
{
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    pthread_setname_np("ready-arm64-supervisor");
    const timespec interval { 3, 0 };
    for (;;) {
        struct kevent event;
        int n = kevent(fd, nullptr, 0, &event, 1, &interval);
        if (n < 0 && errno == EINTR)
            continue;
        if (n != 0)
            _exit(137);
        if (tooManyRegions())
            _exit(134);
    }
}
} // namespace

bool startSupervisor(pid_t owner)
{
    if (owner <= 1 || owner == getpid())
        return false;
    int fd = kqueue();
    if (fd < 0)
        return false;
    struct kevent watch;
    EV_SET(&watch, owner, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    pthread_t handle;
    if (kevent(fd, &watch, 1, nullptr, 0, nullptr) < 0 ||
        pthread_create(&handle, nullptr, monitor, reinterpret_cast<void*>(static_cast<intptr_t>(fd)))) {
        close(fd);
        return false;
    }
    pthread_detach(handle);
    return true;
}
} // namespace arm64
