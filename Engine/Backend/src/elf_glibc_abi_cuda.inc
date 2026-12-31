/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* glibc ABI entry points used by NVIDIA's CUDA driver (libcuda), its JIT
 * compilers (libnvidia-ptxjitcompiler, libnvidia-nvvm) and the ray tracing
 * compiler (libnvidia-rtcore), beyond what the Vulkan ICD needs. Included by
 * elf_glibc_abi.inc. Nothing here is specific to a GPU: Linux system calls
 * are answered by LKL (sockets, eventfd, timerfd, POSIX shared memory,
 * sysinfo), Darwin equivalents are used where the ABI matches, and the rest
 * (IEEE binary128 arithmetic, glibc's fenv_t, spinlocks) is implemented here. */
#include <getopt.h>

/* --- C++ exceptions: the host unwinder (same Itanium ABI as libgcc_s) ---- */
/* Every loaded ELF image registers its .eh_frame (elf_register_eh_frame). */
static void elf_register_eh_frame(const Elf64_Phdr *ph, unsigned count, uintptr_t bias)
{
    static void (*add)(uintptr_t);
    if (!add) add = (void (*)(uintptr_t))dlsym(RTLD_DEFAULT, "__unw_add_dynamic_eh_frame_section");
    if (!add) return;
    for (unsigned i = 0; i < count; ++i) {
        if (ph[i].p_type != PT_GNU_EH_FRAME) continue;
        const uint8_t *header = (const uint8_t *)(bias + ph[i].p_vaddr);
        /* version 1, eh_frame_ptr encoded as pc-relative signed 32-bit (0x1b)
         * or absolute 64-bit (0x00/0x03/0x04 variants are not produced by
         * GNU ld/lld for shared objects). */
        if (header[0] != 1) return;
        uintptr_t section = 0;
        if (header[1] == 0x1b) {
            int32_t offset;
            memcpy(&offset, header + 4, sizeof(offset));
            section = (uintptr_t)(header + 4) + (intptr_t)offset;
        } else if (header[1] == 0x00 || header[1] == 0x04) {
            uint64_t absolute;
            memcpy(&absolute, header + 4, sizeof(absolute));
            section = (uintptr_t)absolute;
        }
        if (section) add(section);
        return;
    }
}

#include "elf_softfloat128.inc"

/* strtold: parsed at binary64 precision, then widened exactly. */
static q_vec abi_strtold_l(const char *text, char **end, void *locale)
{
    (void)locale;
    const double value = strtod(text, end);
    linux_errno = errno == ERANGE ? ERANGE : 0;
    return q_from_double(value);
}

/* --- glibc's AArch64 fenv_t: { uint32 fpcr, fpsr } (Darwin's differs) --- */
struct linux_fenv { uint32_t fpcr, fpsr; };
static int abi_fegetenv(struct linux_fenv *env)
{
    uint64_t fpcr, fpsr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    env->fpcr = (uint32_t)fpcr;
    env->fpsr = (uint32_t)fpsr;
    return 0;
}
static int abi_fesetenv(const struct linux_fenv *env)
{
    /* FE_DFL_ENV is ((const fenv_t *) -1) in glibc. */
    const uint64_t fpcr = env == (const void *)-1 ? 0 : env->fpcr;
    const uint64_t fpsr = env == (const void *)-1 ? 0 : env->fpsr;
    __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
    __asm__ volatile("msr fpsr, %0" :: "r"(fpsr));
    return 0;
}
/* Functions Mesa 26 added to RADV's imports. */
static int abi_feholdexcept(struct linux_fenv *env)
{
    /* Save the environment, clear the exception flags, mask every trap. */
    uint64_t fpcr, fpsr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    env->fpcr = (uint32_t)fpcr;
    env->fpsr = (uint32_t)fpsr;
    fpcr &= ~UINT64_C(0x9f00); /* IOE DZE OFE UFE IXE IDE */
    fpsr &= ~UINT64_C(0x9f);   /* IOC DZC OFC UFC IXC IDC */
    __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
    __asm__ volatile("msr fpsr, %0" :: "r"(fpsr));
    return 0;
}
static int abi_fegetexcept(void)
{
    /* Enabled traps as FE_* bits (glibc: the FPCR enables shifted down by 8). */
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (int)((fpcr >> 8) & 0x1f);
}
static char *abi_xpg_basename(char *path)
{
    /* POSIX basename, in place: no trailing slashes, the last component. */
    if (!path || !*path) return (char *)".";
    char *end = path + strlen(path) - 1;
    while (end > path && *end == '/') *end-- = 0;
    char *slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}
static int abi_mknod(const char *path, unsigned mode, unsigned long device)
{ return (int)LKL4(mknodat, LKL_AT_FDCWD, path, mode, device); }
static int abi_unlinkat(int directory, const char *path, int flags)
{
    if (host_fd(directory) || (directory == LINUX_AT_FDCWD && host_path(path)))
        return (int)host_result(unlinkat(host_dirfd(directory), path, flags & 0x200 /* AT_REMOVEDIR */ ? AT_REMOVEDIR : 0));
    return (int)LKL3(unlinkat, directory, path, flags);
}
static int abi_mkstemps(char *template, int suffix_length)
{
    const size_t length = strlen(template);
    if (suffix_length < 0 || length < (size_t)suffix_length + 6 ||
        strncmp(template + length - (size_t)suffix_length - 6, "XXXXXX", 6)) { linux_errno = EINVAL; return -1; }
    char *field = template + length - (size_t)suffix_length - 6;
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (int i = 0; i < 6; ++i) field[i] = alphabet[arc4random_uniform(62)];
        long fd = lkl_sys_open(template, LKL_O_RDWR | LKL_O_CREAT | LKL_O_EXCL, 0600);
        if (fd >= 0) { track_fd((int)fd); linux_errno = 0; return (int)fd; }
        if (fd != -EEXIST) { linux_errno = (int)-fd; return -1; }
    }
    linux_errno = EEXIST;
    return -1;
}
/* statvfs from Linux statfs (struct statfs64 on AArch64: 120 bytes). */
struct linux_statvfs { unsigned long bsize, frsize, blocks, bfree, bavail, files, ffree, favail, fsid, flag, namemax; int spare[6]; };
static int abi_statvfs(const char *path, struct linux_statvfs *out)
{
    struct { long type, bsize; unsigned long blocks, bfree, bavail, files, ffree; int fsid[2]; long namelen, frsize, flags, spare[4]; } fs;
    memset(&fs, 0, sizeof(fs));
    if (abi_statfs(path, &fs) != 0) return -1;
    memset(out, 0, sizeof(*out));
    out->bsize = (unsigned long)fs.bsize;
    out->frsize = (unsigned long)(fs.frsize ? fs.frsize : fs.bsize);
    out->blocks = fs.blocks; out->bfree = fs.bfree; out->bavail = fs.bavail;
    out->files = fs.files; out->ffree = fs.ffree; out->favail = fs.ffree;
    out->fsid = (unsigned long)(unsigned)fs.fsid[0] | (unsigned long)(unsigned)fs.fsid[1] << 32;
    out->flag = (unsigned long)fs.flags; out->namemax = (unsigned long)fs.namelen;
    return 0;
}

