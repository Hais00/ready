/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The owner's side of Managed.h: CUDA's managed memory in a client.
 *
 * A second Linux task of the client holds a Linux address space of its own (a
 * client mm). It maps the client's UVM file where libcuda mapped it in the
 * client, resolves the client's CPU faults with Linux's fault path, and makes
 * the UVM calls of managed memory. The worker hands it each job and waits: the
 * client's requests stay in order, and none of them reaches another client.
 *
 * The kernel calls managed_revoke() when it clears one of those PTEs, with its
 * own locks held: it only writes to the client's revocation page and wakes it.
 * A thread of the owner (managed_pump) brings the client's acknowledgement
 * back to the kernel, which keeps the page in custody until then. When the
 * client is too slow, the kernel calls managed_late() and the owner ends that
 * client, as a Linux process would die of a fault it could not take. */
#include "Managed.h"
#include <lkl/linux/mman.h>
#include <os/os_sync_wait_on_address.h>
#include <signal.h>

typedef struct ManagedFile { uint64_t id; int fd; struct ManagedFile *next; } ManagedFile;
typedef struct Managed {
    pthread_t task, pump;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int (*job)(struct Managed *, void *);
    void *argument;
    int result;
    bool started, stop, broken;
    _Atomic bool pump_stop;
    int worker;      /* the worker's Linux process, whose files this task copies */
    unsigned user;   /* the client's Linux user, the same as the worker's */
    uint32_t scope;
    uint64_t limit;
    long id;         /* the kernel's name of the client mm */
    RKRevokePage *page;
    audit_token_t peer;
    mach_port_t grants;
    _Atomic uint32_t posted, late;
    _Atomic uint64_t revoked, acks, spurious;
    uint64_t faults, lent, refused, calls, mapped, charged;
    ManagedFile *files;
} Managed;

