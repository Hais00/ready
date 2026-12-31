/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The real kernel allocator with an exportable reserve. No PCI and no GPU. */
#define LAB_CMDLINE "mem=256M lkl_export=8M loglevel=0 noirqdebug"
#include "../SharedLKL/ExportReserve.h"
#include <mach/mach_vm.h>
#include "lab_lkl.h"
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
/* include/linux/gfp_types.h of the pinned kernel. */
enum { HIGHMEM = 1 << 1, IO = 1 << 6, FS = 1 << 7, ZERO = 1 << 8, RECLAIM = 3 << 10, NOWARN = 1 << 13, MAYFAIL = 1 << 14,
       NORETRY = 1 << 16, COMP = 1 << 18, NOMEMALLOC = 1 << 19, HARDWALL = 1 << 20, THISNODE = 1 << 21, ACCOUNT = 1 << 22 };
enum { BUFFER = IO | FS | RECLAIM | MAYFAIL | ACCOUNT, PAGE = 65536 };
extern unsigned long lkl_export_start, lkl_export_end;
extern void *__alloc_pages_noprof(unsigned, unsigned, int, void *);
extern void __free_pages(void *, unsigned);

static void *(*ram_map)(void *, unsigned long, unsigned long, enum lkl_prot);
static _Thread_local void (*job)(void);
static _Thread_local unsigned flags, order;
static _Thread_local void *page;
static char *first; /* struct page of the first exportable page */
static size_t page_struct;
static bool busy;
static unsigned retired;

/* Runs on the calling Linux task with the CPU held, from its own page fault. */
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
    long view = (long)lkl_sys_mmap(NULL, PAGE, LKL_PROT_READ | LKL_PROT_WRITE,
                             LKL_MAP_PRIVATE | LKL_MAP_ANONYMOUS | LKL_MAP_POPULATE, -1, 0);
    CHECK(view > 0 && !job && !lkl_sys_munmap(view, PAGE));
}
static void allocate(void) { page = __alloc_pages_noprof(flags, order, 0, NULL); }
static void release(void) { __free_pages(page, order); }
static void *get(unsigned gfp, unsigned n) { flags = gfp; order = n; in_kernel(allocate); return page; }
static void put(void *p, unsigned n) { page = p; order = n; in_kernel(release); }
static volatile uint64_t *memory(void *p)
{
    return (void *)(lkl_export_start + (uintptr_t)(((char *)p - first) / page_struct) * PAGE);
}
static bool exportable(void *p)
{
    return (char *)p >= first && (char *)p < first + (lkl_export_end - lkl_export_start) / PAGE * page_struct;
}
static void scope(const char *id)
{
    long fd = lkl_sys_open("/sys/module/lkl_export/parameters/scope", LKL_O_WRONLY, 0);
    CHECK(fd >= 0 && lkl_sys_write((unsigned)fd, (char *)id, strlen(id)) == (long)strlen(id) && !lkl_sys_close((unsigned)fd));
}
static void state(unsigned long v[6])
{
    char text[160] = {0};
    long fd = lkl_sys_open("/sys/module/lkl_export/parameters/state", LKL_O_RDONLY, 0);
    CHECK(fd >= 0 && lkl_sys_read((unsigned)fd, text, sizeof(text) - 1) > 0 && !lkl_sys_close((unsigned)fd));
    CHECK(sscanf(text, "chunks=%lu used=%lu pages=%lu renewed=%lu held=%lu missed=%lu", v, v + 1, v + 2, v + 3, v + 4, v + 5) == 6);
}
static int retire(void *context, uint64_t address, uint64_t bytes)
{
    CHECK(context == &busy && bytes == RK_EXPORT_CHUNK && address >= lkl_export_start && address + bytes <= lkl_export_end);
    ++retired;
    return busy ? -1 : 0;
}

/* Stand-in for a client that never gives its view back. */
static volatile uint64_t *alias(volatile uint64_t *source)
{
    mach_vm_address_t view = 0;
    vm_prot_t now, most;
    CHECK(!mach_vm_remap(mach_task_self(), &view, PAGE, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                         (uintptr_t)source, FALSE, &now, &most, VM_INHERIT_NONE));
    return (void *)(uintptr_t)view;
}

