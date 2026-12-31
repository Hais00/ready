// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_IPC_RESOURCES_H
#define READY_IPC_RESOURCES_H
#include <stdint.h>
#include <stddef.h>

/* Accounting only: no Steam API, process control, filesystem or kernel calls.
 * Callers serialize all access and authenticate sender UID/audit PID/version,
 * namespace and operation before admission. Names are original POSIX names;
 * callbacks apply the caller's namespace mapping exactly once. */
#define READY_IPC_RESOURCE_MAX_NAMES 2048u
#define READY_IPC_RESOURCE_MAX_IDENTITIES 8192u
#define READY_IPC_RESOURCE_MAX_NAME_BYTES 31u
#ifndef READY_IPC_RESOURCE_MAX_REFCOUNT
#define READY_IPC_RESOURCE_MAX_REFCOUNT UINT32_MAX
#endif
typedef enum { READY_IPC_RESOURCE_SEMAPHORE=1, READY_IPC_RESOURCE_SHARED_MEMORY=2 } ReadyIPCResourceKind;
typedef struct ReadyIPCResources ReadyIPCResources;
typedef struct {
  void *context;
  /* 1 alive, 0 conclusively dead/different incarnation, -1 unknown. */
  int (*alive)(void *, uint32_t pid, uint64_t pidversion);
  /* errno-style: 0 or ENOENT means removed/already absent. No name logging. */
  int (*unlink_resource)(void *, ReadyIPCResourceKind, const char *original_name);
  /* errno-style; ENOENT also succeeds (there is no lock left to release). */
  int (*post_semaphore)(void *, const char *original_name);
} ReadyIPCResourcesCallbacks;
typedef struct {
  size_t resources, semaphore_resources, shared_memory_resources;
  size_t identities, claimed_locks, pending_posts, pending_unlinks;
  uint64_t references;
} ReadyIPCResourcesStats;

ReadyIPCResources *ready_ipc_resources_create(const ReadyIPCResourcesCallbacks *);
/* Frees bookkeeping only; never unlinks live resources. Retry metadata is lost:
 * caller must resolve pending cleanup or retire its owned namespace first. */
void ready_ipc_resources_destroy(ReadyIPCResources *);
/* Measured operations: 1/2 register, 3/4 release, 10/11 claim/unclaim, 5 sweep.
 * 5 ignores PID/name; no op15 or arbitrary forced-PID operation is exposed.
 * All other operations return EINVAL. Regular operations require PID/version>0,
 * slash-prefixed ASCII POSIX names <=31 bytes, without controls/whitespace.
 * Returns errno-style. Unknown release never creates/unlinks anything.
 * A cleanup callback error is returned but its metadata remains retryable.
 * Registration still records the new reference when preliminary cleanup fails:
 * resource packets precede real opens and must not lose a newly admitted user.
 * sweep/expire report persistent callback errors; stats show pending work. */
int ready_ipc_resources_receive(ReadyIPCResources *, uint32_t operation,
                                uint32_t pid, uint64_t pidversion, const char *name);
/* Only caller-verified NOTE_EXIT for this exact incarnation may call expire.
 * It removes only that incarnation; it does not kill or unregister a game. */
int ready_ipc_resources_expire(ReadyIPCResources *, uint32_t pid, uint64_t pidversion);
int ready_ipc_resources_sweep(ReadyIPCResources *);
void ready_ipc_resources_stats(const ReadyIPCResources *, ReadyIPCResourcesStats *);
#endif
