// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

// With an empty guest environment glibc selects ASCII. Wine uses LC_CTYPE
// when translating Unix file names, including a child executable passed to
// CreateProcessW. Keep the numeric, time and other locale categories intact.
#define READY_LINUX_WINE_CTYPE "LC_CTYPE=C.UTF-8"
#define READY_LINUX_WINE_ARCH "WINEARCH=win64"

// The signed package maps its Wine tree read-only at /opt/wine. Keep
// prefix setup independent of an installation's DOS drive and working path.
#define READY_LINUX_PREFIX_GRAPHICS "wine/share/ready/graphics.exe"
#define READY_LINUX_PREFIX_COMMAND "/opt/" READY_LINUX_PREFIX_GRAPHICS

// A regular Linux file also holds a Darwin descriptor. Launch Services can
// give an app only 256, while even a new LKD task can open 1024. The owner
// chooses its own soft limit before starting Wine. Never change the hard
// limit, lower a running process's limit or change system-wide policy.
static inline int ready_prepare_linux_files(void)
{
    struct rlimit limits;
    if (getrlimit(RLIMIT_NOFILE, &limits)) return errno;
    const rlim_t original = limits.rlim_cur;
    rlim_t target = limits.rlim_max < 65536 ? limits.rlim_max : 65536;
    int ceiling = 0;
    size_t size = sizeof(ceiling);
    if (!sysctlbyname("kern.maxfilesperproc", &ceiling, &size, NULL, 0) &&
        size == sizeof(ceiling) && ceiling > 0 && (rlim_t)ceiling < target)
        target = (rlim_t)ceiling;
    int error = 0;
    if (target > original) {
        limits.rlim_cur = target;
        if (setrlimit(RLIMIT_NOFILE, &limits)) {
            error = errno;
            // Some Darwin configurations accept only the lower POSIX ceiling.
            if (target > 10240 && original < 10240) {
                limits.rlim_cur = 10240;
                if (!setrlimit(RLIMIT_NOFILE, &limits)) error = 0;
                else error = errno;
            }
        }
    }
    if (getrlimit(RLIMIT_NOFILE, &limits)) return errno;
    fprintf(stderr, "READY_LINUX_FILES inherited=%llu effective=%llu target=%llu error=%d\n",
            (unsigned long long)original, (unsigned long long)limits.rlim_cur,
            (unsigned long long)target, error);
    return error;
}