static void *other(void *shared)
{
    /* Another Linux task: no scope of its own, then a different one. */
    CHECK(!exportable(get(BUFFER, 0)));
    put(page, 0);
    scope("2");
    void *p = get(BUFFER, 0);
    CHECK(exportable(p) && ((uintptr_t)memory(p) ^ (uintptr_t)shared) >> 21);
    put(p, 0);
    scope("0");
    return NULL;
}

int main(void)
{
    ram_map = lkl_host_ops.shmem_mmap;
    lkl_host_ops.shmem_mmap = hook;
    CHECK(!rk_export_prepare(&lkl_host_ops, retire, &busy) && !kernel_up());
    CHECK(lkl_export_end - lkl_export_start == 4 * RK_EXPORT_CHUNK && lkl_export_start % RK_EXPORT_CHUNK == 0);
    CHECK(!lkl_sys_mkdir("/sys", 0755) && !lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL));
    unsigned long v[6];
    state(v);
    CHECK(v[0] == 4 && !v[1] && !v[2] && !v[3]);

    scope("1");
    first = get(BUFFER, 5); /* a whole chunk starts the reserve */
    CHECK(first && retired == 1);
    char *second = get(BUFFER, 5); /* the next chunk gives sizeof(struct page) */
    page_struct = (size_t)(second - first) / 32;
    CHECK(second > first && page_struct >= 48 && page_struct % 8 == 0 && (size_t)(second - first) == 32 * page_struct);
    put(second, 5);
    volatile uint64_t *m = memory(first);
    for (unsigned i = 0; i < RK_EXPORT_CHUNK / 8; i += 512) CHECK(!m[i]);
    state(v);
    CHECK(v[1] == 1 && v[2] == 32 && v[3] == 2);
    m[7] = 77;
    put(first, 5);
    /* Back to the same scope: no new memory and no DMA to retire. */
    unsigned before = retired;
    CHECK(get(BUFFER, 5) == first && retired == before && memory(first)[7] == 77);
    put(first, 5);

    /* Ordinary kernel memory stays ordinary, whatever the scope. */
    const unsigned plain[] = {IO | FS | RECLAIM, IO | FS | RECLAIM | ACCOUNT, IO | FS | RECLAIM | MAYFAIL};
    for (unsigned i = 0; i < 3; ++i) { void *p = get(plain[i], 0); CHECK(p && !exportable(p)); put(p, 0); }
    void *large = get(BUFFER | COMP, 6);
    CHECK(large && !exportable(large));
    put(large, 6);

    void *a = get(BUFFER | ZERO | COMP, 2), *b = get(BUFFER, 0);
    CHECK(exportable(a) && exportable(b) && !(((uintptr_t)memory(a) ^ (uintptr_t)memory(b)) >> 21));
    m = memory(b);
    m[0] = 41;
    volatile uint64_t *hostile = alias(m);
    CHECK(hostile[0] == 41);
    uint64_t found;
    CHECK(rk_export_contains((uintptr_t)m, PAGE) && rk_export_resolve((void *)hostile, PAGE, &found) && found == (uintptr_t)m);
    CHECK(!rk_export_contains((uintptr_t)m, RK_EXPORT_CHUNK) && !rk_export_resolve(&found - ((uintptr_t)&found % 16384) / 8, 16384, &found));
    /* A Linux user mapping reaches the same memory through the kernel address. */
    void *user = (void *)(LAB_USER + (UINT64_C(200) << 30));
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)m - LAB_KERNEL, PAGE, LKL_PROT_READ | LKL_PROT_WRITE) == user);
    *(volatile uint64_t *)user = 42;
    CHECK(m[0] == 42 && hostile[0] == 42 && !lkl_host_ops.munmap(user, PAGE));
    CHECK(!lkl_host_ops.shmem_mmap(user, lkl_export_start - LAB_KERNEL - PAGE, 2 * PAGE, LKL_PROT_READ));

    /* Noted, not mapped: the address stays the reserved placeholder. */
    RKRun run[1];
    RKCapture seen = {.runs = run, .most = 1};
    rk_export_capture(&seen);
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)m - LAB_KERNEL, PAGE, LKL_PROT_READ) == user);
    CHECK(lkl_host_ops.shmem_mmap((char *)user + PAGE, (uintptr_t)m - LAB_KERNEL + PAGE, PAGE, LKL_PROT_READ) == (char *)user + PAGE);
    CHECK(!seen.failed && seen.count == 1 && run[0].address == (uintptr_t)m && run[0].bytes == 2 * PAGE);
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)m - LAB_KERNEL, PAGE, LKL_PROT_READ) == user && seen.failed);
    CHECK(!lkl_host_ops.munmap(user, 2 * PAGE));
    rk_export_capture(NULL);
    CHECK(!rk_object_at((uintptr_t)user, PAGE, &found, &found));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, other, (void *)m) && !pthread_join(thread, NULL));

    /* Scope 1 ends. The next scope gets the same address, not the same memory. */
    put(a, 2);
    put(b, 0);
    state(v);
    CHECK(!v[1] && !v[2]);
    scope("3");
    void *c = get(BUFFER, 5);
    CHECK(c == first);
    m = memory(c) + ((uintptr_t)m - lkl_export_start) % RK_EXPORT_CHUNK / 8;
    hostile[0] = 666;
    CHECK(!m[0]);
    m[0] = 7;
    CHECK(hostile[0] == 666);
    CHECK(!rk_export_resolve((void *)hostile, PAGE, &found));
    put(c, 5);

    /* DMA that has not retired keeps the chunk from every other scope. No page
     * is lent. */
    scope("4");
    busy = true;
    void *refused = get(BUFFER, 0);
    CHECK(refused && !exportable(refused));
    put(refused, 0);
    state(v);
    CHECK(!v[1] && v[4] == 4 && v[5] == 1);
    busy = false;
    c = get(BUFFER, 0);
    CHECK(exportable(c));
    put(c, 0);
    state(v);
    scope("0");

    /* amdgpu: TTM's pool asks for its pages with GFP_USER and __GFP_RETRY_MAYFAIL, and
     * for a large order also with __GFP_NORETRY. With a scope they come from the reserve. */
    const unsigned ttm = IO | FS | RECLAIM | HARDWALL | HIGHMEM | MAYFAIL | NOWARN;
    const unsigned large_ttm = ttm | NOMEMALLOC | NORETRY | THISNODE;
    scope("5");
    rk_export_scope(5);
    void *t = get(ttm, 0);
    CHECK(exportable(t));
    /* The host noted which scope took the chunk: a view of it is this scope's alone. */
    RKRun runs[2];
    RKCapture mine = {.runs = runs, .most = 2, .scope = 5}, theirs = {.runs = runs, .most = 2, .scope = 6};
    rk_export_capture(&mine);
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)memory(t) - LAB_KERNEL, PAGE, LKL_PROT_READ) == user);
    rk_export_capture(&theirs);
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)memory(t) - LAB_KERNEL, PAGE, LKL_PROT_READ) == user);
    rk_export_capture(NULL);
    CHECK(!mine.foreign && theirs.foreign && !mine.failed);
    rk_export_scope(0);
    put(t, 0);
    /* Not strict: a size larger than a chunk falls back on ordinary memory, as before. */
    void *big = get(large_ttm, 6);
    CHECK(big && !exportable(big));
    put(big, 6);
    /* Strict (bit 31): no ordinary memory for a buffer, TTM tries a smaller order. */
    scope("2147483654");
    CHECK(!get(large_ttm, 6));
    t = get(ttm, 5);
    CHECK(t && exportable(t));
    put(t, 5);
    void *k = get(IO | FS | RECLAIM, 0); /* what the kernel takes for itself stays ordinary */
    CHECK(k && !exportable(k));
    put(k, 0);
    /* Every chunk of the reserve taken: a strict buffer fails, it never uses ordinary memory. */
    void *held[4];
    for (unsigned i = 0; i < 4; ++i) { held[i] = get(ttm, 5); CHECK(held[i] && exportable(held[i])); }
    CHECK(!get(ttm, 0));
    for (unsigned i = 0; i < 4; ++i) put(held[i], 5);
    scope("0");
    /* A chunk renewed for a thread that named no scope belongs to none. */
    scope("7");
    t = get(BUFFER, 0);
    RKCapture any = {.runs = runs, .most = 2, .scope = 7};
    rk_export_capture(&any);
    CHECK(lkl_host_ops.shmem_mmap(user, (uintptr_t)memory(t) - LAB_KERNEL, PAGE, LKL_PROT_READ) == user);
    rk_export_capture(NULL);
    CHECK(any.foreign);
    put(t, 0);
    scope("0");
    state(v);
    printf("EXPORT_RESERVE chunks=%lu renewed=%lu held=%lu missed=%lu stale_view_isolated=1 ttm_scoped=1 strict=1\n",
           v[0], v[3], v[4], v[5]);
    kernel_down();
    return 0;
}