/* --- threads ------------------------------------------------------------ */
static int abi_spin_init(volatile int *lock, int shared) { (void)shared; *lock = 0; return 0; }
static int abi_spin_destroy(volatile int *lock) { (void)lock; return 0; }
static int abi_spin_lock(volatile int *lock)
{
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(lock, __ATOMIC_RELAXED)) __asm__ volatile("yield");
    return 0;
}
static int abi_spin_trylock(volatile int *lock)
{ return __atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) ? EBUSY : 0; }
static int abi_spin_unlock(volatile int *lock) { __atomic_store_n(lock, 0, __ATOMIC_RELEASE); return 0; }
/* Within one process every condition variable is shared by all its threads. */
static int abi_condattr_setpshared(uint32_t *attr, int shared) { (void)attr; return shared == 0 || shared == 1 ? 0 : EINVAL; }
/* The caller's stack memory is not adopted; its size is. */
static int abi_attr_setstack(struct linux_attr *attr, void *stack, size_t size)
{ (void)stack; return abi_attr_setstacksize(attr, size); }
static int abi_pthread_kill(pthread_t thread, int number)
{
    const int host = number ? linux_signal_to_host(number) : 0;
    if (number && !host) return EINVAL;
    return pthread_kill(thread, host);
}
static int abi_register_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void), void *dso)
{ (void)dso; return pthread_atfork(prepare, parent, child); }

