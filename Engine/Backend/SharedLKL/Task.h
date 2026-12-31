/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <lkl_host.h>
#include <lkl/linux/sched.h>
#include <lkl/asm-generic/errno.h>

/* Must be the first Linux operation on a fresh Darwin worker. No
 * instruction in the client can select a target task, uid, or namespace. */
static inline int rk_enter_task(int *pid, int *uid)
{
    int rc = (int)lkl_sys_new_thread_group_leader();
    if (rc) return rc;
    *pid = (int)lkl_sys_getpid();
    *uid = (int)lkl_sys_getuid();
    if (*pid <= 1 || *pid != lkl_sys_gettid() || *uid < 0) return -LKL_EPERM;
    rc = (int)lkl_sys_unshare(LKL_CLONE_FILES | LKL_CLONE_FS);
    if (rc) return rc;
    return (int)lkl_sys_close_range(0, ~0u, 0);
}

/* Copies one open file of another task. The caller serves a client as an ordinary
 * user, the owner's own files belong to root: it is root for these calls, which
 * enter no driver, and for nothing else. *stuck means that it could not go back. */
static inline int rk_fetch_file(int task, int file, unsigned user, int *stuck)
{
    *stuck = 0;
    if (user && lkl_sys_setresuid((unsigned)-1, 0, (unsigned)-1)) return -LKL_EPERM;
    int fd = (int)lkl_sys_pidfd_open(task, 0);
    if (fd >= 0) {
        const int process = fd;
        fd = (int)lkl_sys_pidfd_getfd(process, file, 0);
        (void)lkl_sys_close((unsigned)process);
    }
    if (user && (lkl_sys_setresuid((unsigned)-1, user, (unsigned)-1) || lkl_sys_geteuid() != (long)user)) {
        if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
        *stuck = 1;
        return -LKL_EPERM;
    }
    return fd;
}
