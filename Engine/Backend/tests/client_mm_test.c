/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The real kernel's address spaces of client processes (Engine/Kernel/client-mm.patch,
 * asm/client_mm.h), without a GPU: a task leaves the shared mm for a client mm, maps and
 * touches memory there, gives it back through revocations and custody, and ends. After
 * that the shared mm, which every owner task and the owner's own driver use, has to work
 * as before: on the RTX 2080 Ti the end of a client mm once freed page tables the shared mm
 * still used, and the owner's next device failed (Docs/SHARED_LKL.md, "Memoria gestita").
 *
 * Four parts, each also alone with CLIENT_MM_ONLY=rounds|copyout|limit|revokers:
 *  rounds    the life above, four times, with a peer that answers each revocation after a while;
 *  copyout   the kernel writes into a read-only (copy-on-write) user page of the shared mm while
 *            another task holds its mmap lock and a third waits to write it;
 *  limit     the 65th scope with a cap of its own: refused, never without a cap;
 *  revokers  more tasks waiting for revocations at once than the kernel once had room for. */
#define LAB_CMDLINE "mem=256M loglevel=2 noirqdebug"
#include "../SharedLKL/Managed.h"
#include "lab_lkl.h"
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
extern void (*lkl_client_revoke)(void *cookie, unsigned long address, unsigned int sequence);
extern void (*lkl_client_late)(void *cookie, unsigned int sequence);

enum { PAGE = 65536, CLIENT_BYTES = 8 << 20, HOST_BYTES = 4 << 20 };
static const uint64_t client_base = UINT64_C(0x130000000); /* outside the host's window, as a Mac address */
static _Atomic unsigned revoked, late, kernel_bugs;
static _Atomic uint32_t last_sequence;

/* A client process as the kernel sees it: the cookie of its client mm. A thread of the test answers
 * its revocations after delay_ms, as the client's own thread would, and notes what was in custody. */
enum { PEERS = 128 };
typedef struct Peer {
    _Atomic long id;
    _Atomic uint32_t posted, answered;
    _Atomic uint64_t first_ns; /* of the oldest revocation not answered */
    unsigned delay_ms;
    _Atomic unsigned revocations, custody_seen, late;
} Peer;
static Peer *_Atomic peers[PEERS];
static _Atomic bool responder_stop;

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void peer_add(Peer *p)
{
    for (unsigned i = 0; i < PEERS; ++i) {
        Peer *none = NULL;
        if (atomic_compare_exchange_strong(&peers[i], &none, p)) return;
    }
    CHECK(!"room for a peer");
}
static void peer_remove(Peer *p)
{
    for (unsigned i = 0; i < PEERS; ++i) if (atomic_load(&peers[i]) == p) atomic_store(&peers[i], NULL);
}
static void *responder(void *unused)
{
    (void)unused;
    while (!atomic_load(&responder_stop)) {
        for (unsigned i = 0; i < PEERS; ++i) {
            Peer *p = atomic_load(&peers[i]);
            if (!p || !atomic_load(&p->id)) continue;
            const uint32_t posted = atomic_load(&p->posted);
            const uint64_t first = atomic_load(&p->first_ns);
            if (posted == atomic_load(&p->answered) || !first || now_ns() - first < p->delay_ms * 1000000ull) continue;
            long state[RK_CLIENT_PARAMS] = {atomic_load(&p->id), 0};
            if (!lkl_syscall(RK_SYSCALL_CLIENT_STATE, state) && state[4] > (long)atomic_load(&p->custody_seen))
                atomic_store(&p->custody_seen, (unsigned)state[4]);
            atomic_store(&p->first_ns, 0);
            atomic_store(&p->answered, posted);
            long ack[RK_CLIENT_PARAMS] = {atomic_load(&p->id), posted};
            (void)lkl_syscall(RK_SYSCALL_CLIENT_ACK, ack);
        }
        usleep(500);
    }
    return NULL;
}
static void (*native_print)(const char *, int);
extern void *vmalloc_noprof(unsigned long);
extern void vfree(const void *);