/* --- file descriptors: all live in LKL ----------------------------------- */
static long lkl_tracked(long result) { if (result >= 0) track_fd((int)result); return result; }
static int abi_dup3(int fd, int target, int flags) { return (int)lkl_tracked(LKL3(dup3, fd, target, flags)); }
static int abi_eventfd(unsigned count, int flags) { return (int)lkl_tracked(LKL2(eventfd2, count, flags)); }
static int abi_timerfd_create(int clock, int flags) { return (int)lkl_tracked(LKL2(timerfd_create, clock, flags)); }
static int abi_timerfd_settime(int fd, int flags, const void *value, void *old)
{ return (int)LKL4(timerfd_settime, fd, flags, value, old); }
static int abi_fchmod(int fd, unsigned mode) { return (int)LKL2(fchmod, fd, mode); }
static int abi_mkfifo(const char *path, unsigned mode)
{ return (int)LKL4(mknodat, LKL_AT_FDCWD, path, (mode & 07777) | 0010000 /* S_IFIFO */, 0); }
static int abi_sysinfo(void *info) { return (int)LKL1(sysinfo, info); }
static int abi_socket(int domain, int type, int protocol)
{ return (int)lkl_tracked(LKL3(socket, domain, type, protocol)); }
static int abi_socketpair(int domain, int type, int protocol, int fds[2])
{
    long r = LKL4(socketpair, domain, type, protocol, fds);
    if (r == 0) { track_fd(fds[0]); track_fd(fds[1]); }
    return (int)r;
}
static int abi_bind(int fd, const void *address, unsigned length) { return (int)LKL3(bind, fd, address, length); }
static int abi_connect(int fd, const void *address, unsigned length) { return (int)LKL3(connect, fd, address, length); }
static int abi_listen(int fd, int backlog) { return (int)LKL2(listen, fd, backlog); }
static int abi_accept(int fd, void *address, unsigned *length)
{ return (int)lkl_tracked(LKL4(accept4, fd, address, length, 0)); }
static int abi_shutdown(int fd, int how) { return (int)LKL2(shutdown, fd, how); }
static int abi_getsockopt(int fd, int level, int name, void *value, unsigned *length)
{ return (int)LKL5(getsockopt, fd, level, name, value, length); }
static int abi_setsockopt(int fd, int level, int name, const void *value, unsigned length)
{ return (int)LKL5(setsockopt, fd, level, name, value, length); }
static ssize_t abi_recv(int fd, void *buffer, size_t length, int flags)
{ return (ssize_t)lkl_result(lkl_call(__lkl__NR_recvfrom, fd, (long)buffer, (long)length, flags, 0, 0)); }
static ssize_t abi_send(int fd, const void *buffer, size_t length, int flags)
{ return (ssize_t)linux_pipe_result(lkl_result(lkl_call(__lkl__NR_sendto, fd, (long)buffer, (long)length, flags, 0, 0)), flags & 0x4000 /* MSG_NOSIGNAL */); }
static ssize_t abi_recvmsg(int fd, void *message, int flags) { return (ssize_t)LKL3(recvmsg, fd, message, flags); }
static ssize_t abi_sendmsg(int fd, const void *message, int flags)
{ return (ssize_t)linux_pipe_result(LKL3(sendmsg, fd, message, flags), flags & 0x4000 /* MSG_NOSIGNAL */); }
struct linux_timeval { long seconds, microseconds; };
static int abi_select(int count, void *readable, void *writable, void *exceptional, struct linux_timeval *timeout)
{
    struct { long seconds, nanoseconds; } limit;
    if (timeout) { limit.seconds = timeout->seconds; limit.nanoseconds = timeout->microseconds * 1000; }
    long r = lkl_result(lkl_call(__lkl__NR_pselect6, count, (long)readable, (long)writable, (long)exceptional,
                                 timeout ? (long)&limit : 0, 0));
    if (timeout) { timeout->seconds = limit.seconds; timeout->microseconds = limit.nanoseconds / 1000; }
    return (int)r;
}
/* POSIX shared memory: glibc opens /dev/shm/NAME, a tmpfs. */
#ifndef READY_ISOLATED_ICD_LAB
static void shm_directory(void)
{
    static int mounted;
    if (__atomic_exchange_n(&mounted, 1, __ATOMIC_ACQ_REL)) return;
    (void)lkl_call(__lkl__NR_mkdirat, LKL_AT_FDCWD, (long)"/dev/shm", 01777, 0, 0, 0);
    (void)lkl_sys_mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777");
}
#endif
static int shm_path(const char *name, char *path, size_t size)
{
    while (*name == '/') ++name;
    if (!*name || strchr(name, '/') || strlen(name) + 10 > size) { linux_errno = EINVAL; return -1; }
    snprintf(path, size, "/dev/shm/%s", name);
    return 0;
}
static int abi_shm_open(const char *name, int flags, unsigned mode)
{
    char path[256];
#ifdef READY_ISOLATED_ICD_LAB
    /* A client's shared memory is its own (elf_client_files.inc). */
    if (name) return client_shm_open(name, flags, mode);
#endif
    if (shm_path(name, path, sizeof(path))) return -1;
#ifndef READY_ISOLATED_ICD_LAB
    shm_directory();
#endif
    return (int)lkl_tracked(LKL4(openat, LKL_AT_FDCWD, path, flags | 0x8000 /* O_NOFOLLOW */ | 0x80000 /* O_CLOEXEC */, mode));
}
static int abi_shm_unlink(const char *name)
{
    char path[256];
#ifdef READY_ISOLATED_ICD_LAB
    if (name) return client_shm_unlink(name);
#endif
    if (shm_path(name, path, sizeof(path))) return -1;
    return (int)LKL3(unlinkat, LKL_AT_FDCWD, path, 0);
}

