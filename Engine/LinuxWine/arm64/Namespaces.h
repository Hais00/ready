// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <lkd/lkd.h>

// Scoped to a single LKD family. No Darwin credential or host privilege is
// associated with these capabilities. Only the two operations below consume them.
#define READY_CAP_CHROOT (1ull << 18)
#define READY_CAP_ADMIN (1ull << 21)
#define READY_NS_LIMIT 16
struct ready_namespaces {
    unsigned user_depth;
    int32_t user_owner;
    uint8_t uid_pending, gid_pending, groups_denied;
    int32_t net_owner;
    unsigned pid_depth;
    int32_t init[READY_NS_LIMIT];
};

struct lkd_proc;
int ready_ns_check(lkd_task *t, uint64_t flags);
void ready_ns_enter(struct lkd_proc *p, uint64_t flags);
int ready_ns_write(lkd_task *t, int kind, int pid, uint64_t addr, uint64_t size);
int ready_ns_request(lkd_task *t, lkd_sysreq *rq);
int32_t ready_ns_id(const struct lkd_proc *p, int32_t id);
int ready_ns_visible(const struct lkd_proc *p, const struct ready_namespaces *other);
