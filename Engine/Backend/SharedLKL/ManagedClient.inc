/* SPDX-License-Identifier: GPL-3.0-only
 * The client's side of Managed.h: libcuda's managed ranges in this process.
 * Included by UvmClient.inc.
 *
 * A managed range is inaccessible here until a page of it is touched. The fault
 * becomes RK_UVM_FAULT, the owner lends that page and it is put where the fault
 * was. A thread of this process takes pages away again when the owner asks
 * (RKRevokePage) and says so. Views are never inherited by a child.
 *
 * Two locks: `lock` for the owner's channel, as everywhere, and managed_lock for
 * the pages here. The revocation thread takes only the second, so the owner can
 * wait for it while this process waits for the owner. */
#include "Managed.h"
#include <os/os_sync_wait_on_address.h>
#include <signal.h>

typedef struct ManagedRange {
    uint64_t base, bytes, file;
    uint32_t *seen;  /* per page: the last revocation that named it */
    uint8_t *state;  /* per page: 0 nothing here, 1 read, 2 read and write */
    struct ManagedRange *next;
} ManagedRange;
static pthread_mutex_t managed_lock = PTHREAD_MUTEX_INITIALIZER;
static ManagedRange *managed_ranges;
static RKRevokePage *revokes;
static bool managed_silent; /* a test: a client that never answers (READY_MANAGED_TEST_SILENT) */
static _Atomic uint64_t managed_faults, managed_placed, managed_stale, managed_dropped;

static ManagedRange *managed_find(uint64_t address)
{
    for (ManagedRange *r = managed_ranges; r; r = r->next) if (address - r->base < r->bytes) return r;
    return NULL;
}

/* Nothing at that page any more, and no view a late answer could put back. */
static void managed_close_page(uint64_t address)
{
    mach_vm_address_t at = address;
    (void)mach_vm_map(mach_task_self(), &at, RK_MANAGED_PAGE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0, FALSE,
                      VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE);
}

/* Under managed_lock. */
static void managed_drop(uint64_t address, uint32_t sequence)
{
    ManagedRange *r = managed_find(address);
    if (!r) return;
    const uint64_t index = (address - r->base) / RK_MANAGED_PAGE;
    r->seen[index] = sequence;
    if (!r->state[index]) return;
    managed_close_page(r->base + index * RK_MANAGED_PAGE);
    r->state[index] = 0;
    ++managed_dropped;
}

/* More than the page could hold: every view goes. */
static void managed_drop_all(uint32_t sequence)
{
    for (ManagedRange *r = managed_ranges; r; r = r->next)
        for (uint64_t i = 0; i < r->bytes / RK_MANAGED_PAGE; ++i) managed_drop(r->base + i * RK_MANAGED_PAGE, sequence);
}

