/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include <sys/uio.h>
/* glibc (Linux AArch64) entry points for ELF code running on Darwin arm64.
 *
 * Included by nvml_elf_probe.c after its file, fd and synchronization shims.
 * Each entry is one of:
 *   - host: the Darwin function has the same AAPCS64 signature, types and
 *     constants, so the import binds to it directly;
 *   - adapted: a shim converts types, constants or the kernel it talks to
 *     (LKL for Linux kernel state, Darwin for host memory and threads).
 * Anything not listed stays an unresolved thunk that reports its name. */
#include <dispatch/dispatch.h>
#include <math.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include "linux_stdio.inc"
#include "linux_cpu.inc"

static unsigned host_cpu_count(void)
{
    int count = 0;
    size_t size = sizeof(count);
    if (sysctlbyname("hw.logicalcpu", &count, &size, NULL, 0) != 0 || count < 1) count = 1;
    return (unsigned)count;
}

/* --- clocks ------------------------------------------------------------- */
/* Linux and Darwin number their clocks differently: Linux CLOCK_MONOTONIC (1)
 * is invalid on Darwin and leaves the timespec unwritten. Translate ids. */
static clockid_t host_clock(int linux_clock)
{
    switch (linux_clock) {
    case 0: case 5: case 8: case 11: return CLOCK_REALTIME;   /* REALTIME, _COARSE, _ALARM, TAI */
    case 1: case 6: case 7: case 9: return CLOCK_MONOTONIC;   /* MONOTONIC, _COARSE, BOOTTIME, _ALARM */
    case 4: return CLOCK_MONOTONIC_RAW;
    case 2: return CLOCK_PROCESS_CPUTIME_ID;
    case 3: return CLOCK_THREAD_CPUTIME_ID;
    default: return (clockid_t)-1;
    }
}
static int abi_clock_gettime(int linux_clock, struct timespec *value)
{
    const clockid_t clock = host_clock(linux_clock);
    if (clock == (clockid_t)-1) { linux_errno = EINVAL; return -1; }
    const int status = clock_gettime(clock, value);
    linux_errno = status ? errno : 0;
    return status;
}
static int abi_clock_getres(int linux_clock, struct timespec *value)
{
    const clockid_t clock = host_clock(linux_clock);
    if (clock == (clockid_t)-1) { linux_errno = EINVAL; return -1; }
    const int status = clock_getres(clock, value);
    linux_errno = status ? errno : 0;
    return status;
}
/* Linux clock_nanosleep returns the error number; flag 1 is TIMER_ABSTIME. */
static int abi_clock_nanosleep(int linux_clock, int flags, const struct timespec *request, struct timespec *remain)
{
    const clockid_t clock = host_clock(linux_clock);
    if (clock == (clockid_t)-1 || !request) return EINVAL;
    struct timespec interval = *request;
    if (flags & 1) {
        struct timespec now;
        clock_gettime(clock, &now);
        int64_t left = (int64_t)(request->tv_sec - now.tv_sec) * 1000000000 + (request->tv_nsec - now.tv_nsec);
        if (left <= 0) return 0;
        interval = (struct timespec){(time_t)(left / 1000000000), (long)(left % 1000000000)};
    }
    return nanosleep(&interval, (flags & 1) ? NULL : remain) ? errno : 0;
}

/* --- CPU sets and scheduling ------------------------------------------ */
static int abi_sched_getaffinity(int pid, size_t size, unsigned long *mask)
{
    (void)pid;
    unsigned count = host_cpu_count();
    if (!mask || size * 8 < count) { linux_errno = EINVAL; return -1; }
    memset(mask, 0, size);
    for (unsigned cpu = 0; cpu < count; ++cpu)
        mask[cpu / (8 * sizeof(*mask))] |= 1ul << (cpu % (8 * sizeof(*mask)));
    linux_errno = 0;
    return 0;
}
static int abi_sched_cpucount(size_t size, const unsigned long *set)
{
    int count = 0;
    for (size_t i = 0; i < size / sizeof(*set); ++i) count += __builtin_popcountl(set[i]);
    return count;
}
static void *abi_sched_cpualloc(size_t count)
{ return calloc(1, ((count + 63) / 64) * 8); }
static int abi_get_nprocs(void) { return (int)host_cpu_count(); }

/* --- math with a different spelling or ABI ----------------------------- */
static void abi_sincos(double x, double *s, double *c) { *s = sin(x); *c = cos(x); }
static void abi_sincosf(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }
static int abi_finite(double x) { return isfinite(x); }

/* --- identity and limits ----------------------------------------------- */
struct linux_utsname { char field[6][65]; };
static int abi_uname(struct linux_utsname *name)
{
    long params[6] = {(long)name};
    long status = lkl_syscall(__lkl__NR_uname, params);
    if (status < 0) { linux_errno = (int)-status; return -1; }
    /* User code asks what CPU it runs on: report the real one. */
    snprintf(name->field[4], sizeof(name->field[4]), "aarch64");
    linux_errno = 0;
    return 0;
}
struct linux_rlimit { unsigned long current, maximum; };
static int abi_getrlimit(int resource, struct linux_rlimit *limit)
{
    /* Linux numbering: 3 = STACK, 7 = NOFILE. Others are unlimited here. */
    struct rlimit host;
    int host_resource = resource == 3 ? RLIMIT_STACK : resource == 7 ? RLIMIT_NOFILE : -1;
    if (host_resource >= 0 && getrlimit(host_resource, &host) == 0) {
        limit->current = host.rlim_cur == RLIM_INFINITY ? ~0ul : host.rlim_cur;
        limit->maximum = host.rlim_max == RLIM_INFINITY ? ~0ul : host.rlim_max;
    } else {
        limit->current = limit->maximum = ~0ul;
    }
    linux_errno = 0;
    return 0;
}
static int abi_setrlimit(int resource, const struct linux_rlimit *limit)
{ (void)resource; (void)limit; linux_errno = 0; return 0; }
static const char *abi_gnu_get_libc_version(void) { return "2.35"; }
static int abi_isatty(int fd) { (void)fd; linux_errno = ENOTTY; return 0; }
static char *abi_getcwd(char *buffer, size_t size)
{
    if (!buffer || size < 2) { linux_errno = ERANGE; return NULL; }
    strcpy(buffer, "/");
    return buffer;
}
static int abi_getlogin_r(char *buffer, size_t size)
{ if (size < 5) return ERANGE; strcpy(buffer, "ready"); return 0; }
/* struct passwd on Linux AArch64: 7 fields, 48 bytes. The account is the
 * LKL root user; its home is the Linux HOME on the Mac (host_home) or, without
 * one, lives in the LKL filesystem. */