/* --- memory ------------------------------------------------------------- */
static int abi_msync(void *address, size_t length, int flags)
{
    pthread_mutex_lock(&elf_mmap_lock);
    int status;
    if (elf_mapping_is_lkl_locked(address)) {
        status = (int)LKL3(msync, address, length, flags);
    } else {
        int host = (flags & 1 ? MS_ASYNC : 0) | (flags & 2 ? MS_INVALIDATE : 0) | (flags & 4 ? MS_SYNC : 0);
        status = msync(address, length, host);
        linux_errno = status ? errno : 0;
    }
    pthread_mutex_unlock(&elf_mmap_lock);
    return status;
}
/* Darwin has no mremap. Host mappings shrink in place or move (with
 * MREMAP_MAYMOVE) by copying into a new private read-write mapping; LKL
 * mappings are resized by LKL. */
static void *abi_mremap(void *address, size_t old_length, size_t new_length, int flags, void *fixed)
{
    (void)fixed;
    pthread_mutex_lock(&elf_mmap_lock);
    if (elf_mapping_is_lkl_locked(address)) {
        const size_t old_size = elf_mmap_aligned_size(old_length, LKL_USER_PAGE_SIZE);
        const size_t new_size = elf_mmap_aligned_size(new_length, LKL_USER_PAGE_SIZE);
        const uintptr_t begin = (uintptr_t)address;
        if (!new_size || (old_length && !old_size) || begin > UINTPTR_MAX - old_size) {
            pthread_mutex_unlock(&elf_mmap_lock);
            linux_errno = EINVAL;
            return MAP_FAILED;
        }
        if (!reserve_elf_mmap_records()) {
            pthread_mutex_unlock(&elf_mmap_lock);
            linux_errno = ENOMEM;
            return MAP_FAILED;
        }
        long r = lkl_result(lkl_call(__lkl__NR_mremap, (long)address, (long)old_length, (long)new_length,
                                     flags & 1, 0, 0));
        if (r != -1) {
            forget_elf_mappings(begin, begin + old_size, true);
            remember_elf_mapping((uintptr_t)r, new_size, true);
        }
        pthread_mutex_unlock(&elf_mmap_lock);
        return r == -1 ? MAP_FAILED : (void *)r;
    }
    pthread_mutex_unlock(&elf_mmap_lock);
    const size_t page = (size_t)getpagesize();
    old_length = elf_mmap_aligned_size(old_length, page);
    const size_t rounded = elf_mmap_aligned_size(new_length, page);
    if (!old_length || !rounded) { linux_errno = EINVAL; return MAP_FAILED; }
    if (rounded <= old_length) {
        if (rounded < old_length && elf_munmap((char *)address + rounded, old_length - rounded, true))
            return MAP_FAILED;
        linux_errno = 0;
        return address;
    }
    if (!(flags & 1)) { linux_errno = ENOMEM; return MAP_FAILED; }
    void *moved = shim_mmap64(NULL, rounded, PROT_READ | PROT_WRITE, 0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
    if (moved == MAP_FAILED) return MAP_FAILED;
    memcpy(moved, address, old_length);
    if (elf_munmap(address, old_length, true)) {
        const int error = linux_errno;
        (void)shim_munmap(moved, rounded);
        linux_errno = error;
        return MAP_FAILED;
    }
    linux_errno = 0;
    return moved;
}

/* --- users and processes ------------------------------------------------ */
static struct linux_passwd *abi_getpw(const void *key)
{
    static _Thread_local struct linux_passwd entry;
    static _Thread_local char buffer[1024 + 32]; /* the home can be a directory on the Mac */
    struct linux_passwd *result = NULL;
    return abi_getpw_r(key, &entry, buffer, sizeof(buffer), &result) == 0 ? result : NULL;
}
static void *abi_dlmopen(long namespace, const char *name, int flags)
{ (void)namespace; return shim_dlopen(name, flags); }

/* --- nftw over the LKL filesystem (Linux struct stat, 128 bytes) -------- */
struct linux_ftw { int base, level; };
typedef int (*linux_nftw_fn)(const char *, const void *, int, struct linux_ftw *);
enum { FTW_F_ = 0, FTW_D_ = 1, FTW_DNR_ = 2, FTW_NS_ = 3, FTW_SL_ = 4, FTW_DP_ = 5 };
static int nftw_walk(char *path, size_t length, int level, linux_nftw_fn fn, int flags)
{
    unsigned char st[128] = {0};
    const bool physical = flags & 1, depth_first = flags & 8;
    long status = lkl_call(__lkl__NR_newfstatat, LKL_AT_FDCWD, (long)path, (long)st, physical ? 0x100 : 0, 0, 0);
    const char *slash = strrchr(path, '/');
    struct linux_ftw position = {slash && slash[1] ? (int)(slash - path + 1) : 0, level};
    if (status < 0) return fn(path, st, FTW_NS_, &position);
    uint32_t mode;
    memcpy(&mode, st + 16, sizeof(mode));
    if ((mode & 0170000) == 0120000) return fn(path, st, FTW_SL_, &position);
    if ((mode & 0170000) != 0040000) return fn(path, st, FTW_F_, &position);
    long dir = lkl_call(__lkl__NR_openat, LKL_AT_FDCWD, (long)path, 0x4000 /* O_DIRECTORY */ | 0x80000, 0, 0, 0);
    if (dir < 0) return fn(path, st, FTW_DNR_, &position);
    int result = depth_first ? 0 : fn(path, st, FTW_D_, &position);
    char entries[4096];
    long count;
    while (!result && (count = lkl_call(__lkl__NR_getdents64, dir, (long)entries, sizeof(entries), 0, 0, 0)) > 0) {
        for (long offset = 0; offset < count && !result;) {
            uint16_t record;
            memcpy(&record, entries + offset + 16, sizeof(record));
            const char *name = entries + offset + 19;
            offset += record;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            const size_t name_length = strlen(name);
            if (length + 1 + name_length + 1 > 4096) continue;
            path[length] = '/';
            memcpy(path + length + 1, name, name_length + 1);
            result = nftw_walk(path, length + 1 + name_length, level + 1, fn, flags);
            path[length] = 0;
        }
    }
    (void)lkl_call(__lkl__NR_close, dir, 0, 0, 0, 0, 0);
    if (!result && depth_first) result = fn(path, st, FTW_DP_, &position);
    return result;
}
static int abi_nftw(const char *root, linux_nftw_fn fn, int descriptors, int flags)
{
    (void)descriptors;
    char path[4096];
    size_t length = strlen(root);
    if (length >= sizeof(path)) { linux_errno = ENAMETOOLONG; return -1; }
    memcpy(path, root, length + 1);
    while (length > 1 && path[length - 1] == '/') path[--length] = 0;
    return nftw_walk(path, length, 0, fn, flags);
}

/* --- more process and filesystem queries -------------------------------- */
/* warnx: the message without its arguments (Linux variadic arguments travel
 * in registers, not where Darwin's vwarnx would look for them). */
static void abi_warnx(const char *format) { fprintf(stderr, "%s\n", format ? format : ""); }
static int abi_sched_setaffinity(int pid, size_t size, const void *set) { (void)pid; (void)size; (void)set; return 0; }
static int abi_sched_getcpu(void)
{
    size_t cpu = 0;
    return pthread_cpu_number_np(&cpu) == 0 ? (int)cpu : 0;
}
static int abi_getsockname(int fd, void *address, unsigned *length) { return (int)LKL3(getsockname, fd, address, length); }
static int abi_getpeername(int fd, void *address, unsigned *length) { return (int)LKL3(getpeername, fd, address, length); }
static struct linux_dir *abi_fdopendir(int fd)
{
    struct linux_dir *dir = calloc(1, sizeof(*dir));
    if (!dir) { linux_errno = ENOMEM; return NULL; }
    dir->fd = fd;
    linux_errno = 0;
    return dir;
}
/* <mntent.h> over LKL's /proc/self/mounts (struct mntent matches glibc's). */
struct linux_mntent { char *fsname, *dir, *type, *opts; int freq, passno; };
static FILE *abi_setmntent(const char *path, const char *mode) { return shim_fopen(path, mode); }
static int abi_endmntent(FILE *stream) { if (stream) fclose(stream); return 1; }
static struct linux_mntent *abi_getmntent_r(FILE *stream, struct linux_mntent *entry, char *buffer, int size)
{
    while (stream && fgets(buffer, size, stream)) {
        char *fields[6] = {0}, *cursor = buffer;
        int count = 0;
        while (count < 6 && *cursor) {
            while (*cursor == ' ' || *cursor == '\t') ++cursor;
            if (!*cursor || *cursor == '\n' || *cursor == '#') break;
            fields[count++] = cursor;
            while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\n') ++cursor;
            if (*cursor) *cursor++ = 0;
        }
        if (count < 4) continue;
        *entry = (struct linux_mntent){fields[0], fields[1], fields[2], fields[3],
                                       count > 4 ? atoi(fields[4]) : 0, count > 5 ? atoi(fields[5]) : 0};
        return entry;
    }
    return NULL;
}

/* --- glibc qsort and random number generators -------------------------------
 * Darwin's qsort is not stable and its rand/random produce other sequences.
 * Linux libraries (compilers in GPU drivers among them) are built and tested
 * against glibc's: a stable merge sort, and the TYPE_3 additive feedback
 * generator. Same results here as on Linux. */
static void abi_merge(char *base, char *scratch, size_t count, size_t size,
                      int (*compare)(const void *, const void *, void *), void *argument)
{
    if (count < 2) return;
    const size_t left = count / 2, right = count - left;
    abi_merge(base, scratch, left, size, compare, argument);
    abi_merge(base + left * size, scratch, right, size, compare, argument);
    char *a = base, *a_end = base + left * size, *b = a_end, *b_end = base + count * size, *out = scratch;
    while (a < a_end && b < b_end) {
        if (compare(a, b, argument) <= 0) { memcpy(out, a, size); a += size; }
        else { memcpy(out, b, size); b += size; }
        out += size;
    }
    if (a < a_end) { memcpy(out, a, (size_t)(a_end - a)); out += a_end - a; }
    if (b < b_end) { memcpy(out, b, (size_t)(b_end - b)); out += b_end - b; }
    memcpy(base, scratch, count * size);
}

static void abi_qsort_r(void *base, size_t count, size_t size,
                        int (*compare)(const void *, const void *, void *), void *argument)
{
    if (count < 2 || !size) return;
    if (count > SIZE_MAX / size) return;
    char stack[1024];
    char *scratch = count * size <= sizeof(stack) ? stack : malloc(count * size);
    if (!scratch) { /* glibc falls back to an in-place sort; keep stability with insertion */
        char *item = base;
        char temporary[256];
        if (size > sizeof(temporary)) return;
        for (size_t i = 1; i < count; ++i)
            for (size_t j = i; j > 0 && compare(item + (j - 1) * size, item + j * size, argument) > 0; --j) {
                memcpy(temporary, item + j * size, size);
                memcpy(item + j * size, item + (j - 1) * size, size);
                memcpy(item + (j - 1) * size, temporary, size);
            }
        return;
    }
    abi_merge(base, scratch, count, size, compare, argument);
    if (scratch != stack) free(scratch);
}

static int abi_qsort_plain(const void *a, const void *b, void *compare)
{
    return ((int (*)(const void *, const void *))compare)(a, b);
}

static void abi_qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    abi_qsort_r(base, count, size, abi_qsort_plain, (void *)compare);
}

