/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Lend one exact page range of the owner to one verified child process.
 *
 * On Linux a driver's mmap handler installs the range in the client and
 * unmap_mapping_range() takes it back. Darwin has no public call that
 * removes a range from another live task. Ready therefore uses:
 *
 *   halt     SIGSTOP, confirmed by waitpid. No client instruction runs.
 *   destroy  SIGKILL and reap. The task's address space is gone.
 *   settle   The VM object's public reference count returned to the value
 *            recorded before the first grant. A named entry, a message in
 *            flight, a mapping inherited by a fork or a right moved to a
 *            third process each keep a reference, so none can be missed.
 *
 * The count belongs to the whole VM object. It is proof only when no
 * grant is outstanding: another live client could silently unmap its own
 * view and hide a surviving alias. rk_range_settled() enforces that, and
 * rk_range_bounded() is deliberately a weaker, separate observation.
 * A settled range says nothing about GPU work or DMA. Retire those first. */
#pragma once
#include <bsm/audit.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

enum { RK_RANGE_PAGE = 16384, RK_RUNS = 160 };
typedef struct { uint64_t address, bytes; } RKRun;
typedef enum { RK_RANGE_CLOSED, RK_RANGE_READY, RK_RANGE_UNCERTAIN } RKRangeState;
typedef struct {
    uint64_t address, bytes, object;
    unsigned baseline, outstanding;
    uint64_t granted, retired;
    RKRangeState state;
    /* One page that every client has as long as the owner lives. It never serves
     * anybody else, so a view that outlived its client only matters at the end. */
    bool common;
} RKRange;

/* Owner. One receive right per child. The child inherits a send right and
 * no global service name exists. Return 0 or a positive errno value. */
int rk_grants_open(mach_port_t *receive);
int rk_grants_inherit(posix_spawnattr_t *attr, mach_port_t receive);
void rk_grants_close(mach_port_t *receive);

/* The caller serializes every operation on a range. */
int rk_range_open(RKRange *range, const void *address, uint64_t bytes);
int rk_range_lend(RKRange *range, mach_port_t receive, const audit_token_t *peer,
                  uint64_t nonce, bool writable);
/* Lend part of memory the caller keeps track of itself. */
int rk_memory_lend(uint64_t address, uint64_t bytes, mach_port_t receive, const audit_token_t *peer,
                   uint64_t nonce, bool writable);
/* The same for separate runs, which the client sees as one range. */
int rk_runs_lend(const RKRun *runs, unsigned count, mach_port_t receive, const audit_token_t *peer,
                 uint64_t nonce, bool writable);
/* The two halves of a loan. The first waits for the client's request and checks who
 * asks: take it before any lock, so that a client which hangs holds nobody up. The
 * second never waits. It consumes the reply right, as does refusing. */
int rk_request_take(mach_port_t receive, const audit_token_t *peer, uint64_t nonce, mach_port_t *reply);
int rk_runs_answer(const RKRun *runs, unsigned count, mach_port_t *reply, uint64_t nonce, bool writable);
int rk_range_answer(RKRange *range, mach_port_t *reply, uint64_t nonce, bool writable);
void rk_request_refuse(mach_port_t *reply);
/* The one VM object behind a range, and the range's offset in it. */
bool rk_object_at(uint64_t address, uint64_t bytes, uint64_t *object, uint64_t *offset);
/* References to one object held outside this task: views of clients, entries in
 * flight, and a constant number in the kernel. The owner's own are counted in
 * its address space and left out, so its other mappings may come and go. */
bool rk_outside_references(const void *address, uint64_t object, unsigned *outside);
/* Every reference to the object of a view, wherever it is held. */
bool rk_object_references(const void *address, uint64_t object, unsigned *references);
/* Throw away requests that no loan will answer. */
void rk_grants_flush(mach_port_t receive);
/* The peer was destroyed, or returned the view (cooperative). */
void rk_range_retire(RKRange *range);
bool rk_range_bounded(const RKRange *range);
/* Sticky: a range that fails to settle never lends again. */
bool rk_range_settled(RKRange *range, unsigned milliseconds);
unsigned rk_range_references(const RKRange *range);
/* Revoke ordinary memory, even from a live client that never answers: put a
 * new zero object at the owner's address. Every old view, entry or inherited
 * alias keeps the abandoned object and can no longer reach the owner. The
 * caller has already retired all DMA and every other owner alias of the range.
 * Device memory has one physical home, so it is refused with ENOTSUP. */
int rk_range_replace(RKRange *range);

/* Only for an unreaped direct child, whose pid cannot be recycled. */
int rk_peer_halt(pid_t child, unsigned milliseconds);
int rk_peer_resume(pid_t child);
int rk_peer_destroy(pid_t child, int *status);
/* The same for any process of this user. The kernel compares the whole identity, pid
 * version included, so a number that was given to another process reaches nobody. */
static inline pid_t rk_member_pid(const audit_token_t *peer) { return (pid_t)peer->val[5]; }
int rk_member_halt(const audit_token_t *peer, unsigned milliseconds);
int rk_member_signal(const audit_token_t *peer, int number);

/* Child. Take the inherited right once, so no descendant receives it. */
mach_port_t rk_grants_adopt(void);
int rk_view_request(mach_port_t grants, uint64_t nonce, mach_port_t *reply);
int rk_view_receive(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void **view);
/* The same, put at a fixed address of the caller that it holds already (managed memory: the
 * page where the fault was). On failure the address holds an inaccessible mapping. */
int rk_view_receive_at(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void *at);
int rk_view_drop(void *view, uint64_t bytes);
/* A descendant of a program introduces itself with the right that its ancestor was
 * started with. Every copy of that process has it, and no other process can get it.
 * rk_grants_copy() leaves it there for the next one. The answer to rk_view_request()
 * is then not memory but a send right to the port of the descendant's own requests. */
mach_port_t rk_grants_copy(void);
int rk_right_answer(mach_port_t *reply, uint64_t nonce, mach_port_t right);
int rk_right_receive(mach_port_t *reply, uint64_t nonce, mach_port_t *right);