struct linux_passwd { char *name, *passwd; uint32_t uid, gid; char *gecos, *dir, *shell; };
static int abi_getpw_r(const void *key, struct linux_passwd *entry, char *buffer,
                       size_t size, struct linux_passwd **result)
{
    (void)key;
    static const char names[] = "root\0x\0root", shell[] = "/bin/sh";
    const char *home = host_home() ? host_home() : "/root";
    const size_t length = strlen(home) + 1;
    if (size < sizeof(names) + length + sizeof(shell)) { *result = NULL; return ERANGE; }
    memcpy(buffer, names, sizeof(names));
    memcpy(buffer + sizeof(names), home, length);
    memcpy(buffer + sizeof(names) + length, shell, sizeof(shell));
    *entry = (struct linux_passwd){buffer, buffer + 5, 0, 0, buffer + 7, buffer + sizeof(names), buffer + sizeof(names) + length};
    *result = entry;
    return 0;
}
static int abi_lockf(int fd, int command, long length)
{
    /* F_ULOCK 0, F_LOCK 1, F_TLOCK 2, F_TEST 3: same numbers on Darwin. */
    if (host_fd(fd)) return (int)host_result(lockf(host_real(fd), command, length));
    (void)fd; (void)command; (void)length; linux_errno = 0; return 0;
}
static int abi_flock(int fd, int operation)
{
    if (host_fd(fd)) return (int)host_result(flock(host_real(fd), operation));
    (void)fd; (void)operation; linux_errno = 0; return 0;
}

static char *abi_strerror_r(int error, char *buffer, size_t size)
{
    /* glibc exports the GNU variant under this name: it returns the text. */
    (void)strerror_r(error, buffer, size);
    return buffer;
}
struct linux_mallinfo { int field[10]; };
static struct linux_mallinfo abi_mallinfo(void) { return (struct linux_mallinfo){{0}}; }

/* --- memory protection: LKL VMAs or Darwin mappings ------------------- */
static bool elf_mapping_is_lkl_locked(const void *address)
{
    const uintptr_t start = (uintptr_t)address;
    for (size_t i = 0; i < elf_mmap_count; ++i)
        if (elf_mmaps[i].lkl && elf_mmaps[i].begin <= start && start < elf_mmaps[i].end)
            return true;
    return false;
}
static int abi_mprotect(void *address, size_t length, int prot)
{
    pthread_mutex_lock(&elf_mmap_lock);
    if (elf_mapping_is_lkl_locked(address)) {
        long params[6] = {(long)address, (long)length, prot};
        long status = lkl_syscall(__lkl__NR_mprotect, params);
        pthread_mutex_unlock(&elf_mmap_lock);
        linux_errno = status < 0 ? (int)-status : 0;
        return status < 0 ? -1 : 0;
    }
#if defined(READY_ELF_AOT) || defined(READY_ELF_NO_CODE)
    /* This process makes no code. NVIDIA's shader compiler has a JIT for the routines that write command words: refused
     * here, as on a Linux that forbids such memory, the driver writes them without it. NO_CODE: the same for a test. */
    int status = prot & PROT_EXEC ? (errno = EACCES, -1) : mprotect(address, length, prot);
    if (prot & PROT_EXEC) fprintf(stderr, "READY_ELF_AOT executable memory refused bytes=%zu\n", length);
#else
    int status = mprotect(address, length, prot); /* PROT_* bits are identical */
#endif
    linux_errno = status ? errno : 0;
    pthread_mutex_unlock(&elf_mmap_lock);
    return status;
}
static int abi_madvise(void *address, size_t length, int advice)
{ (void)address; (void)length; (void)advice; linux_errno = 0; return 0; }
static int abi_posix_madvise(void *address, size_t length, int advice)
{ (void)address; (void)length; (void)advice; return 0; }
static int abi_mlock(const void *address, size_t length)
{ (void)address; (void)length; linux_errno = 0; return 0; }
/* Scheduling priority: setpriority changes nothing (glibc_abi_mesa), so the
 * nice value read back is the default one (libnvcuvid, libnvidia-encode). */
static int abi_getpriority(int which, unsigned who)
{ (void)which; (void)who; linux_errno = 0; return 0; }

/* --- threads ------------------------------------------------------------ */
/* Linux pthread_attr_t is 64 opaque bytes: keep the stack size in it. */
struct linux_attr { uint64_t magic, stack_size, reserved[6]; };
#define LINUX_ATTR_MAGIC UINT64_C(0x5245414459415454)
static int abi_attr_init(struct linux_attr *attr)
{ memset(attr, 0, sizeof(*attr)); attr->magic = LINUX_ATTR_MAGIC; return 0; }
static int abi_attr_destroy(struct linux_attr *attr) { attr->magic = 0; return 0; }
static int abi_attr_setstacksize(struct linux_attr *attr, size_t size)
{ if (size < 16384) return EINVAL; attr->stack_size = size; return 0; }

struct thread_start { void *(*routine)(void *); void *argument; };
static void *thread_trampoline(void *raw)
{
    struct thread_start start = *(struct thread_start *)raw;
    free(raw);
    return start.routine(start.argument);
}
static int abi_pthread_create(pthread_t *thread, const struct linux_attr *attr,
                              void *(*routine)(void *), void *argument)
{
    struct thread_start *start = malloc(sizeof(*start));
    if (!start) return EAGAIN;
    *start = (struct thread_start){routine, argument};
    pthread_attr_t host;
    pthread_attr_init(&host);
    size_t stack = attr && attr->magic == LINUX_ATTR_MAGIC && attr->stack_size ?
        attr->stack_size : 8u << 20;
    pthread_attr_setstacksize(&host, (stack + 16383) & ~(size_t)16383);
    int status = pthread_create(thread, &host, thread_trampoline, start);
    pthread_attr_destroy(&host);
    if (status) free(start);
    fprintf(stderr, "ELF_PTHREAD_CREATE routine=%p status=%d\n", (void *)routine, status);
    return status;
}
static int abi_mutex_trylock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_MUTEX, true);
    return r ? pthread_mutex_trylock(&r->native.mutex) : ENOMEM;
}