static pthread_mutex_t abi_random_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t abi_random_table[31];
static int abi_random_front = 3, abi_random_rear = 0;
static bool abi_random_ready;

static int32_t abi_random_step_locked(void)
{
    int32_t *front = &abi_random_table[abi_random_front], *rear = &abi_random_table[abi_random_rear];
    const uint32_t value = (uint32_t)*front + (uint32_t)*rear;
    *front = (int32_t)value;
    if (++abi_random_front >= 31) { abi_random_front = 0; ++abi_random_rear; }
    else if (++abi_random_rear >= 31) abi_random_rear = 0;
    return (int32_t)(value >> 1);
}

static void abi_srandom_locked(unsigned int seed)
{
    if (seed == 0) seed = 1;
    abi_random_table[0] = (int32_t)seed;
    int32_t word = (int32_t)seed;
    for (int i = 1; i < 31; ++i) {
        const long hi = word / 127773, lo = word % 127773;
        word = (int32_t)(16807 * lo - 2836 * hi);
        if (word < 0) word += 2147483647;
        abi_random_table[i] = word;
    }
    abi_random_front = 3;
    abi_random_rear = 0;
    for (int i = 0; i < 310; ++i) (void)abi_random_step_locked();
    abi_random_ready = true;
}

static void abi_srandom(unsigned int seed)
{
    pthread_mutex_lock(&abi_random_lock);
    abi_srandom_locked(seed);
    pthread_mutex_unlock(&abi_random_lock);
}

