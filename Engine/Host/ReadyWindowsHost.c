// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyWindowsHost.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef READY_APPLE_WINDOWS_LAYOUT
#define READY_APPLE_WINDOWS_LAYOUT 0
#endif

#define WINDOWS_PAGE_SIZE 4096
#define WINDOWS_SHARED_DATA UINT64_C(0x7ffe0000)
static const char reexec_marker[] = "READY_IN_PROCESS_WINDOWS_REEXEC_PID";
extern char **environ;

int ready_4k_program(posix_spawnattr_t *attributes)
{
    if (!READY_APPLE_WINDOWS_LAYOUT) return ENOTSUP;
    if (__builtin_available(macOS 26.5, *)) return posix_spawnattr_set_4k_page_size_np(attributes);
    return ENOTSUP;
}

static int reenter_in_4k_mode(const char *executable, const char *const *arguments)
    __attribute__((availability(macos, introduced=26.5)));

static int reenter_in_4k_mode(const char *executable, const char *const *arguments)
{
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", getpid());
    if (setenv(reexec_marker, pid, 1) != 0) {
        return errno;
    }

    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error == 0) {
        error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETEXEC);
        if (error == 0) error = posix_spawnattr_set_4k_page_size_np(&attributes);
        if (error == 0) error = posix_spawn(NULL, executable, NULL, &attributes, (char *const *)arguments, environ);
        posix_spawnattr_destroy(&attributes);
    }
    unsetenv(reexec_marker);
    return error != 0 ? error : EIO;
}

int ready_prepare_windows_host(const char *executable, const char *const *arguments)
{
    if (!READY_APPLE_WINDOWS_LAYOUT || getpagesize() == WINDOWS_PAGE_SIZE) {
        return 0;
    }
    if (executable == NULL || executable[0] != '/' || arguments == NULL) {
        return EINVAL;
    }
    if (getenv(reexec_marker) != NULL) {
        return ENOTSUP;
    }
    if (__builtin_available(macOS 26.5, *)) {
        return reenter_in_4k_mode(executable, arguments);
    }
    return ENOTSUP;
}

static int hand_over_in_4k_mode(const char *executable, const char *const *arguments)
    __attribute__((availability(macos, introduced=26.5)));

static int hand_over_in_4k_mode(const char *executable, const char *const *arguments)
{
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", getpid());
    if (setenv(reexec_marker, pid, 1) != 0) return errno;
    posix_spawnattr_t attributes;
    pid_t successor = 0;
    int error = posix_spawnattr_init(&attributes);
    if (error == 0) {
        error = posix_spawnattr_set_4k_page_size_np(&attributes);
        if (error == 0) error = posix_spawn(&successor, executable, NULL, &attributes, (char *const *)arguments, environ);
        posix_spawnattr_destroy(&attributes);
    }
    unsetenv(reexec_marker);
    if (error != 0) return error;
    fprintf(stderr, "READY_RESIDENT_LAUNCHER handed over pid=%d successor=%d\n", getpid(), successor);
    return READY_HOST_HANDED_OVER;
}

int ready_prepare_launcher_host(const char *executable, const char *const *arguments, const char *bundle_identifier)
{
    if (!READY_APPLE_WINDOWS_LAYOUT || getpagesize() == WINDOWS_PAGE_SIZE) return 0;
    const char *opened_as = getenv("__CFBundleIdentifier");
    const bool launch_services = bundle_identifier && opened_as && !strcmp(opened_as, bundle_identifier);
    if (!launch_services || getenv(reexec_marker) != NULL) return ready_prepare_windows_host(executable, arguments);
    if (executable == NULL || executable[0] != '/' || arguments == NULL) return EINVAL;
    if (__builtin_available(macOS 26.5, *)) return hand_over_in_4k_mode(executable, arguments);
    return ENOTSUP;
}