/* Linux condattr: 4 bytes; bit 0 records CLOCK_MONOTONIC (Linux clock 1). */
static int abi_condattr_init(uint32_t *attr) { *attr = 0; return 0; }
static int abi_condattr_destroy(uint32_t *attr) { (void)attr; return 0; }
static int abi_condattr_setclock(uint32_t *attr, int clock)
{ if (clock != 0 && clock != 1) return EINVAL; *attr = clock == 1; return 0; }
/* The clock belongs to the condition variable: (re)initialising one at an
 * address sets it, so memory reused for a different condition variable never
 * inherits a stale clock (a realtime deadline read against the monotonic
 * clock would wait for decades, the reverse would never wait at all). */
static int abi_cond_init(void *address, const uint32_t *attr)
{
    (void)sync_drop(address, SYNC_COND);
    struct sync_record *record = sync_get(address, SYNC_COND, true);
    if (!record) return ENOMEM;
    record->monotonic = attr && (*attr & 1);
    return 0;
}
static int abi_cond_timedwait(void *address, void *mutex, const struct timespec *deadline)
{
#ifdef READY_ISOLATED_ICD_LAB
    comm_pending_apply(); /* a name another thread gave this one (elf_client_files.inc) */
#endif
    struct sync_record *c = sync_get(address, SYNC_COND, true);
    struct sync_record *m = sync_get(mutex, SYNC_MUTEX, false);
    if (!c || !m || !deadline) return EINVAL;
    /* Same clocks the caller's deadline was taken from (abi_clock_gettime). */
    struct timespec now;
    clock_gettime(c->monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &now);
    /* Callers pass "forever" as a deadline centuries away (Mesa's WSI: an
     * absolute UINT64_MAX ns): the nanosecond product would overflow, and
     * Darwin refuses huge relative waits. Wait in one-day slices instead. */
    const int64_t seconds = (int64_t)deadline->tv_sec - (int64_t)now.tv_sec;
    if (seconds > 86400) {
        const struct timespec day = {86400, 0};
        const int result = pthread_cond_timedwait_relative_np(&c->native.cond, &m->native.mutex, &day);
        return result == ETIMEDOUT ? 0 : host_linux_errno(result); /* spurious wake-up is allowed */
    }
    int64_t remaining = seconds * 1000000000 + (deadline->tv_nsec - now.tv_nsec);
    // Mesa's Linux C11 wrapper must receive Linux ETIMEDOUT, even for an
    // expired deadline. It treats Darwin's value as a broken display surface.
    if (remaining <= 0) return host_linux_errno(ETIMEDOUT);
    struct timespec relative = {(time_t)(remaining / 1000000000), (long)(remaining % 1000000000)};
    return host_linux_errno(pthread_cond_timedwait_relative_np(&c->native.cond, &m->native.mutex, &relative));
}

/* Linux sem_t: 32 opaque bytes. Darwin has no unnamed POSIX semaphores. */
struct linux_sem { uint64_t magic; dispatch_semaphore_t semaphore; uint64_t reserved[2]; };
#define LINUX_SEM_MAGIC UINT64_C(0x52454144595f5345)
static int abi_sem_init(struct linux_sem *sem, int shared, unsigned value)
{
    (void)shared;
    sem->semaphore = dispatch_semaphore_create((long)value);
    sem->magic = sem->semaphore ? LINUX_SEM_MAGIC : 0;
    if (!sem->semaphore) { linux_errno = ENOMEM; return -1; }
    return 0;
}
static int abi_sem_post(struct linux_sem *sem)
{
    if (sem->magic != LINUX_SEM_MAGIC) { linux_errno = EINVAL; return -1; }
    dispatch_semaphore_signal(sem->semaphore);
    return 0;
}
static int abi_sem_wait(struct linux_sem *sem)
{
#ifdef READY_ISOLATED_ICD_LAB
    comm_pending_apply(); /* a name another thread gave this one (elf_client_files.inc) */
#endif
    if (sem->magic != LINUX_SEM_MAGIC) { linux_errno = EINVAL; return -1; }
    dispatch_semaphore_wait(sem->semaphore, DISPATCH_TIME_FOREVER);
    return 0;
}
static int abi_sem_destroy(struct linux_sem *sem)
{
    if (sem->magic != LINUX_SEM_MAGIC) { linux_errno = EINVAL; return -1; }
    dispatch_release(sem->semaphore);
    sem->magic = 0;
    return 0;
}

/* --- signals: kept in the loader's table (see linux_actions) ------------- */
static int abi_sigaction(int signal, const void *action, void *old)
{
    return linux_sigaction_set(signal, action, old);
}
static void *abi_signal(int signal, void *handler)
{
    /* glibc signal(): BSD semantics, restartable, the signal itself masked. */
    struct linux_sigaction action = {.handler = (uint64_t)(uintptr_t)handler, .flags = LINUX_SA_RESTART}, old = {0};
    if (signal > 0 && signal <= 64) action.mask[(signal - 1) / 64] = UINT64_C(1) << ((signal - 1) % 64);
    if (linux_sigaction_set(signal, &action, &old) != 0) return (void *)(intptr_t)-1; /* SIG_ERR */
    return (void *)(uintptr_t)old.handler;
}

