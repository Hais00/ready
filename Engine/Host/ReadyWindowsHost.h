// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_WINDOWS_HOST_H
#define READY_WINDOWS_HOST_H

#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool configured;
    uint32_t page_size;
    uint64_t shared_data_address;
    int32_t map_result;
    int32_t reexec_pid;
} ReadyWindowsHost;

/* Asks for Apple's 4 KiB mode in a spawn of this very executable. An errno or 0. */
int ready_4k_program(posix_spawnattr_t *attributes);

/* A provisioned build may re-enter its own executable in that mode,
 * before loading any Wine code. SETEXEC preserves its process ID. */
int ready_prepare_windows_host(const char *executable, const char *const *arguments);

/* The launcher's way into that mode. Opened by LaunchServices (Dock, Finder, `open`),
 * SETEXEC would leave macOS holding the identity of the image it started: the app in
 * front would then be no input target at all, and gamecontrollerd ignores its Home
 * button claim (the PS button opens Games). There a new process enters the mode and
 * becomes the app, and this one returns READY_HOST_HANDED_OVER to exit at once.
 * Anywhere else it is ready_prepare_windows_host. */
#define READY_HOST_HANDED_OVER (-1)
int ready_prepare_launcher_host(const char *executable, const char *const *arguments, const char *bundle_identifier);

/* Reserve and immediately release the Windows shared-data slot. This does not
 * replace an existing mapping. Wine will own the actual mapping at launch. */
ReadyWindowsHost ready_inspect_windows_host(void);

/* Test a shared file mapping at a Linux page offset. Returns zero or errno. */
int ready_probe_4k_file_mapping(void);

typedef struct {
    uint64_t windows_reserved_end;
    uint64_t overlapping_mapping_start;
    uint64_t overlapping_mapping_end;
    bool overlaps_windows;
    int32_t reserve_status;
    int32_t release_status;
} ReadyLKLAddressSpace;

/* Test the declared bootstrap interval [user_base, window_end), including the
 * mappings below kernel_base. Reserve at the exact address without replacing
 * any mapping and release immediately. This leaves allocation ownership with
 * the driver backend. Returns EINVAL for malformed ranges. */
int ready_probe_lkl_address_space(uint64_t user_base, uint64_t kernel_base, uint64_t window_end,
                                 ReadyLKLAddressSpace *report);

#endif