ReadyWindowsHost ready_inspect_windows_host(void)
{
    ReadyWindowsHost host = {
        .configured = READY_APPLE_WINDOWS_LAYOUT != 0,
        .page_size = (uint32_t)getpagesize(),
        .shared_data_address = WINDOWS_SHARED_DATA,
    };
    const char *marker = getenv(reexec_marker);
    if (marker != NULL) {
        char *end;
        long pid = strtol(marker, &end, 10);
        if (end != marker && *end == '\0' && pid == getpid()) host.reexec_pid = (int32_t)pid;
    }
    mach_vm_address_t mapped = WINDOWS_SHARED_DATA;
    /* The Windows layout reserves [0, 8 GiB) as __PAGEZERO so nothing else
     * lands there; Windows addresses are carved out of that placeholder.
     * Replace only an inaccessible placeholder, never a real mapping. */
    int flags = VM_FLAGS_FIXED;
    mach_vm_address_t region = WINDOWS_SHARED_DATA;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    if (READY_APPLE_WINDOWS_LAYOUT &&
        mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &count, &object) == KERN_SUCCESS &&
        region <= WINDOWS_SHARED_DATA && WINDOWS_SHARED_DATA + host.page_size <= region + region_size &&
        info.protection == VM_PROT_NONE && info.max_protection == VM_PROT_NONE)
        flags |= VM_FLAGS_OVERWRITE;
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    host.map_result = mach_vm_allocate(mach_task_self(), &mapped, host.page_size, flags);
    if (host.map_result == KERN_SUCCESS) {
        host.map_result = mach_vm_deallocate(mach_task_self(), mapped, host.page_size);
    }
    return host;
}

int ready_probe_4k_file_mapping(void)
{
    FILE *file = tmpfile();
    if (file == NULL) return errno;
    const int fd = fileno(file);
    const unsigned char expected = 0x52;
    int result = ftruncate(fd, 2 * WINDOWS_PAGE_SIZE) == 0 ? 0 : errno;
    if (result == 0) {
        const ssize_t count = pwrite(fd, &expected, sizeof(expected), WINDOWS_PAGE_SIZE);
        if (count < 0) result = errno;
        else if (count != (ssize_t)sizeof(expected)) result = EIO;
    }
    if (result == 0) {
        void *mapping = mmap(NULL, WINDOWS_PAGE_SIZE, PROT_READ, MAP_SHARED, fd, WINDOWS_PAGE_SIZE);
        if (mapping == MAP_FAILED) {
            result = errno;
        } else {
            if (*(const unsigned char *)mapping != expected) result = EIO;
            if (munmap(mapping, WINDOWS_PAGE_SIZE) != 0 && result == 0) result = errno;
        }
    }
    if (fclose(file) != 0 && result == 0) result = errno;
    return result;
}

int ready_probe_lkl_address_space(uint64_t user_base, uint64_t kernel_base, uint64_t window_end,
                                 ReadyLKLAddressSpace *report)
{
    const uint64_t pages = (uint64_t)getpagesize();
    if (report == NULL || user_base == 0 || user_base >= kernel_base || kernel_base >= window_end ||
        user_base % pages != 0 || kernel_base % pages != 0 || window_end % pages != 0) {
        return EINVAL;
    }

    /* Match the Windows profile's -pagezero_size in build_ready_in_process.py.
     * The unprofiled probe also plans for this complete Windows range. */
    const uint64_t windows_end = UINT64_C(0x200000000);
    *report = (ReadyLKLAddressSpace){
        .windows_reserved_end = windows_end,
        .overlaps_windows = user_base < windows_end,
        .reserve_status = -1,
        .release_status = -1,
    };
    if (report->overlaps_windows) return 0;

    mach_vm_address_t mapped = user_base;
    const mach_vm_size_t size = window_end - user_base;
    report->reserve_status = mach_vm_allocate(mach_task_self(), &mapped, size, VM_FLAGS_FIXED);
    if (report->reserve_status == KERN_SUCCESS) {
        report->release_status = mach_vm_deallocate(mach_task_self(), mapped, size);
    } else {
        mach_vm_address_t next = user_base;
        mach_vm_size_t mapped_size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t status = mach_vm_region(mach_task_self(), &next, &mapped_size, VM_REGION_BASIC_INFO_64,
                                              (vm_region_info_t)&info, &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (status == KERN_SUCCESS && next < window_end && mapped_size <= UINT64_MAX - next) {
            report->overlapping_mapping_start = next;
            report->overlapping_mapping_end = next + mapped_size;
        }
    }
    return 0;
}