/* With the kernel's page table lock held: no lock, no allocation, no Linux. */
static void managed_revoke(void *cookie, unsigned long address, unsigned int sequence)
{
    Managed *m = cookie;
    RKRevokePage *p = m->page;
    const unsigned at = sequence % RK_REVOKE_ENTRIES;
    atomic_store_explicit(&p->entry[at].address, address, memory_order_relaxed);
    atomic_store_explicit(&p->entry[at].sequence, sequence, memory_order_release);
    atomic_store_explicit(&p->posted, sequence, memory_order_release);
    atomic_store_explicit(&m->posted, sequence, memory_order_release);
    atomic_fetch_add_explicit(&m->revoked, 1, memory_order_relaxed);
    (void)os_sync_wake_by_address_all(&p->posted, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
}

/* The client did not drop a view in time, or too slowly too often. Its pages
 * stay in custody; it ends here, as a process that cannot take its fault. */
static void managed_late(void *cookie, unsigned int sequence)
{
    Managed *m = cookie;
    (void)sequence;
    if (atomic_exchange(&m->late, 1)) return;
    (void)rk_member_signal(&m->peer, SIGKILL);
}

/* Acknowledgements, from the client's page to the kernel. Only a value between
 * what was last told and what was asked goes on: the kernel is entered only for
 * real progress, whatever the client writes there. */
static void *managed_pump(void *context)
{
    Managed *m = context;
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint32_t told = 0;
    unsigned idle = 0;
    while (!atomic_load(&m->pump_stop)) {
        const uint32_t now = atomic_load_explicit(&m->page->acked, memory_order_acquire);
        const uint32_t asked = atomic_load_explicit(&m->posted, memory_order_acquire);
        if (now != told && (int32_t)(now - told) > 0 && (int32_t)(asked - now) >= 0) {
            long p[RK_CLIENT_PARAMS] = {m->id, now};
            (void)lkl_syscall(RK_SYSCALL_CLIENT_ACK, p);
            told = now;
            atomic_fetch_add_explicit(&m->acks, 1, memory_order_relaxed);
            idle = 0;
            continue;
        }
        if (now != told && ++idle > 64) { /* a client that writes nonsense waits for itself */
            atomic_fetch_add_explicit(&m->spurious, 1, memory_order_relaxed);
            const struct timespec pause = {0, 1000000};
            (void)nanosleep(&pause, NULL);
        }
        (void)os_sync_wait_on_address_with_timeout(&m->page->acked, now, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                   OS_CLOCK_MACH_ABSOLUTE_TIME, 100000000);
    }
    return NULL;
}

/* The client's second Linux task: same user, its own address space. */
static void *managed_task(void *context)
{
    Managed *m = context;
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    int pid, uid;
    int rc = rk_enter_task(&pid, &uid);
    if (!rc) {
        long p[RK_CLIENT_PARAMS] = {m->scope, (long)(uintptr_t)m, (long)m->limit};
        const long id = lkl_syscall(RK_SYSCALL_CLIENT_MM, p);
        if (id < 0) rc = (int)id;
        else m->id = id;
    }
    /* As the worker: an ordinary user, root kept only to copy the client's files. */
    if (!rc) rc = (int)lkl_sys_setgroups(0, NULL);
    if (!rc) rc = (int)lkl_sys_setresgid(m->user, m->user, m->user);
    if (!rc) rc = (int)lkl_sys_setresuid(m->user, m->user, 0);
    pthread_mutex_lock(&m->lock);
    m->started = true;
    m->result = rc;
    pthread_cond_broadcast(&m->changed);
    while (!rc && !m->stop) {
        if (!m->job) { pthread_cond_wait(&m->changed, &m->lock); continue; }
        int (*job)(Managed *, void *) = m->job;
        void *argument = m->argument;
        pthread_mutex_unlock(&m->lock);
        const int result = job(m, argument);
        pthread_mutex_lock(&m->lock);
        m->result = result;
        m->job = NULL;
        pthread_cond_broadcast(&m->changed);
    }
    for (ManagedFile *f = m->files; f; f = f->next) (void)lkl_sys_close((unsigned)f->fd);
    pthread_mutex_unlock(&m->lock);
    return NULL; /* the task ends with this thread, and the client mm with it */
}

static int managed_run(Managed *m, int (*job)(Managed *, void *), void *argument)
{
    pthread_mutex_lock(&m->lock);
    m->job = job;
    m->argument = argument;
    pthread_cond_broadcast(&m->changed);
    while (m->job) pthread_cond_wait(&m->changed, &m->lock);
    const int result = m->result;
    pthread_mutex_unlock(&m->lock);
    return result;
}

typedef struct { uint64_t id; int fd; } ManagedFetch;
static int managed_fetch_job(Managed *m, void *argument)
{
    ManagedFetch *f = argument;
    int stuck = 0;
    const int fd = rk_fetch_file(m->worker, f->fd, m->user, &stuck);
    if (stuck) m->broken = true;
    if (fd < 0) return fd;
    ManagedFile *file = calloc(1, sizeof(*file));
    if (!file) { (void)lkl_sys_close((unsigned)fd); return -LKL_ENOMEM; }
    *file = (ManagedFile){f->id, fd, m->files};
    m->files = file;
    return fd;
}

/* This client's UVM file as the managed task holds it. */
static int managed_fd(Managed *m, const File *f)
{
    for (ManagedFile *file = m->files; file; file = file->next) if (file->id == f->id) return file->fd;
    ManagedFetch fetch = {f->id, f->fd};
    return m->broken ? -LKL_EPERM : managed_run(m, managed_fetch_job, &fetch);
}

static int managed_close_job(Managed *m, void *argument)
{
    const uint64_t id = *(const uint64_t *)argument;
    for (ManagedFile **cur = &m->files; *cur; cur = &(*cur)->next) {
        ManagedFile *file = *cur;
        if (file->id != id) continue;
        *cur = file->next;
        (void)lkl_sys_close((unsigned)file->fd);
        free(file);
        break;
    }
    return 0;
}

typedef struct { uint64_t base, length; int fd; } ManagedMap;
static int managed_map_job(Managed *m, void *argument)
{
    (void)m;
    const ManagedMap *p = argument;
    if (p->fd < 0) return lkl_sys_munmap((long)p->base, p->length) ? -LKL_EINVAL : 0;
    /* UVM wants the address as the offset, in the kernel's pages. */
    const long at = lkl_sys_mmap_pgoff((long)p->base, p->length, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_SHARED | LKL_MAP_FIXED,
                                       p->fd, (long)(p->base / RK_MANAGED_PAGE));
    if (at < 0 && at >= -4095) return (int)at;
    return (uint64_t)at == p->base ? 0 : -LKL_EFAULT;
}

/* One CPU fault of the client: Linux's fault path in the client mm, then a
 * loan of exactly that page, held by the kernel until it is lent. */
static int managed_fault_job(Managed *m, void *argument)
{
    RKManagedFault *q = argument;
    long p[RK_CLIENT_PARAMS] = {(long)q->address, q->write ? 1 : 0};
    long rc = lkl_syscall(RK_SYSCALL_USER_FAULT, p);
    for (unsigned wait = 0; rc == -LKL_EAGAIN && wait < 200; ++wait) {
        const struct timespec pause = {0, 10 * 1000 * 1000};
        (void)nanosleep(&pause, NULL);
        rc = lkl_syscall(RK_SYSCALL_USER_FAULT, p);
    }
    if (rc < 0) return (int)rc;
    long page[RK_CLIENT_PARAMS] = {(long)q->address};
    rc = lkl_syscall(RK_SYSCALL_CLIENT_PAGE, page);
    const uint64_t at = (uint64_t)page[1];
    if (!rc && (!rk_export_contains(at, RK_MANAGED_PAGE) || (q->write && !page[2]))) rc = -LKL_EACCES;
    if (!rc && rk_memory_lend(at, RK_MANAGED_PAGE, m->grants, &m->peer, q->nonce, page[2] != 0)) rc = -LKL_EACCES;
    if (!rc) {
        q->writable = page[2] != 0;
        q->sequence = (uint32_t)page[3];
    }
    long release[RK_CLIENT_PARAMS] = {0};
    (void)lkl_syscall(RK_SYSCALL_CLIENT_PAGE, release);
    return (int)rc;
}

typedef struct { RKManaged call; int fd; uint32_t status; } ManagedCall;
static int managed_call_job(Managed *m, void *argument)
{
    (void)m;
    ManagedCall *c = argument;
    RKManaged *p = &c->call;
    NvProcessorUuid uuid;
    memcpy(&uuid, p->uuid, sizeof(uuid));
    int rc;
#define MANAGED_IOCTL(command, record) ({ rc = (int)lkl_sys_ioctl((unsigned)c->fd, command, (uintptr_t)&(record)); c->status = (record).rmStatus; })
    switch (p->command) {
    case RK_MANAGED_MIGRATE: {
        UVM_MIGRATE_PARAMS q = {.base = p->base, .length = p->length, .destinationUuid = uuid, .flags = (NvU32)p->flags,
                                .semaphoreAddress = p->semaphore, .semaphorePayload = p->payload, .cpuNumaNode = p->numa};
        MANAGED_IOCTL(UVM_MIGRATE, q);
        p->start = q.userSpaceStart;
        p->extent = q.userSpaceLength;
        break;
    }
    case RK_MANAGED_PREFER: {
        UVM_SET_PREFERRED_LOCATION_PARAMS q = {.requestedBase = p->base, .length = p->length, .preferredLocation = uuid,
                                               .preferredCpuNumaNode = p->numa};
        MANAGED_IOCTL(UVM_SET_PREFERRED_LOCATION, q);
        break;
    }
    case RK_MANAGED_UNPREFER: {
        UVM_UNSET_PREFERRED_LOCATION_PARAMS q = {.requestedBase = p->base, .length = p->length};
        MANAGED_IOCTL(UVM_UNSET_PREFERRED_LOCATION, q);
        break;
    }
    case RK_MANAGED_ACCESSED_BY: case RK_MANAGED_NOT_ACCESSED_BY: {
        UVM_SET_ACCESSED_BY_PARAMS q = {.requestedBase = p->base, .length = p->length, .accessedByUuid = uuid};
        if (p->command == RK_MANAGED_ACCESSED_BY) MANAGED_IOCTL(UVM_SET_ACCESSED_BY, q);
        else MANAGED_IOCTL(UVM_UNSET_ACCESSED_BY, q);
        break;
    }
    case RK_MANAGED_DUPLICATE: case RK_MANAGED_NOT_DUPLICATE: {
        UVM_ENABLE_READ_DUPLICATION_PARAMS q = {.requestedBase = p->base, .length = p->length};
        if (p->command == RK_MANAGED_DUPLICATE) MANAGED_IOCTL(UVM_ENABLE_READ_DUPLICATION, q);
        else MANAGED_IOCTL(UVM_DISABLE_READ_DUPLICATION, q);
        break;
    }
    case RK_MANAGED_POPULATE: {
        UVM_POPULATE_PAGEABLE_PARAMS q = {.base = p->base, .length = p->length, .flags = (NvU32)p->flags};
        MANAGED_IOCTL(UVM_POPULATE_PAGEABLE, q);
        break;
    }
    case RK_MANAGED_DISCARD: {
        UVM_DISCARD_PARAMS q = {.base = p->base, .length = p->length, .flags = p->flags};
        MANAGED_IOCTL(UVM_DISCARD, q);
        break;
    }
    default: return -LKL_EOPNOTSUPP;
    }
#undef MANAGED_IOCTL
    return rc;
}

static int managed_state_job(Managed *m, void *argument)
{
    long *p = argument;
    p[0] = m->id;
    return (int)lkl_syscall(RK_SYSCALL_CLIENT_STATE, p);
}

/* What the client's reserve holds now, in this client's count of the Mac's memory. */
static void managed_charge(Session *s, Managed *m)
{
    long p[RK_CLIENT_PARAMS] = {0, 0};
    if (managed_run(m, managed_state_job, p)) return;
    const uint64_t now = (uint64_t)p[8];
    RKControl *w = s->worker;
    if (now >= m->charged) w->dma_bytes += now - m->charged;
    else w->dma_bytes -= m->charged - now;
    m->charged = now;
    if (w->dma_bytes > w->dma_peak) w->dma_peak = w->dma_bytes;
}

static uint32_t managed_scope(const Session *s)
{
    uint32_t scope = 0;
    for (int i = 0; i < s->scope_bytes; ++i) scope = scope * 10 + (uint32_t)(s->scope[i] - '0');
    return scope;
}

static void managed_end(Session *s);
/* RK_UVM_REVOKES: the page of revocations, and the client's own address space. */
static int managed_start(Session *s, Reply *out)
{
    uint64_t nonce;
    memcpy(&nonce, s->worker->stage, sizeof(nonce));
    const char *cap = getenv("READY_MANAGED_LIMIT_MB");
    const uint64_t limit = cap && atoi(cap) > 0 && atoi(cap) <= 2048 ? (uint64_t)atoi(cap) << 20 : RK_MANAGED_LIMIT;
    /* Without the reserve nothing could be lent, and nothing taken back. */
    if (s->managed || !s->worker->reserve || s->sealed || !s->scope_bytes || !nonce) {
        rk_grants_flush(s->worker->grants);
        return s->managed ? -LKL_EBUSY : -LKL_EACCES;
    }
    Managed *m = calloc(1, sizeof(*m));
    mach_vm_address_t page = 0;
    if (!m || mach_vm_allocate(mach_task_self(), &page, RK_REVOKE_BYTES, VM_FLAGS_ANYWHERE)) {
        free(m);
        rk_grants_flush(s->worker->grants);
        return -LKL_ENOMEM;
    }
    *m = (Managed){.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .worker = s->worker->task,
                   .user = s->worker->user, .scope = managed_scope(s), .limit = limit, .page = (RKRevokePage *)page,
                   .peer = s->worker->peer, .grants = s->worker->grants};
    int rc = rk_memory_lend(page, RK_REVOKE_BYTES, m->grants, &m->peer, nonce, true) ? -LKL_EACCES : 0;
    if (!rc) rc = rk_client_hooks(managed_revoke, managed_late) ? -LKL_ENOSYS : 0;
    if (!rc && pthread_create(&m->task, NULL, managed_task, m)) rc = -LKL_EAGAIN;
    if (!rc) {
        pthread_mutex_lock(&m->lock);
        while (!m->started) pthread_cond_wait(&m->changed, &m->lock);
        rc = m->result;
        if (rc) m->stop = true;
        pthread_mutex_unlock(&m->lock);
        if (rc) pthread_join(m->task, NULL);
    }
    if (!rc && pthread_create(&m->pump, NULL, managed_pump, m)) {
        s->managed = m;
        managed_end(s); /* the task has a client mm already */
        return -LKL_EAGAIN;
    }
    fprintf(stderr, "RK_MANAGED_START id=%ld scope=%u limit=%llu status=%d\n", m->id, m->scope, m->limit, rc);
    if (rc) {
        rk_grants_flush(s->worker->grants);
        (void)mach_vm_deallocate(mach_task_self(), page, RK_REVOKE_BYTES);
        free(m);
        return rc;
    }
    s->managed = m;
    out->token = RK_REVOKE_BYTES;
    return 0;
}

static int managed_request(Session *s, File *f, const Request *r, Reply *out)
{
    /* As for every UVM request: on any other file the request does not exist, on a
     * UVM file one that is not right is refused. */
    if (f->node != UVM) return -LKL_EOPNOTSUPP;
    if (r->op > RK_UVM_MANAGED_CALL) return -LKL_EACCES;
    /* Asked on a UVM file that the client started, before its first managed range. */
    if (r->op == RK_UVM_REVOKES) return r->offset || r->length || !uvm_space(s, f) ? -LKL_EACCES : managed_start(s, out);
    Managed *m = s->managed;
    if (!m || !uvm_space(s, f) || atomic_load(&m->late)) return -LKL_EACCES;
    int rc = -LKL_EINVAL;
    switch (r->op) {
    case RK_UVM_MANAGED: case RK_UVM_MANAGED_OFF: {
        /* Whole kernel pages of the client's own address space. */
        if ((r->offset | r->length) & (RK_MANAGED_PAGE - 1) || !r->offset || !r->length || r->offset >> 47 ||
            r->length > (1ull << 47) - r->offset) return -LKL_EINVAL;
        ManagedMap map = {r->offset, r->length, r->op == RK_UVM_MANAGED ? managed_fd(m, f) : -1};
        if (r->op == RK_UVM_MANAGED && map.fd < 0) return map.fd;
        rc = managed_run(m, managed_map_job, &map);
        if (!rc && r->op == RK_UVM_MANAGED) m->mapped += r->length;
        fprintf(stderr, "RK_MANAGED_MAP on=%d bytes=%llu status=%d\n", r->op == RK_UVM_MANAGED, r->length, rc);
        break;
    }
    case RK_UVM_FAULT: {
        RKManagedFault q;
        memcpy(&q, s->worker->stage, sizeof(q));
        if (r->offset || r->length || (q.address & (RK_MANAGED_PAGE - 1)) || !q.address || q.address >> 47 || q.write > 1 ||
            !q.nonce || q.sequence || q.writable || q.pad) {
            rk_grants_flush(s->worker->grants);
            return -LKL_EINVAL;
        }
        ++m->faults;
        rc = managed_run(m, managed_fault_job, &q);
        if (rc) { ++m->refused; rk_grants_flush(s->worker->grants); }
        else ++m->lent;
        memcpy(s->worker->stage, &q, sizeof(q));
        if (rc || !(m->faults & 63)) managed_charge(s, m);
        if (rc) fprintf(stderr, "RK_MANAGED_FAULT_REFUSED write=%u status=%d\n", q.write, rc);
        break;
    }
    case RK_UVM_MANAGED_CALL: {
        ManagedCall call = {.fd = managed_fd(m, f)};
        memcpy(&call.call, s->worker->stage, sizeof(call.call));
        if (r->offset || r->length || !rk_managed_plain(&call.call)) return -LKL_EINVAL;
        if (call.fd < 0) return call.fd;
        ++m->calls;
        rc = managed_run(m, managed_call_job, &call);
        out->token = call.status;
        memcpy(s->worker->stage, &call.call, sizeof(call.call));
        if (rc || call.status) fprintf(stderr, "RK_MANAGED_CALL command=%u status=%d rm_status=%u\n", call.call.command, rc, call.status);
        managed_charge(s, m);
        break;
    }
    default: return -LKL_EOPNOTSUPP;
    }
    return rc;
}

/* The worker closes a UVM file: the managed task lets go of its copy too. The
 * managed ranges keep the file open, as VMAs do on Linux. */
static void managed_forget(Session *s, const File *f)
{
    Managed *m = s->managed;
    if (!m) return;
    uint64_t id = f->id;
    for (ManagedFile *file = m->files; file; file = file->next)
        if (file->id == id) { (void)managed_run(m, managed_close_job, &id); break; }
}

/* Before the UVM files close. The kernel forgets the owner's cookie first, so no
 * call reaches a freed one; what is still in custody goes when the client mm does. */
static void managed_end(Session *s)
{
    Managed *m = s->managed;
    if (!m) return;
    long state[RK_CLIENT_PARAMS] = {0, 1};
    const int detached = managed_run(m, managed_state_job, state);
    managed_charge(s, m);
    atomic_store(&m->pump_stop, true);
    (void)os_sync_wake_by_address_all(&m->page->acked, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
    pthread_join(m->pump, NULL);
    pthread_mutex_lock(&m->lock);
    m->stop = true;
    pthread_cond_broadcast(&m->changed);
    pthread_mutex_unlock(&m->lock);
    pthread_join(m->task, NULL);
    fprintf(stderr, "RK_MANAGED id=%ld detached=%d faults=%llu lent=%llu refused=%llu calls=%llu mapped=%llu revoked=%llu "
            "acks=%llu posted=%ld acked=%ld custody=%ld late=%ld longest_us=%ld slow_us=%ld bytes=%llu spurious=%llu\n",
            m->id, !detached, m->faults, m->lent, m->refused, m->calls, m->mapped, (uint64_t)m->revoked, (uint64_t)m->acks,
            state[2], state[3], state[4], state[5], state[6], state[7], m->charged, (uint64_t)m->spurious);
    s->worker->dma_bytes -= m->charged; /* the client mm and its pages are gone with the task */
    while (m->files) { ManagedFile *f = m->files; m->files = f->next; free(f); }
    /* A client that keeps its view keeps only this abandoned page. */
    (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)m->page, RK_REVOKE_BYTES);
    free(m);
    s->managed = NULL;
}
