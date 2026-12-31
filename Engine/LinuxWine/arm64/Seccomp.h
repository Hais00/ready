// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <lkd/lkd.h>

struct lkd_proc;
struct ready_filter;
#ifdef __cplusplus
extern "C" {
#endif
void ready_seccomp_register(void);
void ready_seccomp_inherit(struct lkd_proc* child, const struct lkd_proc* parent);
void ready_seccomp_release(struct lkd_proc* proc);
unsigned ready_seccomp_count(const struct lkd_proc* proc);
int ready_seccomp_install(lkd_task* task, unsigned flags, uint64_t program);
int ready_seccomp_check(lkd_task* task, uint64_t nr, uint64_t pc, const uint64_t args[6], int64_t* result);
#ifdef __cplusplus
}
#endif
