// SPDX-License-Identifier: GPL-3.0-only
// Included before the recorder's files when the offline checks build them for Linux.
#pragma once
#include <dlfcn.h>
#include <stdint.h>
#include <time.h>
#define RTLD_FIRST 0
#define CLOCK_UPTIME_RAW CLOCK_MONOTONIC
static inline uint64_t clock_gettime_nsec_np(clockid_t clock)
{
    struct timespec now;
    clock_gettime(clock, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}