/* --- directories in the LKL filesystem --------------------------------- */
/* glibc struct dirent on AArch64 is the dirent64 layout. */
struct linux_dirent { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[256]; };
struct linux_dir { int fd; int position, length; DIR *host; struct linux_dirent entry; char buffer[8192]; };
static struct linux_dir *abi_opendir(const char *path)
{
    if (host_path(path)) {
        DIR *host = opendir(path);
        if (!host) { linux_errno = host_linux_errno(errno); return NULL; }
        struct linux_dir *dir = calloc(1, sizeof(*dir));
        if (!dir) { closedir(host); linux_errno = ENOMEM; return NULL; }
        dir->host = host;
        dir->fd = host_wrap(dirfd(host));
        linux_errno = 0;
        return dir;
    }
    long fd = lkl_sys_open(path, LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
    if (fd < 0) { linux_errno = (int)-fd; return NULL; }
    struct linux_dir *dir = calloc(1, sizeof(*dir));
    if (!dir) { (void)lkl_sys_close((unsigned)fd); linux_errno = ENOMEM; return NULL; }
    dir->fd = (int)fd;
    track_fd((int)fd);
    linux_errno = 0;
    return dir;
}
static struct linux_dirent *abi_readdir(struct linux_dir *dir)
{
    if (!dir) { linux_errno = EBADF; return NULL; }
    if (dir->host) {
        errno = 0;
        struct dirent *entry = readdir(dir->host);
        if (!entry) { linux_errno = errno ? host_linux_errno(errno) : 0; return NULL; }
        dir->entry.ino = entry->d_ino;
        dir->entry.off = telldir(dir->host);
        dir->entry.reclen = sizeof(dir->entry);
        dir->entry.type = entry->d_type;   /* DT_* values match */
        snprintf(dir->entry.name, sizeof(dir->entry.name), "%s", entry->d_name);
        return &dir->entry;
    }
    if (dir->position >= dir->length) {
        long count = lkl_sys_getdents64((unsigned)dir->fd, (void *)dir->buffer, sizeof(dir->buffer));
        if (count <= 0) { if (count < 0) linux_errno = (int)-count; return NULL; }
        dir->length = (int)count;
        dir->position = 0;
    }
    const char *record = dir->buffer + dir->position;
    uint16_t reclen;
    memcpy(&dir->entry.ino, record, 8);
    memcpy(&dir->entry.off, record + 8, 8);
    memcpy(&reclen, record + 16, 2);
    dir->entry.reclen = reclen;
    dir->entry.type = (uint8_t)record[18];
    snprintf(dir->entry.name, sizeof(dir->entry.name), "%s", record + 19);
    dir->position += reclen;
    return &dir->entry;
}
static int abi_closedir(struct linux_dir *dir)
{
    if (!dir) { linux_errno = EBADF; return -1; }
    if (dir->host) {
        const int status = closedir(dir->host);
        linux_errno = status ? host_linux_errno(errno) : 0;
        free(dir);
        return status ? -1 : 0;
    }
    long status = lkl_sys_close((unsigned)dir->fd);
    forget_fd(dir->fd);
    free(dir);
    linux_errno = status < 0 ? (int)-status : 0;
    return status < 0 ? -1 : 0;
}
static int abi_dirfd(struct linux_dir *dir) { return dir ? dir->fd : -1; }
static void abi_rewinddir(struct linux_dir *dir)
{
    if (dir && dir->host) rewinddir(dir->host);
    else if (dir) { (void)lkl_sys_lseek((unsigned)dir->fd, 0, 0); dir->position = dir->length = 0; }
}
static int abi_alphasort(const struct linux_dirent **a, const struct linux_dirent **b)
{ return strcoll((*a)->name, (*b)->name); }
static int abi_scandir(const char *path, struct linux_dirent ***output,
                       int (*filter)(const struct linux_dirent *),
                       int (*compare)(const struct linux_dirent **, const struct linux_dirent **))
{
    struct linux_dir *dir = abi_opendir(path);
    fprintf(stderr, "ELF_SCANDIR path=%s open=%d\n", path ? path : "<null>", dir != NULL);
    if (!dir) return -1;
    struct linux_dirent **list = NULL;
    size_t count = 0, capacity = 0;
    for (struct linux_dirent *entry; (entry = abi_readdir(dir));) {
        if (filter && !filter(entry)) continue;
        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            struct linux_dirent **grown = realloc(list, capacity * sizeof(*list));
            if (!grown) goto fail;
            list = grown;
        }
        if (!(list[count] = malloc(sizeof(*entry)))) goto fail;
        memcpy(list[count++], entry, sizeof(*entry));
    }
    (void)abi_closedir(dir);
    if (compare && count > 1)
        qsort(list, count, sizeof(*list), (int (*)(const void *, const void *))compare);
    *output = list;
    return (int)count;
fail:
    while (count) free(list[--count]);
    free(list);
    (void)abi_closedir(dir);
    linux_errno = ENOMEM;
    return -1;
}