/* Kernel work on a Linux task with the CPU held, from its own page fault (as export_reserve_test.c). */
static void *(*ram_map)(void *, unsigned long, unsigned long, enum lkl_prot);
static _Thread_local void (*job)(void);
static void *hook(void *address, unsigned long offset, unsigned long bytes, enum lkl_prot protection)
{
    void (*now)(void) = job;
    job = NULL;
    if (now) now();
    return ram_map(address, offset, bytes, protection);
}
static void in_kernel(void (*work)(void))
{
    job = work;
    long view = (long)lkl_sys_mmap(NULL, PAGE, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    CHECK(view > 0 && !job && !lkl_sys_munmap(view, PAGE));
}
/* vmalloc'ed memory lives in the kernel's page tables, as module text does on the card. */
enum { KERNEL_BYTES = 1 << 20 };
static unsigned char *kernel_memory;
static void kernel_take(void) { kernel_memory = vmalloc_noprof(KERNEL_BYTES); }
static void kernel_give(void) { vfree(kernel_memory); kernel_memory = NULL; }
static void kernel_check(unsigned char value)
{
    for (unsigned i = 0; i < KERNEL_BYTES; i += 4096) CHECK(kernel_memory[i] == value);
}

/* The kernel's calls, with its locks held: notes only. */
static void on_revoke(void *cookie, unsigned long address, unsigned int sequence)
{
    Peer *p = cookie;
    CHECK(address >= client_base && address < client_base + CLIENT_BYTES && !(address % PAGE));
    atomic_fetch_add(&revoked, 1);
    atomic_fetch_add(&p->revocations, 1);
    atomic_store(&last_sequence, sequence);
    uint64_t none = 0;
    (void)atomic_compare_exchange_strong(&p->first_ns, &none, now_ns());
    atomic_store(&p->posted, sequence);
}
static void too_late(void *cookie, unsigned int sequence)
{
    (void)sequence;
    atomic_fetch_add(&late, 1);
    atomic_fetch_add(&((Peer *)cookie)->late, 1);
}

/* The kernel's own complaints (mm/debug.c, check_mm(): "BUG: non-zero pgtables_bytes ..."). */
static void print(const char *text, int length)
{
    if (memmem(text, (size_t)length, "BUG:", 4) || memmem(text, (size_t)length, "Bad page", 8)) atomic_fetch_add(&kernel_bugs, 1);
    if (native_print) native_print(text, length);
}

/* The shared mm: map, fill and read memory in the host's window, as the owner's driver does. */
static void host_memory(unsigned round)
{
    long at = (long)lkl_sys_mmap(NULL, HOST_BYTES, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    CHECK(at > 0 && (uint64_t)at >= LAB_USER && (uint64_t)at < LAB_KERNEL);
    volatile uint64_t *words = (void *)at;
    for (uint64_t i = 0; i < HOST_BYTES / 8; i += PAGE / 8) words[i] = i ^ round;
    for (uint64_t i = 0; i < HOST_BYTES / 8; i += PAGE / 8) CHECK(words[i] == (i ^ round));
    CHECK(!lkl_sys_munmap(at, HOST_BYTES));
}

/* What the kernel counts in page tables (/proc/meminfo, PageTables): a client mm gives back what it
 * took. A table freed without its destructor stays a page table for the allocator's next user, and
 * vm_insert_page() refuses such a page (on the card: the owner's next device, EAGAIN on its mmap). */
static long page_tables(void)
{
    char text[4096];
    long fd = lkl_sys_open("/proc/meminfo", LKL_O_RDONLY, 0), got = fd < 0 ? -1 : lkl_sys_read((unsigned)fd, text, sizeof(text) - 1);
    CHECK(fd >= 0 && got > 0 && !lkl_sys_close((unsigned)fd));
    text[got] = 0;
    const char *at = strstr(text, "PageTables:");
    CHECK(at);
    return strtol(at + 11, NULL, 10);
}

typedef struct {
    unsigned round;
    long id;
    uint64_t custody, posted;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool mapped, checked;
    Peer peer;
} Client;

/* The kernel's own mappings and the shared mm's: new ones, and the ones made before. */
static void around(unsigned round)
{
    unsigned char *kept = kernel_memory;
    in_kernel(kernel_take);
    CHECK(kernel_memory && kernel_memory != kept);
    memset(kernel_memory, 0x3c, KERNEL_BYTES);
    kernel_check(0x3c);
    in_kernel(kernel_give);
    kernel_memory = kept;
    kernel_check(0xc3);
    host_memory(round);
}
static void *client(void *context)
{
    Client *c = context;
    CHECK(!lkl_sys_new_thread_group_leader());
    long p[RK_CLIENT_PARAMS] = {77 + c->round, (long)(uintptr_t)&c->peer, 0};
    c->id = lkl_syscall(RK_SYSCALL_CLIENT_MM, p);
    CHECK(c->id > 0);
    atomic_store(&c->peer.id, c->id);
    long again[RK_CLIENT_PARAMS] = {77, (long)(uintptr_t)&c->peer, 0};
    CHECK(lkl_syscall(RK_SYSCALL_CLIENT_MM, again) == -LKL_EINVAL); /* once per task */
    /* Shared memory at a Mac address: PTEs only, nothing in the host. */
    long at = (long)lkl_sys_mmap((void *)client_base, CLIENT_BYTES, LKL_PROT_READ | LKL_PROT_WRITE,
                           LKL_MAP_SHARED | LKL_MAP_ANONYMOUS | LKL_MAP_FIXED | LKL_MAP_POPULATE, -1, 0);
    CHECK((uint64_t)at == client_base);
    /* While it lives, the kernel and the shared mm map and unmap as they like (main()). */
    pthread_mutex_lock(&c->lock);
    c->mapped = true;
    pthread_cond_broadcast(&c->changed);
    while (!c->checked) pthread_cond_wait(&c->changed, &c->lock);
    pthread_mutex_unlock(&c->lock);
    long page[RK_CLIENT_PARAMS] = {(long)client_base + PAGE};
    /* Not a page of a reserve of this scope: the kernel lends none. */
    CHECK(lkl_syscall(RK_SYSCALL_CLIENT_PAGE, page) == -LKL_EACCES);
    long none[RK_CLIENT_PARAMS] = {0};
    CHECK(!lkl_syscall(RK_SYSCALL_CLIENT_PAGE, none));
    /* Half of it goes: one revocation for each present page, each page in custody until answered,
     * and munmap returns only then: a revocation of a call that is no unmap_mapping_pages() is
     * waited for at the end of that call, not at some later one. */
    const unsigned before = atomic_load(&revoked);
    const uint64_t began = now_ns();
    CHECK(!lkl_sys_munmap((long)client_base, CLIENT_BYTES / 2));
    const uint64_t waited_ms = (now_ns() - began) / 1000000;
    CHECK(atomic_load(&revoked) - before == CLIENT_BYTES / 2 / PAGE);
    if (waited_ms < c->peer.delay_ms) fprintf(stderr, "CLIENT_MM munmap_waited_ms=%llu delay_ms=%u\n", waited_ms, c->peer.delay_ms);
    CHECK(waited_ms >= c->peer.delay_ms && atomic_load(&c->peer.custody_seen) == CLIENT_BYTES / 2 / PAGE);
    long state[RK_CLIENT_PARAMS] = {c->id, 0};
    CHECK(!lkl_syscall(RK_SYSCALL_CLIENT_STATE, state) && !state[4] && state[3] == state[2] && state[2] == atomic_load(&last_sequence));
    /* An answer beyond what was asked counts only up to it. */
    long ack[RK_CLIENT_PARAMS] = {c->id, state[2] + 1000};
    CHECK(!lkl_syscall(RK_SYSCALL_CLIENT_ACK, ack));
    CHECK(!lkl_syscall(RK_SYSCALL_CLIENT_STATE, state) && !state[4] && state[3] == state[2] && !state[5]);
    /* The other half stays: the end of the task takes it, with its page tables. */
    c->posted = (uint64_t)state[2];
    return NULL; /* the task ends with this thread, and the client mm with it */
}

/* --- copyout: a write of the kernel into a read-only user page, with the mmap lock contended ---------- */
static int shared_fd;
static void truncate_job(void)
{
    extern long do_sys_ftruncate(unsigned int fd, long long length, int small);
    CHECK(!do_sys_ftruncate((unsigned)shared_fd, 0, 0)); /* unmap_mapping_range(): the client's page goes */
}
/* Holds the shared mm's mmap lock (a page fault of MAP_POPULATE) while it sleeps, waiting for a client. */
static void *holder(void *unused) { (void)unused; in_kernel(truncate_job); return NULL; }
static void *writer(void *done)
{
    long at = (long)lkl_sys_mmap(NULL, PAGE, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS, -1, 0);
    CHECK(at > 0 && !lkl_sys_munmap(at, PAGE));
    atomic_store((_Atomic bool *)done, true);
    return NULL;
}
typedef struct { Peer peer; int fd; long id; _Atomic bool mapped, release; } FileClient;
static void *file_client(void *context)
{
    FileClient *c = context;
    CHECK(!lkl_sys_new_thread_group_leader());
    long p[RK_CLIENT_PARAMS] = {500 + c->fd, (long)(uintptr_t)&c->peer, 0};
    c->id = lkl_syscall(RK_SYSCALL_CLIENT_MM, p);
    CHECK(c->id > 0);
    atomic_store(&c->peer.id, c->id);
    long at = (long)lkl_sys_mmap((void *)client_base, PAGE, LKL_PROT_READ | LKL_PROT_WRITE,
                                 LKL_MAP_SHARED | LKL_MAP_FIXED | LKL_MAP_POPULATE, c->fd, 0);
    CHECK((uint64_t)at == client_base);
    atomic_store(&c->mapped, true);
    while (!atomic_load(&c->release)) usleep(1000);
    return NULL;
}
static int make_file(const char *name, unsigned char fill)
{
    int fd = (int)lkl_sys_open(name, LKL_O_RDWR | LKL_O_CREAT | LKL_O_TRUNC, 0600);
    unsigned char *data = malloc(PAGE);
    memset(data, fill, PAGE);
    CHECK(fd >= 0 && data && lkl_sys_write((unsigned)fd, (char *)data, PAGE) == PAGE);
    free(data);
    return fd;
}

static void copyout(void)
{
    /* A page of zeros, read-only in Linux (copy on write) and so on the host, in a writable VMA. */
    unsigned char *page = (void *)lkl_sys_mmap(NULL, PAGE, LKL_PROT_READ, LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    CHECK((long)page > 0 && !page[0] && !lkl_sys_mprotect((long)page, PAGE, LKL_PROT_READ | LKL_PROT_WRITE));
    const int data = make_file("/copyout-data", 0xa7);
    shared_fd = make_file("/copyout-shared", 0x11);
    FileClient c = {.peer = {.delay_ms = 80}, .fd = shared_fd};
    peer_add(&c.peer);
    pthread_t client_thread, holder_thread, writer_thread;
    CHECK(!pthread_create(&client_thread, NULL, file_client, &c));
    while (!atomic_load(&c.mapped)) usleep(1000);
    /* The holder truncates the file under the shared mm's mmap lock and sleeps until the client
     * answers (80 ms); meanwhile a writer queues for that lock, so a try fails. */
    CHECK(!pthread_create(&holder_thread, NULL, holder, NULL));
    while (!atomic_load(&c.peer.revocations)) usleep(500);
    _Atomic bool written = false;
    CHECK(!pthread_create(&writer_thread, NULL, writer, (void *)&written));
    usleep(10000);
    CHECK(!atomic_load(&written)); /* still waiting for the lock */
    /* read() writes into the read-only page: Linux's write fault first, after the lock is free. */
    CHECK(!lkl_sys_lseek((unsigned)data, 0, LKL_SEEK_SET));
    const uint64_t began = now_ns();
    CHECK(lkl_sys_read((unsigned)data, (char *)page, PAGE) == PAGE);
    const uint64_t waited_ms = (now_ns() - began) / 1000000;
    for (unsigned i = 0; i < PAGE; i += 4096) CHECK(page[i] == 0xa7);
    CHECK(!pthread_join(holder_thread, NULL) && !pthread_join(writer_thread, NULL) && atomic_load(&written));
    /* Where writing is not allowed at all, the copy fails instead of writing. */
    CHECK(!lkl_sys_mprotect((long)page, PAGE, LKL_PROT_READ));
    CHECK(!lkl_sys_lseek((unsigned)data, 0, LKL_SEEK_SET));
    CHECK(lkl_sys_read((unsigned)data, (char *)page, PAGE) == -LKL_EFAULT && page[0] == 0xa7);
    atomic_store(&c.release, true);
    CHECK(!pthread_join(client_thread, NULL));
    peer_remove(&c.peer);
    CHECK(!lkl_sys_munmap((long)page, PAGE) && !lkl_sys_close((unsigned)data) && !lkl_sys_close((unsigned)shared_fd));
    CHECK(!atomic_load(&c.peer.late));
    printf("CLIENT_MM copyout waited_ms=%llu ok=1\n", waited_ms);
}

/* --- limit: every scope that asks for a cap gets one, or no client mm ------------------------------- */
typedef struct { long id; unsigned index; _Atomic bool done, release; Peer peer; } Capped;
static void *capped(void *context)
{
    Capped *c = context;
    CHECK(!lkl_sys_new_thread_group_leader());
    long p[RK_CLIENT_PARAMS] = {1000 + c->index, (long)(uintptr_t)&c->peer, 4 << 20};
    c->id = lkl_syscall(RK_SYSCALL_CLIENT_MM, p);
    atomic_store(&c->done, true);
    while (!atomic_load(&c->release)) usleep(1000);
    return NULL;
}
static void limit(void)
{
    enum { MANY = 65 };
    static Capped c[MANY];
    pthread_t threads[MANY];
    for (unsigned i = 0; i < MANY; ++i) {
        c[i].index = i;
        CHECK(!pthread_create(&threads[i], NULL, capped, &c[i]));
        while (!atomic_load(&c[i].done)) usleep(200);
    }
    unsigned made = 0;
    for (unsigned i = 0; i < MANY; ++i) made += c[i].id > 0;
    if (made != MANY - 1 || c[MANY - 1].id != -LKL_ENOSPC) fprintf(stderr, "CLIENT_MM capped=%u last=%ld\n", made, c[MANY - 1].id);
    CHECK(made == MANY - 1 && c[MANY - 1].id == -LKL_ENOSPC);
    for (unsigned i = 0; i < MANY; ++i) { atomic_store(&c[i].release, true); CHECK(!pthread_join(threads[i], NULL)); }
    /* Their caps go with them: a new one fits again. */
    Capped one = {.index = MANY};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, capped, &one));
    while (!atomic_load(&one.done)) usleep(200);
    CHECK(one.id > 0);
    atomic_store(&one.release, true);
    CHECK(!pthread_join(thread, NULL));
    printf("CLIENT_MM limit capped=%u refused=1 ok=1\n", made);
}

/* --- revokers: more clients with a revocation not yet waited for than the kernel once noted -------- */
enum { REVOKERS = 48 }; /* the kernel once had room for 32 */
typedef struct { FileClient client; int other; uint64_t waited_ms; } Revoker;
static pthread_mutex_t revokers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t revokers_changed = PTHREAD_COND_INITIALIZER;
static unsigned revokers_unmapped;
/* Each client's task unmaps its page (a revocation outside unmap_mapping_pages()), all of them
 * before any goes on, then truncates a file nobody maps (its own unmap_mapping_pages()). Every
 * revocation has to be waited for, by one call or the other. */
static void *revoking_client(void *context)
{
    Revoker *r = context;
    FileClient *c = &r->client;
    CHECK(!lkl_sys_new_thread_group_leader());
    long p[RK_CLIENT_PARAMS] = {2000 + c->fd, (long)(uintptr_t)&c->peer, 0};
    c->id = lkl_syscall(RK_SYSCALL_CLIENT_MM, p);
    CHECK(c->id > 0);
    atomic_store(&c->peer.id, c->id);
    long at = (long)lkl_sys_mmap((void *)client_base, PAGE, LKL_PROT_READ | LKL_PROT_WRITE,
                                 LKL_MAP_SHARED | LKL_MAP_FIXED | LKL_MAP_POPULATE, c->fd, 0);
    CHECK((uint64_t)at == client_base);
    const uint64_t began = now_ns();
    CHECK(!lkl_sys_munmap(at, PAGE));
    pthread_mutex_lock(&revokers_lock);
    ++revokers_unmapped;
    pthread_cond_broadcast(&revokers_changed);
    while (revokers_unmapped < REVOKERS) pthread_cond_wait(&revokers_changed, &revokers_lock);
    pthread_mutex_unlock(&revokers_lock);
    CHECK(!lkl_sys_ftruncate((unsigned)r->other, 0));
    r->waited_ms = (now_ns() - began) / 1000000;
    return NULL;
}
static void revokers(void)
{
    static Revoker r[REVOKERS];
    pthread_t clients[REVOKERS];
    for (unsigned i = 0; i < REVOKERS; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "/revoker-%u", i);
        r[i].client = (FileClient){.peer = {.delay_ms = 60}, .fd = make_file(name, (unsigned char)i)};
        snprintf(name, sizeof(name), "/revoker-other-%u", i);
        r[i].other = make_file(name, 0);
        peer_add(&r[i].client.peer);
    }
    for (unsigned i = 0; i < REVOKERS; ++i) CHECK(!pthread_create(&clients[i], NULL, revoking_client, &r[i]));
    unsigned short_waits = 0, lates = 0, revocations = 0;
    for (unsigned i = 0; i < REVOKERS; ++i) {
        CHECK(!pthread_join(clients[i], NULL));
        short_waits += r[i].waited_ms < 50;
        lates += atomic_load(&r[i].client.peer.late);
        revocations += atomic_load(&r[i].client.peer.revocations);
        peer_remove(&r[i].client.peer);
        CHECK(!lkl_sys_close((unsigned)r[i].client.fd) && !lkl_sys_close((unsigned)r[i].other));
    }
    if (short_waits || lates || revocations != REVOKERS)
        fprintf(stderr, "CLIENT_MM revokers=%u revocations=%u not_waited=%u late=%u\n", REVOKERS, revocations, short_waits, lates);
    CHECK(!short_waits && !lates && revocations == REVOKERS);
    printf("CLIENT_MM revokers=%u all_waited=1 ok=1\n", REVOKERS);
}