static long abi_random(void)
{
    pthread_mutex_lock(&abi_random_lock);
    if (!abi_random_ready) abi_srandom_locked(1);
    const int32_t value = abi_random_step_locked();
    pthread_mutex_unlock(&abi_random_lock);
    return value;
}

static int abi_rand(void) { return (int)abi_random(); }

static int abi_rand_r(unsigned int *seed)
{
    unsigned int next = *seed;
    int result;
    next *= 1103515245; next += 12345; result = (int)((next / 65536) % 2048);
    next *= 1103515245; next += 12345; result <<= 10; result ^= (int)((next / 65536) % 1024);
    next *= 1103515245; next += 12345; result <<= 10; result ^= (int)((next / 65536) % 1024);
    *seed = next;
    return result;
}

static void *glibc_abi_cuda_resolve(const char *name)
{
    static const struct { const char *name; void *target; } adapted[] = {
        {"__addtf3", (void *)&abi_addtf3}, {"__multf3", (void *)&abi_multf3},
        {"__divtf3", (void *)&abi_divtf3}, {"__letf2", (void *)&abi_letf2},
        {"__eqtf2", (void *)&abi_eqtf2}, {"__extendsftf2", (void *)&abi_extendsftf2},
        {"__floatsitf", (void *)&abi_floatsitf}, {"__floatunditf", (void *)&abi_floatunditf},
        {"__fixunstfdi", (void *)&abi_fixunstfdi}, {"strtold_l", (void *)&abi_strtold_l},
        {"qsort", (void *)&abi_qsort}, {"qsort_r", (void *)&abi_qsort_r},
        {"rand", (void *)&abi_rand}, {"srand", (void *)&abi_srandom},
        {"random", (void *)&abi_random}, {"srandom", (void *)&abi_srandom},
        {"rand_r", (void *)&abi_rand_r},
        {"fegetenv", (void *)&abi_fegetenv}, {"fesetenv", (void *)&abi_fesetenv},
        {"feholdexcept", (void *)&abi_feholdexcept}, {"fegetexcept", (void *)&abi_fegetexcept},
        {"__xpg_basename", (void *)&abi_xpg_basename}, {"mknod", (void *)&abi_mknod},
        {"unlinkat", (void *)&abi_unlinkat}, {"mkstemps", (void *)&abi_mkstemps}, {"mkstemps64", (void *)&abi_mkstemps},
        {"statvfs", (void *)&abi_statvfs}, {"statvfs64", (void *)&abi_statvfs},
        {"pthread_spin_init", (void *)&abi_spin_init}, {"pthread_spin_destroy", (void *)&abi_spin_destroy},
        {"pthread_spin_lock", (void *)&abi_spin_lock}, {"pthread_spin_trylock", (void *)&abi_spin_trylock},
        {"pthread_spin_unlock", (void *)&abi_spin_unlock},
        {"pthread_condattr_setpshared", (void *)&abi_condattr_setpshared},
        {"pthread_attr_setstack", (void *)&abi_attr_setstack},
        {"pthread_kill", (void *)&abi_pthread_kill},
        {"__register_atfork", (void *)&abi_register_atfork},
        {"dup3", (void *)&abi_dup3}, {"eventfd", (void *)&abi_eventfd},
        {"timerfd_create", (void *)&abi_timerfd_create}, {"timerfd_settime", (void *)&abi_timerfd_settime},
        {"fchmod", (void *)&abi_fchmod}, {"mkfifo", (void *)&abi_mkfifo}, {"sysinfo", (void *)&abi_sysinfo},
        {"socket", (void *)&abi_socket}, {"socketpair", (void *)&abi_socketpair},
        {"bind", (void *)&abi_bind}, {"connect", (void *)&abi_connect}, {"listen", (void *)&abi_listen},
        {"accept", (void *)&abi_accept}, {"shutdown", (void *)&abi_shutdown},
        {"getsockopt", (void *)&abi_getsockopt}, {"setsockopt", (void *)&abi_setsockopt},
        {"recv", (void *)&abi_recv}, {"send", (void *)&abi_send},
        {"recvmsg", (void *)&abi_recvmsg}, {"sendmsg", (void *)&abi_sendmsg},
        {"select", (void *)&abi_select},
        {"shm_open", (void *)&abi_shm_open}, {"shm_unlink", (void *)&abi_shm_unlink},
        {"msync", (void *)&abi_msync}, {"mremap", (void *)&abi_mremap},
        {"getpwnam", (void *)&abi_getpw}, {"getpwuid", (void *)&abi_getpw},
        {"dlmopen", (void *)&abi_dlmopen}, {"nftw", (void *)&abi_nftw}, {"nftw64", (void *)&abi_nftw},
        {"execle", (void *)&abi_no_process}, {"execvp", (void *)&abi_no_process},
        {"wait", (void *)&abi_no_process}, {"vfork", (void *)&abi_no_process},
        {"warnx", (void *)&abi_warnx}, {"sched_setaffinity", (void *)&abi_sched_setaffinity},
        {"sched_getcpu", (void *)&abi_sched_getcpu}, {"getsockname", (void *)&abi_getsockname},
        {"getpeername", (void *)&abi_getpeername}, {"fdopendir", (void *)&abi_fdopendir},
        {"setmntent", (void *)&abi_setmntent}, {"endmntent", (void *)&abi_endmntent},
        {"getmntent_r", (void *)&abi_getmntent_r},
        {"__longjmp_chk", (void *)elf_linux_longjmp},
        {"optarg", (void *)&optarg}, {"optind", (void *)&optind},
        {"opterr", (void *)&opterr}, {"optopt", (void *)&optopt},
    };
    for (size_t i = 0; i < sizeof(adapted) / sizeof(adapted[0]); ++i)
        if (strcmp(name, adapted[i].name) == 0) return adapted[i].target;
    /* The fortified forms take the destination size last: same call. */
    if (!strcmp(name, "__memcpy_chk")) return resolve_import("memcpy", false);
    if (!strcmp(name, "__memset_chk")) return resolve_import("memset", false);
    /* Same ABI on both C libraries (libunwind implements the Itanium
     * _Unwind_* interface; struct tm and struct option match). */
    static const char *const host[] = {
        "_Unwind_DeleteException", "_Unwind_GetDataRelBase", "_Unwind_GetIPInfo",
        "_Unwind_GetLanguageSpecificData", "_Unwind_GetRegionStart", "_Unwind_GetTextRelBase",
        "_Unwind_RaiseException", "_Unwind_Resume", "_Unwind_Resume_or_Rethrow",
        "_Unwind_SetGR", "_Unwind_SetIP", "_Unwind_GetIP", "_Unwind_GetGR", "_Unwind_GetCFA",
        "asctime", "fgetc", "getopt_long", "sleep", "getsid", "rand_r", "setenv", "unsetenv", "strcasestr",
    };
    for (size_t i = 0; i < sizeof(host) / sizeof(host[0]); ++i)
        if (strcmp(name, host[i]) == 0) return dlsym(RTLD_DEFAULT, name);
    return NULL;
}