static void *managed_revoker(void *unused)
{
    (void)unused;
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint32_t done = 0;
    for (;;) {
        const uint32_t posted = atomic_load_explicit(&revokes->posted, memory_order_acquire);
        if (posted == done) {
            (void)os_sync_wait_on_address(&revokes->posted, done, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED);
            continue;
        }
        pthread_mutex_lock(&managed_lock);
        if (posted - done > RK_REVOKE_ENTRIES) managed_drop_all(posted);
        else for (uint32_t sequence = done + 1; sequence != posted + 1; ++sequence) {
            const unsigned at = sequence % RK_REVOKE_ENTRIES;
            const uint32_t written = atomic_load_explicit(&revokes->entry[at].sequence, memory_order_acquire);
            if (written != sequence) { managed_drop_all(posted); break; } /* overtaken while reading */
            managed_drop(atomic_load_explicit(&revokes->entry[at].address, memory_order_relaxed), sequence);
        }
        pthread_mutex_unlock(&managed_lock);
        done = posted;
        if (managed_silent) continue;
        atomic_store_explicit(&revokes->acked, done, memory_order_release);
        (void)os_sync_wake_by_address_all(&revokes->acked, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
    }
    return NULL;
}

/* One CPU fault in a managed range. True when the instruction can run again:
 * the page is here, or a newer revocation made the answer stale and the next
 * try asks again. */
static bool managed_fault(uint64_t address, bool writing)
{
    const uint64_t page = address & ~(uint64_t)(RK_MANAGED_PAGE - 1);
    pthread_mutex_lock(&managed_lock);
    ManagedRange *r = managed_find(page);
    const uint64_t index = r ? (page - r->base) / RK_MANAGED_PAGE : 0, file = r ? r->file : 0;
    const uint8_t state = r ? r->state[index] : 0;
    pthread_mutex_unlock(&managed_lock);
    if (!r) return false;
    if (state == 2 || (state == 1 && !writing)) return true; /* another thread was first */
    ++managed_faults;
    /* The channel's lock. Taken by this same thread, the fault came from this library
     * while it talks to the owner: libcuda never hands managed memory to its kernel calls. */
    if (pthread_mutex_lock(&lock)) {
        static const char line[] = "RK_MANAGED_FAULT_IN_CALL\n";
        (void)write(2, line, sizeof(line) - 1);
        return false;
    }
    RKManagedFault q = {.address = page, .write = writing};
    do { arc4random_buf(&q.nonce, sizeof(q.nonce)); } while (!q.nonce);
    mach_port_t reply = MACH_PORT_NULL;
    int rc = !service || getpid() != service->pid ? -LKL_EBADF : rk_view_request(service->grants, q.nonce, &reply) ? -LKL_EIO : 0;
    if (!rc) {
        memcpy(service->stage, &q, sizeof(q));
        rc = rk_call(service, RK_UVM_FAULT, file, 0, 0, NULL);
        if (!rc) memcpy(&q, service->stage, sizeof(q));
    }
    pthread_mutex_unlock(&lock);
    bool placed = false, stale = false;
    if (!rc) {
        pthread_mutex_lock(&managed_lock);
        r = managed_find(page);
        stale = !r || (int32_t)(r->seen[(page - r->base) / RK_MANAGED_PAGE] - q.sequence) > 0;
        if (!stale && !rk_view_receive_at(&reply, q.nonce, RK_MANAGED_PAGE, q.writable != 0, (void *)(uintptr_t)page)) {
            r->state[(page - r->base) / RK_MANAGED_PAGE] = q.writable ? 2 : 1;
            placed = true;
        }
        pthread_mutex_unlock(&managed_lock);
    }
    /* A stale answer is dropped with its port: its memory entries go with it. */
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (placed) ++managed_placed;
    if (stale) ++managed_stale;
    if (!placed && !stale) printf("RK_MANAGED_FAULT write=%d status=%d\n", writing, rc);
    return placed || stale;
}

/* For hosts that own the fault handlers (ready_linux_gpu_user_fault_v1) and for the handler below. */
bool rk_elf_managed_fault(int signal, siginfo_t *info, void *context)
{
    if ((signal != SIGSEGV && signal != SIGBUS) || !info || !revokes) return false;
    const ucontext_t *uc = context;
    const uint32_t esr = uc && uc->uc_mcontext ? uc->uc_mcontext->__es.__esr : 0;
    /* A data abort writes when WnR is set (ARM ARM, ISS of the data abort). */
    const bool data = esr >> 26 == 0x24 || esr >> 26 == 0x25;
    return managed_fault((uint64_t)(uintptr_t)info->si_addr, data && (esr >> 6 & 1));
}

static struct sigaction managed_previous[32];
static void managed_signal(int signal, siginfo_t *info, void *context)
{
    if (rk_elf_managed_fault(signal, info, context)) return;
    const struct sigaction *previous = &managed_previous[signal];
    if ((previous->sa_flags & SA_SIGINFO) && previous->sa_sigaction) previous->sa_sigaction(signal, info, context);
    else if (previous->sa_handler == SIG_DFL || previous->sa_handler == SIG_IGN) {
        (void)sigaction(signal, previous, NULL);
        (void)raise(signal);
    } else previous->sa_handler(signal);
}

/* Once per process, under `lock`, on the UVM file of the first managed range. */
static int managed_begin(LocalObject *obj)
{
    if (revokes) return 0;
    uint64_t nonce;
    do { arc4random_buf(&nonce, sizeof(nonce)); } while (!nonce);
    mach_port_t reply = MACH_PORT_NULL;
    void *page = NULL;
    memcpy(service->stage, &nonce, sizeof(nonce));
    int rc = rk_view_request(service->grants, nonce, &reply) ? -LKL_EIO : rk_call(service, RK_UVM_REVOKES, obj->id, 0, 0, NULL);
    if (!rc && rk_view_receive(&reply, nonce, RK_REVOKE_BYTES, true, &page)) rc = -LKL_EIO;
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    const char *silent = getenv("READY_MANAGED_TEST_SILENT");
    managed_silent = silent && *silent == '1';
    pthread_t thread;
    pthread_attr_t attributes;
    (void)pthread_attr_init(&attributes);
    (void)pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (!rc) {
        revokes = page;
        if (pthread_create(&thread, &attributes, managed_revoker, NULL)) { revokes = NULL; rc = -LKL_EAGAIN; }
    }
    (void)pthread_attr_destroy(&attributes);
    if (rc && page) (void)rk_view_drop(page, RK_REVOKE_BYTES);
    if (!rc) {
        struct sigaction action = {0};
        action.sa_sigaction = managed_signal;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&action.sa_mask);
        (void)sigaction(SIGSEGV, &action, &managed_previous[SIGSEGV]);
        (void)sigaction(SIGBUS, &action, &managed_previous[SIGBUS]);
    }
    printf("RK_MANAGED_BEGIN status=%d silent=%d\n", rc, managed_silent);
    return rc;
}