static void rounds(void);
int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    native_print = lkl_host_ops.print;
    lkl_host_ops.print = print;
    lkl_client_revoke = on_revoke;
    lkl_client_late = too_late;
    CHECK(!kernel_up());
    CHECK(!lkl_sys_mkdir("/proc", 0555) || true);
    CHECK(!lkl_sys_mount("proc", "/proc", "proc", 0, NULL));
    ram_map = lkl_host_ops.shmem_mmap;
    lkl_host_ops.shmem_mmap = hook;
    pthread_t answering;
    CHECK(!pthread_create(&answering, NULL, responder, NULL));
    const char *only = getenv("CLIENT_MM_ONLY");
    if (!only || !strcmp(only, "rounds")) rounds();
    if (!only || !strcmp(only, "copyout")) copyout();
    if (!only || !strcmp(only, "limit")) limit();
    if (!only || !strcmp(only, "revokers")) revokers();
    atomic_store(&responder_stop, true);
    CHECK(!pthread_join(answering, NULL) && !atomic_load(&kernel_bugs) && !atomic_load(&late));
    printf("CLIENT_MM revoked=%u late=%u kernel_bugs=%u ok=1\n", atomic_load(&revoked), atomic_load(&late), atomic_load(&kernel_bugs));
    kernel_down();
    return 0;
}

