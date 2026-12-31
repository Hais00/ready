// SPDX-License-Identifier: GPL-3.0-only
// A deliberately limited user, network and PID namespace model for LKD.
// All IDs refer to the guest family registry. Unsupported combinations fail.
#include "task.h"
#include "procfs/procfs_priv.h"
#include "fs/fs_priv.h"
#include <lkd/syscall_nr.h>

int ready_ns_check(lkd_task *t, uint64_t flags)
{
    const struct lkd_proc *p = t->proc;
    const struct ready_namespaces *s = &p->ns;
    if (s->uid_pending || s->gid_pending) return -LX_EPERM;
    if (flags & LX_CLONE_NEWUSER) {
        char root[LX_PATH_MAX];
        fs_get_root(t, root, sizeof root);
        if (strcmp(root, "/") || !p->cred.euid || !p->cred.egid) return -LX_EPERM;
        if (s->user_depth >= READY_NS_LIMIT) return -LX_ENOSPC;
    } else if ((flags & (LX_CLONE_NEWPID | LX_CLONE_NEWNET)) &&
               !(p->cred.cap_eff & READY_CAP_ADMIN)) {
        return -LX_EPERM;
    }
    if ((flags & LX_CLONE_NEWPID) && s->pid_depth >= READY_NS_LIMIT) return -LX_ENOSPC;
    if ((flags & LX_CLONE_PARENT) && s->pid_depth) return -LX_EPERM;
    return 0;
}

void ready_ns_enter(struct lkd_proc *p, uint64_t flags)
{
    struct ready_namespaces *s = &p->ns;
    if (flags & LX_CLONE_NEWUSER) {
        ++s->user_depth;
        s->user_owner = p->pid;
        s->uid_pending = s->gid_pending = 1;
        p->cred.cap_inh = p->cred.cap_amb = 0;
        p->cred.cap_eff = p->cred.cap_perm = p->cred.cap_bset & (READY_CAP_ADMIN | READY_CAP_CHROOT);
    }
    if (flags & LX_CLONE_NEWPID) s->init[s->pid_depth++] = p->pid;
    if (flags & LX_CLONE_NEWNET) s->net_owner = p->pid;
}

int ready_ns_write(lkd_task *t, int kind, int pid, uint64_t addr, uint64_t size)
{
    struct lkd_proc *p = t->proc;
    struct ready_namespaces *s = &p->ns;
    char data[64], expected[64];
    if (pid != p->pid || !s->user_depth || s->user_owner != pid) return -LX_EPERM;
    if (!size || size >= sizeof data) return -LX_EINVAL;
    if (lkd_user_read(addr, data, size)) return -LX_EFAULT;

    // Limit mappings to one identity inherited from the parent, once only.
    // In particular a guest cannot map a different UID or regain setgroups.
    pthread_mutex_lock(&p->lock);
    int rc = -LX_EPERM;
    if (kind == PK_SETGROUPS) {
        if (s->gid_pending && ((size == 4 && !memcmp(data, "deny", 4)) ||
                               (size == 5 && !memcmp(data, "deny\n", 5)))) {
            s->groups_denied = 1;
            rc = (int)size;
        }
    } else {
        const int group = kind == PK_GIDMAP;
        uint8_t *pending = group ? &s->gid_pending : &s->uid_pending;
        unsigned id = group ? p->cred.egid : p->cred.euid;
        int n = snprintf(expected, sizeof expected, "%u %u 1\n", id, id);
        if (*pending && (!group || s->groups_denied) && size == (size_t)n && !memcmp(data, expected, size)) {
            *pending = 0;
            rc = (int)size;
        }
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int32_t ready_ns_id(const struct lkd_proc *p, int32_t id)
{
    const struct ready_namespaces *s = &p->ns;
    if (!s->pid_depth) return id;
    const int32_t init = s->init[s->pid_depth - 1];
    if (id == init) return 1;
    return id < init ? 0 : id;
}

int ready_ns_visible(const struct lkd_proc *p, const struct ready_namespaces *other)
{
    const struct ready_namespaces *s = &p->ns;
    return s->pid_depth <= other->pid_depth &&
           !memcmp(s->init, other->init, s->pid_depth * sizeof(int32_t));
}

static int translate(lkd_task *t, uint64_t *word)
{
    struct lkd_proc *p = t->proc;
    int32_t id = (int32_t)*word;
    if (id == 0) return 0;
    if (id == 1) {
        *word = p->ns.init[p->ns.pid_depth - 1];
        return 0;
    }
    if (id < 0 || ready_ns_id(p, id) != id) return -LX_ESRCH;
    if (id == t->tid || id == p->pid) return 0;
    lkd_tid_info ti;
    lkd_proc_info pi;
    if (!lkd_tid_lookup(id, &ti)) id = ti.tgid;
    if (lkd_proc_lookup(id, &pi) || !ready_ns_visible(p, &pi.ns)) return -LX_ESRCH;
    return 0;
}

int ready_ns_request(lkd_task *t, lkd_sysreq *rq)
{
    const struct ready_namespaces *s = &t->proc->ns;
    if (s->net_owner) {
        // Only inherited IPC and local socket pairs in the restricted namespace.
        switch (rq->nr) {
        case LKD_NR_socket: case LKD_NR_bind: case LKD_NR_connect:
        case LKD_NR_listen: case LKD_NR_accept: case LKD_NR_accept4:
            return -LX_EACCES;
        }
    }
    if (!s->pid_depth) return 0;
    switch (rq->nr) {
    case LKD_NR_tgkill: case LKD_NR_rt_tgsigqueueinfo:
        if (translate(t, &rq->a[1])) return -LX_ESRCH;
        return translate(t, &rq->a[0]);
    case LKD_NR_kill: case LKD_NR_rt_sigqueueinfo:
        if ((int32_t)rq->a[0] <= 0) return -LX_EPERM;
        return translate(t, &rq->a[0]);
    case LKD_NR_tkill: case LKD_NR_getpgid: case LKD_NR_getsid:
    case LKD_NR_prlimit64: case LKD_NR_get_robust_list:
    case LKD_NR_sched_setaffinity: case LKD_NR_sched_getaffinity:
    case LKD_NR_sched_getparam: case LKD_NR_sched_setparam:
    case LKD_NR_sched_getscheduler: case LKD_NR_sched_setscheduler:
    case LKD_NR_sched_getattr: case LKD_NR_sched_setattr: case LKD_NR_sched_rr_get_interval:
        return translate(t, &rq->a[0]);
    case LKD_NR_setpgid: case LKD_NR_setsid: case LKD_NR_setpriority:
    case LKD_NR_kcmp: case LKD_NR_ioprio_set: case LKD_NR_pidfd_open: case LKD_NR_pidfd_send_signal:
    case LKD_NR_ptrace: case LKD_NR_process_vm_readv: case LKD_NR_process_vm_writev:
        return -LX_EPERM;
    case LKD_NR_getpriority: case LKD_NR_ioprio_get:
        if (rq->a[1]) return translate(t, &rq->a[1]);
        break;
    }
    return 0;
}