/* --- Linux file system calls ---------------------------------------------- */
static long lkl_call(long number, long a0, long a1, long a2, long a3, long a4, long a5)
{
    /* A cache can write a temporary file and publish it with rename.
     * Route the entire operation to the filesystem that opened the file.
     * Return raw negative Linux errors for lkl_result below. */
    if (number == __lkl__NR_renameat && a0 == LKL_AT_FDCWD && a2 == LKL_AT_FDCWD) {
        const char *from = (const char *)a1, *to = (const char *)a3;
        const bool source = host_path(from);
        if (source != host_path(to)) return -EXDEV;
        if (source) return rename(from, to) == 0 ? 0 : -host_linux_errno(errno);
    }
    if ((number == __lkl__NR_pread64 || number == __lkl__NR_pwrite64) && host_fd(a0)) {
        const ssize_t result = number == __lkl__NR_pread64
            ? pread(host_real(a0), (void *)a1, (size_t)a2, a3)
            : pwrite(host_real(a0), (const void *)a1, (size_t)a2, a3);
        return result < 0 ? -host_linux_errno(errno) : result;
    }
    long params[6] = {a0, a1, a2, a3, a4, a5};
    return lkl_syscall(number, params);
}
static long lkl_result(long status)
{
    if (status < 0 && status >= -4095) { linux_errno = (int)-status; return -1; }
    linux_errno = 0;
    return status;
}
#define LKL0(nr) lkl_result(lkl_call(__lkl__NR_##nr, 0, 0, 0, 0, 0, 0))
#define LKL1(nr, a) lkl_result(lkl_call(__lkl__NR_##nr, (long)(a), 0, 0, 0, 0, 0))
#define LKL2(nr, a, b) lkl_result(lkl_call(__lkl__NR_##nr, (long)(a), (long)(b), 0, 0, 0, 0))
#define LKL3(nr, a, b, c) lkl_result(lkl_call(__lkl__NR_##nr, (long)(a), (long)(b), (long)(c), 0, 0, 0))
#define LKL4(nr, a, b, c, d) lkl_result(lkl_call(__lkl__NR_##nr, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0))
#define LKL5(nr, a, b, c, d, e) lkl_result(lkl_call(__lkl__NR_##nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0))
static int abi_ftruncate(int fd, long length)
{
    if (host_fd(fd)) return (int)host_result(ftruncate(host_real(fd), length));
    return (int)LKL2(ftruncate, fd, length);
}
static int abi_unlink(const char *path)
{
    if (host_path(path)) return (int)host_result(unlink(path));
    return (int)LKL3(unlinkat, LKL_AT_FDCWD, path, 0);
}
static int abi_faccessat(int dir, const char *path, int mode, int flags)
{
    if (host_fd(dir) || (dir == LINUX_AT_FDCWD && host_path(path)))
        return (int)host_result(faccessat(host_dirfd(dir), path, mode, host_at_flags(flags)));
    return (int)LKL4(faccessat, dir, path, mode, flags);
}
static int abi_dup(int fd)
{
    if (host_fd(fd)) return host_wrap((int)host_result(dup(host_real(fd))));
    long r = LKL1(dup, fd); if (r >= 0) track_fd((int)r); return (int)r;
}
static int abi_dup2(int fd, int target)
{
    if (host_fd(fd) || host_fd(target)) {
        if (!host_fd(fd) || !host_fd(target)) return host_fail(EBADF);
        return host_wrap((int)host_result(dup2(host_real(fd), host_real(target))));
    }
    if (fd == target) return (int)LKL3(fcntl, fd, 1 /* F_GETFD */, 0) < 0 ? -1 : target;
    long r = LKL3(dup3, fd, target, 0);
    if (r >= 0) track_fd((int)r);
    return (int)r;
}
static int abi_pipe2(int fds[2], int flags)
{
    long r = LKL2(pipe2, fds, flags);
    if (r == 0) { track_fd(fds[0]); track_fd(fds[1]); }
    return (int)r;
}
static int abi_pipe(int fds[2]) { return abi_pipe2(fds, 0); }
struct linux_pollfd { int fd; short events, revents; };
/* pthread_cancel for Linux code: glibc cancels a thread blocked in poll; a
 * host thread blocked in LKL's ppoll never reaches a Darwin cancellation
 * point. Requests are recorded here and honoured by the poll wrappers
 * (Mesa's display WSI stops its event thread this way). */