static void rounds(void)
{
    /* Kernel page tables in use before any client mm exists, below the host's window. */
    in_kernel(kernel_take);
    CHECK(kernel_memory);
    memset(kernel_memory, 0xc3, KERNEL_BYTES);
    host_memory(0);
    long held = (long)lkl_sys_mmap(NULL, HOST_BYTES, LKL_PROT_READ | LKL_PROT_WRITE, LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    CHECK(held > 0);
    memset((void *)held, 0x5a, HOST_BYTES); /* kept across every client mm below */
    for (unsigned round = 0; round < 4; ++round) {
        const long tables = page_tables();
        Client c = {.round = round, .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .peer = {.delay_ms = 20}};
        peer_add(&c.peer);
        pthread_t thread;
        CHECK(!pthread_create(&thread, NULL, client, &c));
        pthread_mutex_lock(&c.lock);
        while (!c.mapped) pthread_cond_wait(&c.changed, &c.lock);
        pthread_mutex_unlock(&c.lock);
        around(round + 10); /* with a client mm alive */
        pthread_mutex_lock(&c.lock);
        c.checked = true;
        pthread_cond_broadcast(&c.changed);
        pthread_mutex_unlock(&c.lock);
        CHECK(!pthread_join(thread, NULL));
        peer_remove(&c.peer);
        /* What the host's own tasks map before and after is untouched. */
        for (uint64_t i = 0; i < HOST_BYTES; i += PAGE / 4) CHECK(((volatile unsigned char *)held)[i] == 0x5a);
        around(round + 1); /* and after it ended */
        long now = page_tables();
        for (unsigned wait = 0; now != tables && wait < 100; ++wait) { usleep(1000); host_memory(round + 100); now = page_tables(); }
        if (now != tables) fprintf(stderr, "CLIENT_MM page_tables_kb before=%ld after=%ld\n", tables, now);
        CHECK(now == tables);
        long gone[RK_CLIENT_PARAMS] = {c.id, 0};
        CHECK(lkl_syscall(RK_SYSCALL_CLIENT_STATE, gone) == -LKL_ESRCH); /* the client mm is gone */
        CHECK(!atomic_load(&kernel_bugs));
    }
    CHECK(!lkl_sys_munmap(held, HOST_BYTES));
    in_kernel(kernel_give);
    printf("CLIENT_MM rounds=4 ok=1\n");
}