/* libcuda maps its UVM file at its own address, the address being the offset:
 * a managed range. Under `lock`; the address lies in memory these libraries hold. */
static bool managed_place(LocalObject *obj, void *address, uint64_t bytes, int64_t offset)
{
    const uint64_t base = (uint64_t)(uintptr_t)address;
    if ((uint64_t)offset != base || !base || ((base | bytes) & (RK_MANAGED_PAGE - 1)) || !bytes || bytes > UINT64_MAX - base ||
        bytes / RK_MANAGED_PAGE > UINT32_MAX) return false;
    ManagedRange *r = calloc(1, sizeof(*r));
    if (r) {
        r->seen = calloc(bytes / RK_MANAGED_PAGE, sizeof(*r->seen));
        r->state = calloc(bytes / RK_MANAGED_PAGE, 1);
    }
    int rc = !r || !r->seen || !r->state ? -LKL_ENOMEM : managed_begin(obj);
    if (!rc) {
        /* Nothing here until it is touched. */
        mach_vm_address_t at = base;
        if (mach_vm_map(mach_task_self(), &at, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0, FALSE,
                        VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE)) rc = -LKL_ENOMEM;
    }
    if (!rc) rc = rk_call(service, RK_UVM_MANAGED, obj->id, base, bytes, NULL);
    printf("RK_MANAGED_RANGE bytes=%llu status=%d\n", bytes, rc);
    if (rc) {
        if (r) { free(r->seen); free(r->state); free(r); }
        return false;
    }
    *r = (ManagedRange){base, bytes, obj->id, r->seen, r->state, NULL};
    pthread_mutex_lock(&managed_lock);
    r->next = managed_ranges;
    managed_ranges = r;
    pthread_mutex_unlock(&managed_lock);
    return true;
}

/* A part of this process's memory is unmapped or replaced: managed ranges there end,
 * here and in the owner. Pieces outside the change stay as they are. */