static pthread_t cancel_requests[64];
static pthread_mutex_t cancel_lock = PTHREAD_MUTEX_INITIALIZER;
static void elf_cancel_request(pthread_t thread)
{
    pthread_mutex_lock(&cancel_lock);
    for (size_t i = 0; i < sizeof(cancel_requests) / sizeof(cancel_requests[0]); ++i)
        if (!cancel_requests[i] || pthread_equal(cancel_requests[i], thread)) { cancel_requests[i] = thread; break; }
    pthread_mutex_unlock(&cancel_lock);
}
static void elf_cancel_point(void)
{
    const pthread_t self = pthread_self();
    bool pending = false;
    pthread_mutex_lock(&cancel_lock);
    for (size_t i = 0; i < sizeof(cancel_requests) / sizeof(cancel_requests[0]); ++i)
        if (cancel_requests[i] && pthread_equal(cancel_requests[i], self)) { cancel_requests[i] = NULL; pending = true; }
    pthread_mutex_unlock(&cancel_lock);
    if (pending) pthread_exit((void *)(intptr_t)-1); /* glibc's PTHREAD_CANCELED */
}
static int abi_ppoll_once(void *fds, unsigned long count, const struct timespec *timeout, const void *mask);
static int abi_ppoll(void *fds, unsigned long count, const struct timespec *timeout, const void *mask)
{
    /* Long or unbounded waits in 100 ms slices, so a cancel request lands. */
    const long long total_ms = timeout ? (long long)timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000 : -1;
    if (mask || (total_ms >= 0 && total_ms <= 100)) return abi_ppoll_once(fds, count, timeout, mask);
    for (long long waited = 0;;) {
        elf_cancel_point();
        const long long slice = total_ms < 0 ? 100 : (total_ms - waited < 100 ? total_ms - waited : 100);
        const struct timespec part = {slice / 1000, (long)(slice % 1000) * 1000000};
        const int result = abi_ppoll_once(fds, count, &part, NULL);
        if (result != 0) return result;
        waited += slice;
        if (total_ms >= 0 && waited >= total_ms) return 0;
    }
}
static int abi_ppoll_once(void *fds, unsigned long count, const struct timespec *timeout, const void *mask)
{
#ifdef READY_ISOLATED_ICD_LAB
    comm_pending_apply(); /* a name another thread gave this one (elf_client_files.inc) */
#endif
    static int trace = -1;
    if (trace < 0) trace = getenv("READY_LINUX_POLL_TRACE") != NULL;
    const struct linux_pollfd *list = fds;
    if (trace)
        fprintf(stderr, "ELF_POLL begin n=%lu fd0=%d ev0=0x%x timeout_ms=%lld thread=%p\n", count,
                count ? list[0].fd : -1, count ? list[0].events : 0,
                timeout ? (long long)(timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000) : -1LL,
                (void *)pthread_self());
    int result = (int)LKL5(ppoll, fds, count, timeout, mask, mask ? 8 : 0);
    if (trace)
        fprintf(stderr, "ELF_POLL end n=%lu fd0=%d result=%d revents0=0x%x errno=%d thread=%p\n", count,
                count ? list[0].fd : -1, result, count ? list[0].revents : 0, linux_errno, (void *)pthread_self());
    return result;
}
static int abi_poll(void *fds, unsigned long count, int milliseconds)
{
    struct timespec timeout = {milliseconds / 1000, (long)(milliseconds % 1000) * 1000000};
    return abi_ppoll(fds, count, milliseconds < 0 ? NULL : &timeout, NULL);
}
static long abi_writev(int fd, const void *vectors, int count)
{
    /* As write(): standard output and error go to the host's (see shim_write). */
    if (fd == 1 || fd == 2) {
        ssize_t host = writev(fd, (const struct iovec *)vectors, count);
        linux_errno = host < 0 ? errno : 0;
        return host;
    }
    if (host_fd(fd)) return host_result(writev(host_real(fd), (const struct iovec *)vectors, count));
    return linux_pipe_result(lkl_result(lkl_call(__lkl__NR_writev, fd, (long)vectors, count, 0, 0, 0)), false);
}
static int abi_statfs(const char *path, void *buffer)
{
    if (host_path(path)) return host_statfs(path, buffer);
    return (int)LKL2(statfs, path, buffer);
}
static int abi_fallocate(int fd, int mode, long offset, long length)
{
    if (host_fd(fd)) {
        const int error = mode ? 95 /* EOPNOTSUPP */ : host_allocate(fd, offset, length);
        return error ? host_fail(error) : 0;
    }
    return (int)LKL4(fallocate, fd, mode, offset, length);
}
static int abi_posix_fallocate(int fd, long offset, long length)
{ return abi_fallocate(fd, 0, offset, length) ? linux_errno : 0; }
static int abi_lxstat(int version, const char *path, void *buffer)
{
    (void)version;
    if (host_path(path)) return host_stat_path(LINUX_AT_FDCWD, path, buffer, LINUX_AT_SYMLINK_NOFOLLOW);
    return (int)LKL4(newfstatat, LKL_AT_FDCWD, path, buffer, 0x100 /* AT_SYMLINK_NOFOLLOW */);
}
static int abi_chdir(const char *path) { return (int)LKL1(chdir, path); }
static int abi_mkstemp(char *template)
{
    size_t length = strlen(template);
    if (length < 6 || strcmp(template + length - 6, "XXXXXX")) { linux_errno = EINVAL; return -1; }
    if (host_path(template)) return host_wrap((int)host_result(mkstemp(template)));
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (int i = 0; i < 6; ++i) template[length - 6 + i] = alphabet[arc4random_uniform(62)];
        long fd = lkl_sys_open(template, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL, 0600);
        if (fd >= 0) { track_fd((int)fd); linux_errno = 0; return (int)fd; }
        if (fd != -EEXIST) { linux_errno = (int)-fd; return -1; }
    }
    linux_errno = EEXIST;
    return -1;
}
/* Resolves through LKL's /proc/self/fd, so symlinks are followed by Linux. */
static char *abi_realpath(const char *path, char *resolved)
{
    char executable[1024];
    /* "/proc/self/exe" is the program on the Mac (libcuda asks where it runs from). */
    const bool own = identity_executable(path, executable, sizeof(executable));
    if (own || host_path(path)) {
        char *output = realpath(own ? executable : path, resolved);
        linux_errno = output ? 0 : host_linux_errno(errno);
        return output;
    }
    long fd = lkl_sys_open(path, 010000000 /* O_PATH */ | LKL_O_CLOEXEC, 0);
    if (fd < 0) { linux_errno = (int)-fd; return NULL; }
    char link[64], target[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%ld", fd);
    long length = lkl_sys_readlinkat(LKL_AT_FDCWD, link, target, sizeof(target) - 1);
    (void)lkl_sys_close((unsigned)fd);
    if (length < 0) { linux_errno = (int)-length; return NULL; }
    target[length] = 0;
    char *output = resolved ? resolved : malloc((size_t)length + 1);
    if (!output) { linux_errno = ENOMEM; return NULL; }
    memcpy(output, target, (size_t)length + 1);
    return output;
}

/* --- processes: one Linux process lives in this Darwin process ----------- */
static int abi_no_process(void) { linux_errno = ENOSYS; return -1; }
static int abi_posix_spawn(void) { return ENOSYS; }
static int abi_spawn_actions(void *actions) { (void)actions; return 0; }
static int abi_raise(int signal)
{
    /* The library's own handler first; otherwise the host's disposition. */
    if (linux_signal_raise(signal)) return 0;
    const int host = linux_signal_to_host(signal);
    fprintf(stderr, "ELF_RAISE signal=%d host=%d\n", signal, host);
    return host ? raise(host) : 0;
}
static int abi_kill(int pid, int signal)
{ fprintf(stderr, "ELF_KILL pid=%d signal=%d\n", pid, signal); linux_errno = 0; return 0; }
static unsigned abi_alarm(unsigned seconds) { (void)seconds; return 0; }
static int abi_setsid(void) { return getpid(); }
static void abi_exit(int status)
{ fprintf(stderr, "ELF_EXIT status=%d\n", status); fflush(stderr); exit(status); }

/* --- environment seen by Linux code -------------------------------------- */
static void ensure_linux_home(void)
{
    static bool done;
    if (done) return;
    done = true;
    (void)lkl_sys_mkdir("/root", 0700);
    (void)lkl_sys_mkdir("/tmp", 01777);
}
static char *abi_getenv_value(const char *name);
/* READY_ELF_GETENV=1 logs each variable a library asks for, once (diagnostic). */
static char *abi_getenv(const char *name)
{
    char *value = abi_getenv_value(name);
    static int trace = -1;
    if (trace < 0) trace = getenv("READY_ELF_GETENV") && getenv("READY_ELF_GETENV")[0] == '1';
    if (trace && name) {
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        static char *seen[1024];
        static unsigned count;
        bool known = false;
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < count && !known; ++i) known = strcmp(seen[i], name) == 0;
        if (!known && count < sizeof(seen) / sizeof(seen[0])) seen[count++] = strdup(name);
        pthread_mutex_unlock(&lock);
        if (!known) fprintf(stderr, "ELF_GETENV name=%s set=%d value=%.80s\n", name, value != NULL, value ? value : "");
    }
    return value;
}
static char *abi_getenv_value(const char *name)
{
    if (!name) return NULL;
    /* Linux paths point into the LKL filesystem, not the Darwin one. The home
     * and its temporary directory are a private directory on the Mac where
     * there is one (host_home): what the drivers keep there outlives the process. */
    if (!strcmp(name, "HOME")) {
        if (host_home()) return (char *)host_home();
        ensure_linux_home();
        return (char *)"/root";
    }
    if (!strcmp(name, "USER") || !strcmp(name, "LOGNAME")) return (char *)"root";
    if (!strcmp(name, "TMPDIR") || !strcmp(name, "XDG_RUNTIME_DIR")) {
        if (host_tmp()) return (char *)host_tmp();
        ensure_linux_home();
        return (char *)"/tmp";
    }
    if (!strcmp(name, "PATH")) return (char *)"/usr/bin:/bin";
    if (!strcmp(name, "XDG_CACHE_HOME")) return host_cache_home();
    if (!strncmp(name, "XDG_", 4) || !strcmp(name, "SHELL") || !strcmp(name, "PWD")) return NULL;
    /* Linux here is a library kernel without networking (no AF_UNIX): for
     * Linux libraries this is a sandboxed runtime. Libraries that check for
     * one (NVIDIA's CUDA driver treats its IPC socket as optional there
     * instead of failing cuInit) are told so, unless the host says otherwise. */
#ifndef READY_ISOLATED_ICD_LAB /* a client has its own sockets (WaitClient.inc): nothing to excuse there */
    if (!strcmp(name, "SANDBOX_RUNTIME")) {
        char *host = getenv(name);
        return host ? host : (char *)"ready";
    }
#endif
    return getenv(name);
}

/* --- more threads -------------------------------------------------------- */
static int abi_setname_np(pthread_t thread, const char *name)
{
    if (pthread_equal(thread, pthread_self())) (void)pthread_setname_np(name);
    return 0;
}
static int abi_getname_np(pthread_t thread, char *name, size_t size)
{ return pthread_getname_np(thread, name, size); }
static int abi_setaffinity_np(pthread_t thread, size_t size, const void *set)
{ (void)thread; (void)size; (void)set; return 0; }
static int abi_getcpuclockid(pthread_t thread, int *clock)
{ (void)thread; *clock = 3; /* Linux CLOCK_THREAD_CPUTIME_ID */ return 0; }
static int abi_rwlock_tryrdlock(void *address)
{
    struct sync_record *r = sync_get(address, SYNC_RWLOCK, true);
    return r ? guest_rwlock_tryrdlock(&r->native.rwlock) : ENOMEM;
}
static int abi_attr_setdetachstate(struct linux_attr *attr, int state)
{ (void)attr; (void)state; return 0; }
static int abi_sem_timedwait(struct linux_sem *sem, const struct timespec *deadline)
{
    if (sem->magic != LINUX_SEM_MAGIC) { linux_errno = EINVAL; return -1; }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t remaining = (int64_t)(deadline->tv_sec - now.tv_sec) * 1000000000 +
                        (deadline->tv_nsec - now.tv_nsec);
    if (dispatch_semaphore_wait(sem->semaphore, remaining <= 0 ? DISPATCH_TIME_NOW :
                                dispatch_time(DISPATCH_TIME_NOW, remaining))) {
        linux_errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}
static int abi_sem_trywait(struct linux_sem *sem)
{
    if (sem->magic != LINUX_SEM_MAGIC) { linux_errno = EINVAL; return -1; }
    if (dispatch_semaphore_wait(sem->semaphore, DISPATCH_TIME_NOW)) { linux_errno = EAGAIN; return -1; }
    return 0;
}
static FILE *linux_stdin;

#include "elf_glibc_abi_mesa.inc"
#include "elf_glibc_abi_cuda.inc"

static void *glibc_abi_resolve(const char *name)
{
    void *stdio = linux_stdio_resolve(name);
    if (stdio) return stdio;
    void *mesa = glibc_abi_mesa_resolve(name);
    if (mesa) return mesa;
    void *cuda = glibc_abi_cuda_resolve(name);
    if (cuda) return cuda;
    static const struct { const char *name; void *target; } adapted[] = {
        {"clock_gettime", (void *)&abi_clock_gettime},
        {"__clock_gettime", (void *)&abi_clock_gettime},
        {"clock_getres", (void *)&abi_clock_getres},
        {"clock_nanosleep", (void *)&abi_clock_nanosleep},
        {"sched_getaffinity", (void *)&abi_sched_getaffinity},
        {"__sched_cpucount", (void *)&abi_sched_cpucount},
        {"__sched_cpualloc", (void *)&abi_sched_cpualloc},
        {"__sched_cpufree", (void *)&free},
        {"get_nprocs", (void *)&abi_get_nprocs},
        {"sincos", (void *)&abi_sincos},
        {"sincosf", (void *)&abi_sincosf},
        {"finite", (void *)&abi_finite},
        {"uname", (void *)&abi_uname},
        {"getrlimit", (void *)&abi_getrlimit},
        {"setrlimit", (void *)&abi_setrlimit},
        {"gnu_get_libc_version", (void *)&abi_gnu_get_libc_version},
        {"isatty", (void *)&abi_isatty},
        {"getcwd", (void *)&abi_getcwd},
        {"getlogin_r", (void *)&abi_getlogin_r},
        {"getpwuid_r", (void *)&abi_getpw_r},
        {"getpwnam_r", (void *)&abi_getpw_r},
        {"strerror_r", (void *)&abi_strerror_r},
        {"lockf", (void *)&abi_lockf},
        {"lockf64", (void *)&abi_lockf},
        {"flock", (void *)&abi_flock},
        {"mallinfo", (void *)&abi_mallinfo},
        {"mprotect", (void *)&abi_mprotect},
        {"madvise", (void *)&abi_madvise},
        {"posix_madvise", (void *)&abi_posix_madvise},
        {"mlock", (void *)&abi_mlock},
        {"munlock", (void *)&abi_mlock},
        {"getpriority", (void *)&abi_getpriority},
        {"pthread_attr_init", (void *)&abi_attr_init},
        {"pthread_attr_destroy", (void *)&abi_attr_destroy},
        {"pthread_attr_setstacksize", (void *)&abi_attr_setstacksize},
        {"pthread_create", (void *)&abi_pthread_create},
        {"pthread_join", (void *)&pthread_join},
        {"pthread_detach", (void *)&pthread_detach},
        {"pthread_mutex_trylock", (void *)&abi_mutex_trylock},
        {"pthread_condattr_init", (void *)&abi_condattr_init},
        {"pthread_condattr_destroy", (void *)&abi_condattr_destroy},
        {"pthread_condattr_setclock", (void *)&abi_condattr_setclock},
        {"pthread_cond_init", (void *)&abi_cond_init},
        {"pthread_cond_timedwait", (void *)&abi_cond_timedwait},
        {"sem_init", (void *)&abi_sem_init},
        {"sem_post", (void *)&abi_sem_post},
        {"sem_wait", (void *)&abi_sem_wait},
        {"sem_destroy", (void *)&abi_sem_destroy},
        {"sigaction", (void *)&abi_sigaction},
        {"signal", (void *)&abi_signal},
        {"lseek64", (void *)&shim_lseek},
        {"floorl", (void *)linux_floorl},
        {"ftruncate", (void *)&abi_ftruncate}, {"ftruncate64", (void *)&abi_ftruncate},
        {"unlink", (void *)&abi_unlink}, {"faccessat", (void *)&abi_faccessat},
        {"dup", (void *)&abi_dup}, {"dup2", (void *)&abi_dup2},
        {"pipe", (void *)&abi_pipe}, {"pipe2", (void *)&abi_pipe2},
        {"poll", (void *)&abi_poll}, {"ppoll", (void *)&abi_ppoll},
        {"writev", (void *)&abi_writev},
        {"statfs", (void *)&abi_statfs}, {"statfs64", (void *)&abi_statfs},
        {"fallocate64", (void *)&abi_fallocate}, {"fallocate", (void *)&abi_fallocate},
        {"posix_fallocate", (void *)&abi_posix_fallocate}, {"posix_fallocate64", (void *)&abi_posix_fallocate},
        {"__lxstat", (void *)&abi_lxstat}, {"__lxstat64", (void *)&abi_lxstat},
        {"chdir", (void *)&abi_chdir}, {"mkstemp", (void *)&abi_mkstemp},
        {"mkstemp64", (void *)&abi_mkstemp}, {"realpath", (void *)&abi_realpath},
        {"fork", (void *)&abi_no_process}, {"execv", (void *)&abi_no_process},
        {"execve", (void *)&abi_no_process}, {"waitpid", (void *)&abi_no_process},
        {"wait4", (void *)&abi_no_process}, {"posix_spawn", (void *)&abi_posix_spawn},
        {"posix_spawn_file_actions_init", (void *)&abi_spawn_actions},
        {"posix_spawn_file_actions_destroy", (void *)&abi_spawn_actions},
        {"posix_spawn_file_actions_adddup2", (void *)&abi_spawn_actions},
        {"posix_spawn_file_actions_addopen", (void *)&abi_spawn_actions},
        {"raise", (void *)&abi_raise}, {"kill", (void *)&abi_kill},
        {"alarm", (void *)&abi_alarm}, {"setsid", (void *)&abi_setsid},
        {"exit", (void *)&abi_exit}, {"_exit", (void *)&abi_exit},
        {"getenv", (void *)&abi_getenv}, {"secure_getenv", (void *)&abi_getenv},
        {"pthread_setname_np", (void *)&abi_setname_np},
        {"pthread_getname_np", (void *)&abi_getname_np},
        {"pthread_setaffinity_np", (void *)&abi_setaffinity_np},
        {"pthread_getcpuclockid", (void *)&abi_getcpuclockid},
        {"pthread_rwlock_tryrdlock", (void *)&abi_rwlock_tryrdlock},
        {"pthread_attr_setdetachstate", (void *)&abi_attr_setdetachstate},
        {"pthread_exit", (void *)&pthread_exit},
        {"sem_timedwait", (void *)&abi_sem_timedwait},
        {"sem_trywait", (void *)&abi_sem_trywait},
        {"stdin", (void *)&linux_stdin},
        {"_setjmp", (void *)elf_linux_setjmp}, {"setjmp", (void *)elf_linux_setjmp},
        {"__sigsetjmp", (void *)elf_linux_sigsetjmp}, {"sigsetjmp", (void *)elf_linux_sigsetjmp},
        {"longjmp", (void *)elf_linux_longjmp}, {"_longjmp", (void *)elf_linux_longjmp},
        {"siglongjmp", (void *)elf_linux_longjmp},
        {"opendir", (void *)&abi_opendir},
        {"readdir", (void *)&abi_readdir},
        {"readdir64", (void *)&abi_readdir},
        {"closedir", (void *)&abi_closedir},
        {"dirfd", (void *)&abi_dirfd},
        {"rewinddir", (void *)&abi_rewinddir},
        {"alphasort", (void *)&abi_alphasort},
        {"alphasort64", (void *)&abi_alphasort},
        {"scandir", (void *)&abi_scandir},
        {"scandir64", (void *)&abi_scandir},
        {"_IO_getc", (void *)&getc},
        {"_IO_putc", (void *)&putc},
    };
    for (size_t i = 0; i < sizeof(adapted) / sizeof(adapted[0]); ++i)
        if (strcmp(name, adapted[i].name) == 0) return adapted[i].target;

    /* Same signature, types and constants on both C libraries. FILE* values
     * here are Darwin streams (fopen is adapted above), wchar_t is 32-bit on
     * both, and struct tm / struct rusage share their layout. */
    static const char *const host[] = {
        "bsearch", "clock", "dirname", "fputc", "fputs", "fseeko", "fseeko64",
        "ftell", "ftello", "ftello64", "getc", "getrusage", "gethostname",
        "localtime", "localtime_r", "putc", "putchar", "rand", "rewind",
        "sched_yield", "srand", "strcoll", "strftime", "strpbrk", "strsignal",
        "strtof", "strtok", "strtoll", "toupper", "ungetc", "wcscmp", "wcslen",
        "wcsncmp", "wcstoul", "wmemchr", "wmemcpy", "wmemmove", "wmemset",
        "feclearexcept", "fetestexcept", "iswalpha", "iswdigit", "mbrtowc",
        "mbsrtowcs", "wcrtomb", "getwc", "putwc", "ungetwc",
        "mbsnrtowcs", "wcsnrtombs", "wcstombs", "iconv", "iconv_open", "iconv_close",
    };
    for (size_t i = 0; i < sizeof(host) / sizeof(host[0]); ++i)
        if (strcmp(name, host[i]) == 0) return dlsym(RTLD_DEFAULT, name);
    return NULL;
}