void rk_elf_unmapped(void *address, size_t bytes)
{
    const uint64_t begin = (uint64_t)(uintptr_t)address, end = begin + bytes;
    if (!revokes || end < begin) return;
    pthread_mutex_lock(&lock);
    for (;;) {
        pthread_mutex_lock(&managed_lock);
        ManagedRange **cur = &managed_ranges, *r = NULL;
        for (; *cur; cur = &(*cur)->next) if ((*cur)->base < end && begin < (*cur)->base + (*cur)->bytes) { r = *cur; break; }
        if (r) *cur = r->next;
        pthread_mutex_unlock(&managed_lock);
        if (!r) break;
        const uint64_t from = begin > r->base ? begin : r->base, to = end < r->base + r->bytes ? end : r->base + r->bytes;
        const uint64_t first = from & ~(uint64_t)(RK_MANAGED_PAGE - 1), last = (to + RK_MANAGED_PAGE - 1) & ~(uint64_t)(RK_MANAGED_PAGE - 1);
        const int rc = service && getpid() == service->pid ? rk_call(service, RK_UVM_MANAGED_OFF, r->file, first, last - first, NULL) : -LKL_EBADF;
        printf("RK_MANAGED_RANGE_END bytes=%llu status=%d\n", last - first, rc);
        /* What is left on either side stays a managed range of its own. */
        pthread_mutex_lock(&managed_lock);
        for (int side = 0; side < 2; ++side) {
            const uint64_t a = side ? last : r->base, b = side ? r->base + r->bytes : first;
            if (b <= a) continue;
            ManagedRange *part = calloc(1, sizeof(*part));
            const uint64_t pages = (b - a) / RK_MANAGED_PAGE, skip = (a - r->base) / RK_MANAGED_PAGE;
            if (part) { part->seen = malloc(pages * sizeof(*part->seen)); part->state = malloc(pages); }
            if (!part || !part->seen || !part->state) {
                if (part) { free(part->seen); free(part->state); free(part); }
                for (uint64_t i = 0; i < pages; ++i) if (r->state[skip + i]) managed_close_page(a + i * RK_MANAGED_PAGE);
                continue; /* no fault there will be answered: the process gets the host's signal */
            }
            memcpy(part->seen, r->seen + skip, pages * sizeof(*part->seen));
            memcpy(part->state, r->state + skip, pages);
            *part = (ManagedRange){a, b - a, r->file, part->seen, part->state, managed_ranges};
            managed_ranges = part;
        }
        pthread_mutex_unlock(&managed_lock);
        free(r->seen);
        free(r->state);
        free(r);
    }
    pthread_mutex_unlock(&lock);
}

/* The UVM calls of managed memory. Before the first managed range there is none
 * of it here, and the answer is the one a client got before (NV_ERR_NOT_SUPPORTED). */
static int managed_call(LocalObject *obj, RKManaged *p, uint32_t *status)
{
    *status = NV_ERR_NOT_SUPPORTED;
    if (!revokes) return 0;
    /* libcuda's asynchronous prefetch names a semaphore of its pool, released when the pages
     * are there. Here a pool is the client's RM memory in an external range (uvm_pool() in
     * NVUvm.inc), which UVM_MIGRATE does not take: the migration runs to its end in the
     * owner, then this process releases the semaphore, at the address where it sees the pool. */
    volatile uint32_t *semaphore = NULL;
    const uint32_t payload = p->payload;
    if (p->command == RK_MANAGED_MIGRATE && p->semaphore) {
        for (const UvmView *pool = uvm_placed; pool && !semaphore; pool = pool->next)
            if (p->semaphore - pool->base <= pool->bytes - sizeof(uint32_t) && !(p->semaphore & 3))
                semaphore = (volatile uint32_t *)(uintptr_t)p->semaphore;
        if (!semaphore) { *status = NV_ERR_INVALID_ADDRESS; return 0; } /* UVM's answer for no pool there */
        p->semaphore = 0;
        p->payload = 0;
        p->flags &= ~(uint64_t)UVM_MIGRATE_FLAG_ASYNC;
    }
    uint64_t out = 0;
    memcpy(service->stage, p, sizeof(*p));
    const int rc = rk_call(service, RK_UVM_MANAGED_CALL, obj->id, 0, 0, &out);
    if (!rc) memcpy(p, service->stage, sizeof(*p));
    *status = (uint32_t)out;
    if (!rc && !*status && semaphore) __atomic_store_n(semaphore, payload, __ATOMIC_RELEASE);
    printf("RK_MANAGED_CALL command=%u status=%d rm_status=%u semaphore=%d\n", p->command, rc, *status, semaphore != NULL);
    return rc;
}

/* Counters, at the end of the process. */
void rk_elf_managed_summary(void)
{
    if (revokes)
        printf("RK_MANAGED_CLIENT faults=%llu placed=%llu stale=%llu dropped=%llu acked=%u\n", (uint64_t)managed_faults,
               (uint64_t)managed_placed, (uint64_t)managed_stale, (uint64_t)managed_dropped,
               atomic_load(&revokes->acked));
}
