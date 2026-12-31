/* SPDX-License-Identifier: GPL-3.0-only
 * The files and system calls of the Linux drivers in a process that does not own the card: what each one answers.
 * CPU only. Linked with the client's own sources (the loader and its protocol, as tests/va_probe.c) and started by
 * the simulated owner like tests/cuda_probe.c:
 *
 *   NVCODEC_PROBE_OUTPUT=DIR SIM_CHIP=tu102 shared-owner ./linux-view-probe unused LIBEGL_NVIDIA
 *
 * It opens the driver as a CUDA program does, then calls the entry points the Linux libraries import (the loader's
 * own, through linux_elf_test_import) and the Linux system calls behind them (lkl_syscall), with the names and
 * numbers the drivers were seen to use on the RTX 2080 Ti and on the made-up cards (Docs/SHARED_LKL.md, "File e
 * chiamate di sistema dei driver"). One line per fact (LINUX_VIEW); the exit status is the number of wrong answers.
 *
 * Whether a file of the owner's kernel is there depends on that kernel (nvidia-uvm loaded or not, the made-up card
 * of tests/nv_uvm_sim.h): for those the probe accepts both and checks that the answers agree with each other. */
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern int ready_linux_cuda_open_v1(void);
extern void *linux_elf_test_import(const char *name);
extern long lkl_syscall(long number, long *args);
extern uint64_t rk_elf_requests(void);
extern void *ready_linux_cuda_symbol_v1(const char *name);

/* Linux AArch64: numbers, flags and struct stat (128 bytes). */
enum { NR_MKNODAT = 33, NR_MKDIRAT = 34, NR_UNLINKAT = 35, NR_SYMLINKAT = 36, NR_UMOUNT2 = 39, NR_MOUNT = 40, NR_FCHMODAT = 53,
       NR_OPENAT = 56, NR_CLOSE = 57, NR_GETDENTS64 = 61, NR_READ = 63, NR_PPOLL = 73, NR_TIMERFD_CREATE = 85, NR_TIMERFD_SETTIME = 86,
       NR_TIMERFD_GETTIME = 87, NR_SYSINFO = 179, NR_SOCKET = 198, NR_BIND = 200, NR_LISTEN = 201, NR_ACCEPT = 202, NR_CONNECT = 203,
       NR_GETSOCKNAME = 204, NR_GETPEERNAME = 205, NR_SENDTO = 206, NR_RECVFROM = 207, NR_SETSOCKOPT = 208, NR_SHUTDOWN = 210,
       NR_SENDMSG = 211, NR_RECVMSG = 212, NR_ACCEPT4 = 242 };
enum { L_ENOENT = 2, L_EAGAIN = 11, L_EACCES = 13, L_EEXIST = 17, L_EINVAL = 22, L_EPERM = 1, L_ENOSYS = 38, L_EAFNOSUPPORT = 97,
       L_EADDRINUSE = 98, L_ENOTCONN = 107, L_ECONNREFUSED = 111, L_EPIPE = 32, L_EPROTOTYPE = 91, L_EISCONN = 106, L_EBADF = 9 };
enum { L_AT_FDCWD = -100, L_O_RDWR = 2, L_O_CREAT = 0100, L_O_EXCL = 0200, L_O_NONBLOCK = 04000, L_O_CLOEXEC = 02000000,
       L_O_PATH = 010000000 };
struct linux_stat {
    unsigned long st_dev, st_ino;
    unsigned int st_mode, st_nlink, st_uid, st_gid;
    unsigned long st_rdev, pad1;
    long st_size;
    int st_blksize, pad2;
    long st_blocks, atime;
    unsigned long atime_nsec;
    long mtime;
    unsigned long mtime_nsec;
    long ctime;
    unsigned long ctime_nsec;
    unsigned int unused4, unused5;
};
struct linux_passwd { char *name, *passwd; uint32_t uid, gid; char *gecos, *dir, *shell; };

static int failures;
static void fact(const char *what, bool right, const char *detail, long value, long error)
{
    printf("LINUX_VIEW %s %s=%ld errno=%ld ok=%d\n", what, detail, value, error, right);
    if (!right) ++failures;
}

static char *(*l_getenv)(const char *);
static int *(*l_errno)(void);
static int (*l_mkdir)(const char *, unsigned), (*l_rmdir)(const char *), (*l_unlink)(const char *), (*l_remove)(const char *);
static int (*l_open)(const char *, int, unsigned), (*l_close)(int), (*l_access)(const char *, int);
static long (*l_read)(int, void *, size_t), (*l_write)(int, const void *, size_t), (*l_readlink)(const char *, char *, size_t);
static int (*l_rename)(const char *, const char *), (*l_symlink)(const char *, const char *);
static int (*l_xstat)(int, const char *, void *), (*l_fxstat)(int, int, void *);
static int (*l_shm_open)(const char *, int, unsigned), (*l_timerfd_create)(int, int);
static int (*l_timerfd_settime)(int, int, const void *, void *);
static int (*l_getpwuid_r)(unsigned, struct linux_passwd *, char *, size_t, struct linux_passwd **);
static FILE *(*l_fopen)(const char *, const char *);
static int (*l_shm_unlink)(const char *), (*l_ftruncate)(int, long);
static char *(*l_realpath)(const char *, char *);
static void *(*l_mmap)(void *, size_t, int, int, int, long);
static long (*l_send)(int, const void *, size_t, int), (*l_sendmsg)(int, const void *, int);
static int (*l_sigaction)(int, const void *, void *), (*l_sigmask)(int, const uint64_t *, uint64_t *);
static int (*l_munmap)(void *, size_t);

static bool imports(void)
{
    static const struct { const char *name; void *to; } wanted[] = {
        {"getenv", &l_getenv}, {"__errno_location", &l_errno}, {"mkdir", &l_mkdir}, {"rmdir", &l_rmdir}, {"unlink", &l_unlink},
        {"remove", &l_remove}, {"open", &l_open}, {"close", &l_close}, {"access", &l_access}, {"read", &l_read}, {"write", &l_write},
        {"readlink", &l_readlink}, {"rename", &l_rename}, {"symlink", &l_symlink}, {"__xstat", &l_xstat}, {"__fxstat", &l_fxstat},
        {"shm_open", &l_shm_open}, {"timerfd_create", &l_timerfd_create}, {"timerfd_settime", &l_timerfd_settime},
        {"getpwuid_r", &l_getpwuid_r}, {"fopen", &l_fopen}, {"shm_unlink", &l_shm_unlink}, {"ftruncate", &l_ftruncate},
        {"realpath", &l_realpath}, {"mmap", &l_mmap}, {"munmap", &l_munmap},
        {"send", &l_send}, {"sendmsg", &l_sendmsg}, {"sigaction", &l_sigaction}, {"pthread_sigmask", &l_sigmask}};
    bool all = true;
    for (unsigned i = 0; i < sizeof(wanted) / sizeof(*wanted); ++i) {
        void *found = linux_elf_test_import(wanted[i].name);
        memcpy(wanted[i].to, &found, sizeof(found));
        if (!found) { printf("LINUX_VIEW import=%s missing\n", wanted[i].name); all = false; }
    }
    return all;
}

static long call(long number, long a0, long a1, long a2, long a3)
{
    long args[6] = {a0, a1, a2, a3, 0, 0};
    return lkl_syscall(number, args);
}

/* The Linux HOME: a private directory of the Mac, where a cache can be made, written, renamed and removed. */
static void home(void)
{
    const char *dir = l_getenv("HOME"), *tmp = l_getenv("TMPDIR");
    struct stat host;
    struct linux_stat seen = {0};
    const bool private = dir && dir[0] == '/' && strcmp(dir, "/root") && !stat(dir, &host) && S_ISDIR(host.st_mode) &&
                         (host.st_mode & 0777) == 0700 && host.st_uid == getuid();
    printf("LINUX_VIEW home=%s\n", dir ? dir : "(null)");
    fact("home is a private directory of the Mac", private, "mode", private ? (long)(host.st_mode & 0777) : -1, 0);
    if (!private) return;
    fact("home as Linux sees it", !l_xstat(0, dir, &seen) && (seen.st_mode & 0170000) == 0040000 && seen.st_ino == host.st_ino, "mode", seen.st_mode, *l_errno());
    fact("temporary directory inside it", tmp && !strncmp(tmp, dir, strlen(dir)) && !stat(tmp, &host) && S_ISDIR(host.st_mode), "found", tmp != NULL, 0);
    struct linux_passwd entry, *result = NULL;
    char text[2048];
    fact("the account's home is the same", !l_getpwuid_r(0, &entry, text, sizeof(text), &result) && result && !strcmp(result->dir, dir), "found", result != NULL, 0);
    /* libcuda makes every directory of ~/.nv/ComputeCache from the first one: those above the home are there already. */
    char path[1200], other[1200];
    int status = 0;
    for (const char *slash = strchr(dir + 1, '/'); slash && !status; slash = strchr(slash + 1, '/')) {
        snprintf(path, sizeof(path), "%.*s", (int)(slash - dir), dir);
        if (l_mkdir(path, 0700) != -1 || *l_errno() != L_EEXIST) status = *l_errno() ? *l_errno() : -1;
    }
    fact("mkdir of the directories above the home", !status, "status", status, 0);
    fact("mkdir of the home", l_mkdir(dir, 0700) == -1 && *l_errno() == L_EEXIST, "errno", *l_errno(), *l_errno());
    snprintf(path, sizeof(path), "%s/.nv-view-%d", dir, (int)getpid());
    fact("mkdir in the home", !l_mkdir(path, 0700), "errno", *l_errno(), *l_errno());
    fact("mkdir again", l_mkdir(path, 0700) == -1 && *l_errno() == L_EEXIST, "errno", *l_errno(), *l_errno());
    snprintf(other, sizeof(other), "%s/.metadata.tmp", path);
    const int fd = l_open(other, L_O_RDWR | L_O_CREAT | L_O_EXCL | L_O_CLOEXEC, 0600);
    fact("create a file there", fd >= 0, "fd", fd, *l_errno());
    fact("write it", l_write(fd, "ready", 5) == 5, "errno", *l_errno(), *l_errno());
    fact("close it", !l_close(fd), "errno", *l_errno(), *l_errno());
    char final[1200], back[8] = {0};
    snprintf(final, sizeof(final), "%s/.metadata", path);
    fact("rename it", !l_rename(other, final), "errno", *l_errno(), *l_errno());
    const int again = l_open(final, 0, 0);
    fact("read it back", again >= 0 && l_read(again, back, 5) == 5 && !strcmp(back, "ready") && !l_close(again), "fd", again, *l_errno());
    fact("the old name is gone", l_access(other, 0) == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    /* libcuda maps the first 8 bytes of its cache index, shared and writable (RTX 2080 Ti, 21 December 2026). */
    const int index = l_open(final, L_O_RDWR, 0), reader = l_open(final, 0, 0);
    char *shared = index >= 0 && !l_ftruncate(index, 65536) ? l_mmap(NULL, 8, 3, 1 /* MAP_SHARED */, index, 0) : (void *)-1;
    fact("map a file of the home, shared and writable", shared != (void *)-1 && !memcmp(shared, "ready", 5), "errno", *l_errno(), *l_errno());
    if (shared != (void *)-1) {
        memcpy(shared, "mapped!", 8);
        char seen_through_file[8] = {0};
        fact("the file has what was written to the mapping", reader >= 0 && l_read(reader, seen_through_file, 8) == 8 && !memcmp(seen_through_file, "mapped!", 8),
             "fd", reader, *l_errno());
        char *own = l_mmap(NULL, 8, 3, 2 /* MAP_PRIVATE */, reader, 0);
        fact("a private mapping of a file open for reading", own != (void *)-1 && !memcmp(own, "mapped!", 8), "errno", *l_errno(), *l_errno());
        if (own != (void *)-1) { own[0] = 'M'; fact("keeps its writes to itself", shared[0] == 'm' && !l_munmap(own, 8), "errno", *l_errno(), *l_errno()); }
        fact("munmap", !l_munmap(shared, 8), "errno", *l_errno(), *l_errno());
    }
    fact("shared and writable needs a descriptor open for writing", l_mmap(NULL, 8, 3, 1, reader, 0) == (void *)-1 && *l_errno() == L_EACCES, "errno", *l_errno(), *l_errno());
    fact("neither shared nor private", l_mmap(NULL, 8, 1, 0, reader, 0) == (void *)-1 && *l_errno() == L_EINVAL, "errno", *l_errno(), *l_errno());
    fact("no length", l_mmap(NULL, 0, 1, 1, reader, 0) == (void *)-1 && *l_errno() == L_EINVAL, "errno", *l_errno(), *l_errno());
    fact("an offset inside a page", l_mmap(NULL, 8, 1, 1, reader, 100) == (void *)-1 && *l_errno() == L_EINVAL, "errno", *l_errno(), *l_errno());
    if (index >= 0) (void)l_close(index);
    if (reader >= 0) (void)l_close(reader);
    fact("unlink it", !l_unlink(final), "errno", *l_errno(), *l_errno());
    fact("rmdir", !l_rmdir(path), "errno", *l_errno(), *l_errno());
    fact("nothing left on the Mac", stat(path, &host) == -1 && errno == ENOENT, "errno", errno, errno);
}

/* A name of the owner's kernel that every Linux user may read: served by the owner, there or not. */
static void owner_text(const char *path, const char *must_contain)
{
    const uint64_t before = rk_elf_requests();
    const int fd = l_open(path, 0, 0);
    const int error = fd < 0 ? *l_errno() : 0;
    char text[4096] = {0};
    const long bytes = fd >= 0 ? l_read(fd, text, sizeof(text) - 1) : 0;
    if (fd >= 0) (void)l_close(fd);
    const bool asked = rk_elf_requests() > before;
    printf("LINUX_VIEW owner_file=%s open=%d bytes=%ld asked_owner=%d\n", path, fd >= 0 ? 0 : -error, bytes, asked);
    fact("the owner's kernel answers", asked && (fd >= 0 ? bytes > 0 && (!must_contain || strstr(text, must_contain)) : error == L_ENOENT),
         "errno", error, error);
    const int written = l_open(path, 1, 0);
    fact("never for writing", written == -1 && (*l_errno() == L_EACCES || *l_errno() == L_ENOENT), "errno", *l_errno(), *l_errno());
    if (written >= 0) (void)l_close(written);
}

/* /dev/char/MAJOR:MINOR: udev's link to the node on Linux, the owner's here. nvidia-modprobe-utils removes and makes
 * it again before every open; an ordinary user can do neither. */
static void character_link(const char *path, const char *target)
{
    struct linux_stat seen;
    const bool there = !l_xstat(0, path, &seen);
    const int removed = l_unlink(path), remove_errno = *l_errno();
    const int made = l_symlink(target, path), make_errno = *l_errno();
    printf("LINUX_VIEW link=%s there=%d unlink=%d symlink=%d\n", path, there, -remove_errno, -make_errno);
    fact("unlink and symlink as an ordinary user", removed == -1 && made == -1 && remove_errno == (there ? L_EACCES : L_ENOENT) &&
         make_errno == (there ? L_EEXIST : L_EACCES), "there", there, make_errno);
}

static void refused_node(const char *path)
{
    struct linux_stat seen;
    const bool there = !l_xstat(0, path, &seen);
    const int fd = l_open(path, L_O_RDWR | L_O_CLOEXEC, 0);
    printf("LINUX_VIEW node=%s there=%d open=%d\n", path, there, fd >= 0 ? 0 : -*l_errno());
    fact("a device no client opens", fd == -1 && *l_errno() == (there ? L_EACCES : L_ENOENT), "there", there, *l_errno());
    if (fd >= 0) (void)l_close(fd);
}

static void absent(const char *path, const char *why)
{
    struct linux_stat seen;
    const int status = l_xstat(0, path, &seen);
    printf("LINUX_VIEW absent=%s (%s)\n", path, why);
    fact("no such file", status == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
}

static void timers(void)
{
    const int fd = l_timerfd_create(1 /* CLOCK_MONOTONIC */, L_O_NONBLOCK | L_O_CLOEXEC);
    fact("timerfd_create as libcuda calls it", fd >= 0, "fd", fd, *l_errno());
    if (fd < 0) return;
    uint64_t count = 0;
    fact("nothing to read before it is set", l_read(fd, &count, sizeof(count)) == -1 && *l_errno() == L_EAGAIN, "errno", *l_errno(), *l_errno());
    const int64_t once[4] = {0, 0, 0, 200 * 1000000}, twice[4] = {0, 20 * 1000000, 0, 20 * 1000000}, off[4] = {0};
    int64_t left[4] = {-1, -1, -1, -1};
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    fact("timerfd_settime 200 ms", !l_timerfd_settime(fd, 0, once, NULL), "errno", *l_errno(), *l_errno());
    fact("timerfd_gettime", !call(NR_TIMERFD_GETTIME, fd, (long)left, 0, 0) && !left[0] && !left[1] && !left[2] && left[3] > 0 && left[3] <= 200 * 1000000,
         "left_ns", left[3], 0);
    struct { int fd; short events, revents; } poll = {fd, 1 /* POLLIN */, 0};
    const struct { int64_t s, ns; } early = {0, 1000000}, late = {2, 0};
    fact("ppoll before it runs out", call(NR_PPOLL, (long)&poll, 1, (long)&early, 0) == 0, "revents", poll.revents, 0);
    const long ready = call(NR_PPOLL, (long)&poll, 1, (long)&late, 0);
    const long waited = (long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000);
    fact("ppoll wakes when it runs out", ready == 1 && (poll.revents & 1) && waited >= 199 && waited < 1900, "waited_ms", waited, 0);
    fact("read gives one", l_read(fd, &count, sizeof(count)) == 8 && count == 1, "count", (long)count, *l_errno());
    fact("and then nothing", l_read(fd, &count, sizeof(count)) == -1 && *l_errno() == L_EAGAIN, "errno", *l_errno(), *l_errno());
    const uint64_t set = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    fact("a timer that repeats", !l_timerfd_settime(fd, 0, twice, NULL), "errno", *l_errno(), *l_errno());
    usleep(110 * 1000);
    const long got = l_read(fd, &count, sizeof(count));
    const uint64_t periods = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - set) / (20 * 1000000); /* at least five */
    fact("counts how often", got == 8 && count >= 4 && count + 1 >= periods && count <= periods + 1, "count", (long)count, (long)periods);
    fact("stopped", !l_timerfd_settime(fd, 0, off, left) && left[1] == 20 * 1000000, "interval_ns", left[1], *l_errno());
    usleep(30 * 1000);
    fact("a stopped timer does not run out", l_read(fd, &count, sizeof(count)) == -1 && *l_errno() == L_EAGAIN, "errno", *l_errno(), *l_errno());
    fact("write to a timer", l_write(fd, &count, sizeof(count)) == -1 && *l_errno() == L_EINVAL, "errno", *l_errno(), *l_errno());
    fact("an unknown clock", l_timerfd_create(2, 0) == -1 && *l_errno() == L_EINVAL, "errno", *l_errno(), *l_errno());
    fact("close", !l_close(fd), "errno", *l_errno(), *l_errno());
}

/* Calls that would change the owner's Linux, by number, as the loader and the libraries make them. */
static void changes(void)
{
    static const struct { const char *what; long number, a0, a1, a2, a3; long status; } table[] = {
        {"mkdirat /root (libcuda, HOME without a directory)", NR_MKDIRAT, L_AT_FDCWD, (long)"/root", 0700, 0, -L_EACCES},
        {"mkdirat /root/.nv/ComputeCache", NR_MKDIRAT, L_AT_FDCWD, (long)"/root/.nv/ComputeCache", 0700, 0, -L_ENOENT},
        {"mkdirat /root/.cache/nvidia/ (Vulkan shader cache)", NR_MKDIRAT, L_AT_FDCWD, (long)"/root/.cache/nvidia/", 0700, 0, -L_ENOENT},
        {"mkdirat /dev/shm (POSIX shared memory)", NR_MKDIRAT, L_AT_FDCWD, (long)"/dev/shm", 01777, 0, -L_EACCES},
        {"mkdirat /dev", NR_MKDIRAT, L_AT_FDCWD, (long)"/dev", 0755, 0, -L_EEXIST},
        {"mkdirat /proc/driver/nvidia", NR_MKDIRAT, L_AT_FDCWD, (long)"/proc/driver/nvidia", 0755, 0, -L_EEXIST},
        {"mount tmpfs on /dev/shm", NR_MOUNT, (long)"tmpfs", (long)"/dev/shm", (long)"tmpfs", 0, -L_EPERM},
        {"umount2 /dev/shm", NR_UMOUNT2, (long)"/dev/shm", 0, 0, 0, -L_EPERM},
        {"mknodat /dev/nvidia9 (nvidia-modprobe-utils)", NR_MKNODAT, L_AT_FDCWD, (long)"/dev/nvidia9", 0020666, 195 << 8 | 9, -L_EACCES},
        {"mknodat /dev/nvidiactl", NR_MKNODAT, L_AT_FDCWD, (long)"/dev/nvidiactl", 0020666, 195 << 8 | 255, -L_EEXIST},
        {"fchmodat /dev/nvidiactl", NR_FCHMODAT, L_AT_FDCWD, (long)"/dev/nvidiactl", 0666, 0, -L_EPERM},
        {"fchmodat /dev/nvidia9", NR_FCHMODAT, L_AT_FDCWD, (long)"/dev/nvidia9", 0666, 0, -L_ENOENT},
        {"unlinkat /dev/nvidiactl", NR_UNLINKAT, L_AT_FDCWD, (long)"/dev/nvidiactl", 0, 0, -L_EACCES},
        {"unlinkat /tmp/absent", NR_UNLINKAT, L_AT_FDCWD, (long)"/tmp/absent", 0, 0, -L_ENOENT},
        {"symlinkat /nvidia-link", NR_SYMLINKAT, (long)"dev/nvidiactl", L_AT_FDCWD, (long)"/nvidia-link", 0, -L_EACCES},
        /* No library was seen to ask for another family: a client has no network. */
        {"socket AF_INET", NR_SOCKET, 2, 1, 0, 0, -L_EAFNOSUPPORT},
        {"unlinkat of the empty name (libcuda, before it binds an abstract name)", NR_UNLINKAT, L_AT_FDCWD, (long)"", 0, 0, -L_ENOENT},
        {"open /sys/bus/pci/rescan to write", NR_OPENAT, L_AT_FDCWD, (long)"/sys/bus/pci/rescan", 1, 0, -L_EACCES},
        {"open a device's rescan to write", NR_OPENAT, L_AT_FDCWD, (long)"/sys/bus/pci/devices/0000:01:00.0/rescan", 1, 0, -L_EACCES},
    };
    for (unsigned i = 0; i < sizeof(table) / sizeof(*table); ++i) {
        const long status = call(table[i].number, table[i].a0, table[i].a1, table[i].a2, table[i].a3);
        fact(table[i].what, status == table[i].status, "status", status, table[i].status);
    }
}

/* AF_UNIX sockets as libcuda uses them: a listener at an abstract name that it polls and closes, and connections to
 * services that are not there. Nobody outside this process can reach the listener. */
struct unix_address { unsigned short family; char path[108]; };
static void connection(const struct unix_address *name, unsigned length);
static long waited_accept;
static void *wait_accept(void *listener)
{
    waited_accept = call(NR_ACCEPT, *(int *)listener, 0, 0, 0);
    return NULL;
}
static void sockets(void)
{
    const int a = (int)call(NR_SOCKET, 1, 5 | L_O_CLOEXEC, 0, 0), b = (int)call(NR_SOCKET, 1, 5 | L_O_CLOEXEC, 0, 0);
    fact("socket AF_UNIX SOCK_SEQPACKET as libcuda calls it", a >= 0 && b >= 0 && a != b, "fd", a, b);
    struct unix_address name = {1, {0}}, got = {0, {1}};
    const unsigned length = 2 + 1 + (unsigned)snprintf(name.path + 1, sizeof(name.path) - 1, "cuda-uvmfd-%u-%d", 4026531836u, (int)getpid());
    const int one = 1;
    long args[6] = {a, 1, 16, (long)&one, sizeof(one), 0};
    fact("setsockopt SO_PASSCRED", !lkl_syscall(NR_SETSOCKOPT, args), "fd", a, 0);
    fact("accept before listen", call(NR_ACCEPT4, a, 0, 0, L_O_NONBLOCK) == -L_EINVAL, "fd", a, 0);
    fact("bind an abstract name", !call(NR_BIND, a, (long)&name, length, 0), "length", length, 0);
    fact("the same name twice", call(NR_BIND, b, (long)&name, length, 0) == -L_EADDRINUSE, "length", length, 0);
    unsigned room = sizeof(got);
    fact("getsockname", !call(NR_GETSOCKNAME, a, (long)&got, (long)&room, 0) && room == length && got.family == 1 && !memcmp(got.path, name.path, length - 2),
         "length", room, 0);
    fact("listen", !call(NR_LISTEN, a, 128, 0, 0), "fd", a, 0);
    /* accept4's SOCK_NONBLOCK is for the socket it returns: whether accept waits is the listener's own mode. */
    long mode[6] = {a, 4 /* F_SETFL */, L_O_NONBLOCK, 0, 0, 0};
    fact("nobody to accept", !lkl_syscall(25 /* fcntl */, mode) && call(NR_ACCEPT, a, 0, 0, 0) == -L_EAGAIN, "fd", a, 0);
    mode[2] = 0;
    (void)lkl_syscall(25, mode);
    struct { int fd; short events, revents; } poll = {a, 1, 0};
    const struct { int64_t s, ns; } brief = {0, 20 * 1000000};
    fact("a listener nobody reaches is never ready", call(NR_PPOLL, (long)&poll, 1, (long)&brief, 0) == 0, "revents", poll.revents, 0);
    /* Linux refuses its own listener too when nobody accepts in time; here a connection inside the process is not carried. */
    fact("connect to an abstract name nobody listens at", call(NR_CONNECT, b, (long)&(struct unix_address){1, "\0nobody-there"}, 2 + 13, 0) == -L_ECONNREFUSED, "fd", b, 0);
    static const char *const services[] = {"/run/nvidia/nsight-perf/router.provider/.sock", "/run/nvidia-mps/control", "/tmp/nvidia-mps/control"};
    for (unsigned i = 0; i < 3; ++i) {
        struct unix_address service = {1, {0}};
        snprintf(service.path, sizeof(service.path), "%s", services[i]);
        const long status = call(NR_CONNECT, b, (long)&service, 2 + (long)strlen(services[i]) + 1, 0);
        printf("LINUX_VIEW connect=%s\n", services[i]);
        fact("a service that is not there", status == -L_ENOENT, "status", status, 0);
    }
    fact("sendmsg to nobody", call(NR_SENDMSG, b, (long)&got, 0, 0) == -L_ENOTCONN, "fd", b, 0);
    /* A thread that waits in accept comes back when the listener is shut down: nothing hangs at the end. */
    pthread_t thread;
    int listener = a;
    waited_accept = 1;
    const bool started = !pthread_create(&thread, NULL, wait_accept, &listener);
    usleep(50 * 1000);
    fact("accept waits", started && waited_accept == 1, "status", waited_accept, 0);
    fact("shutdown", !call(NR_SHUTDOWN, a, 2, 0, 0), "fd", a, 0);
    if (started) pthread_join(thread, NULL);
    fact("accept ends when the listener is shut down", waited_accept == -L_EINVAL, "status", waited_accept, 0);
    fact("close", !l_close(a) && !l_close(b), "errno", *l_errno(), *l_errno());
    const int again = (int)call(NR_SOCKET, 1, 5, 0, 0);
    fact("the name is free again", again >= 0 && !call(NR_BIND, again, (long)&name, length, 0) && !l_close(again), "fd", again, 0);
    connection(&name, length);
}

struct linux_message { void *name; unsigned name_bytes, pad; void *vectors; unsigned long count; void *control; unsigned long control_bytes; int flags, pad2; };
struct linux_vector { void *base; unsigned long bytes; };
static long six(long number, long a0, long a1, long a2, long a3, long a4, long a5)
{
    long args[6] = {a0, a1, a2, a3, a4, a5};
    return lkl_syscall(number, args);
}
static long late_bytes;
static void *late_reader(void *socket)
{
    char text[16];
    late_bytes = six(NR_RECVFROM, *(int *)socket, (long)text, sizeof(text), 0, 0, 0);
    return NULL;
}

/* A connection of the process to a name it listens at itself: a real one, as on Linux. */
static void connection(const struct unix_address *name, unsigned length)
{
    const int listener = (int)call(NR_SOCKET, 1, 5 | L_O_CLOEXEC, 0, 0), client = (int)call(NR_SOCKET, 1, 5 | L_O_CLOEXEC, 0, 0);
    const int stream = (int)call(NR_SOCKET, 1, 1, 0, 0);
    struct unix_address who = {0, {1}};
    unsigned room = sizeof(who);
    struct { int fd; short events, revents; } poll = {listener, 1, 0};
    const struct { int64_t s, ns; } brief = {0, 20 * 1000000};
    fact("a listener of its own", listener >= 0 && client >= 0 && !call(NR_BIND, listener, (long)name, length, 0) && !call(NR_LISTEN, listener, 128, 0, 0), "fd", listener, 0);
    fact("another kind of socket cannot connect to it", call(NR_CONNECT, stream, (long)name, length, 0) == -L_EPROTOTYPE, "fd", stream, 0);
    fact("connect to its own listener", !call(NR_CONNECT, client, (long)name, length, 0), "fd", client, 0);
    fact("connect twice", call(NR_CONNECT, client, (long)name, length, 0) == -L_EISCONN, "fd", client, 0);
    fact("the listener is ready", call(NR_PPOLL, (long)&poll, 1, (long)&brief, 0) == 1 && (poll.revents & 1), "revents", poll.revents, 0);
    const int server = (int)call(NR_ACCEPT4, listener, (long)&who, (long)&room, L_O_CLOEXEC);
    fact("accept gives the server end, from a socket without a name", server >= 0 && room == 2 && who.family == 1, "fd", server, room);
    room = sizeof(who);
    fact("getpeername of the client is the listener's name", !call(NR_GETPEERNAME, client, (long)&who, (long)&room, 0) && room == length &&
         !memcmp(who.path, name->path, length - 2), "length", room, 0);
    /* Sequenced packets keep their boundaries; what does not fit the reader's buffer is lost and reported. */
    char text[32] = {0};
    fact("two records sent", six(NR_SENDTO, client, (long)"one", 3, 0, 0, 0) == 3 && six(NR_SENDTO, client, (long)"three", 5, 0, 0, 0) == 5, "fd", client, 0);
    struct linux_vector part = {text, 2};
    struct linux_message message = {.vectors = &part, .count = 1};
    fact("a record larger than the buffer is cut", call(NR_RECVMSG, server, (long)&message, 0, 0) == 2 && !memcmp(text, "on", 2) && (message.flags & 0x20), "flags", message.flags, 0);
    fact("the next read is the next record", six(NR_RECVFROM, server, (long)text, sizeof(text), 0, 0, 0) == 5 && !memcmp(text, "three", 5), "fd", server, 0);
    fact("nothing more yet", six(NR_RECVFROM, server, (long)text, sizeof(text), 0x40 /* MSG_DONTWAIT */, 0, 0) == -L_EAGAIN, "fd", server, 0);
    poll.fd = server; poll.events = 1 | 4; poll.revents = 0;
    fact("poll: room to write, nothing to read", call(NR_PPOLL, (long)&poll, 1, (long)&brief, 0) == 1 && poll.revents == 4, "revents", poll.revents, 0);
    /* A reader that waits is woken by the record. */
    pthread_t thread;
    int waiting = server;
    late_bytes = -1;
    const bool started = !pthread_create(&thread, NULL, late_reader, &waiting);
    usleep(30 * 1000);
    fact("a read waits for a record", started && late_bytes == -1 && l_write(client, "late", 4) == 4, "bytes", late_bytes, *l_errno());
    if (started) pthread_join(thread, NULL);
    fact("and gets it", late_bytes == 4, "bytes", late_bytes, 0);
    /* Descriptors travel as SCM_RIGHTS: a file of the owner's kernel and a file of the home, each as a second number. */
    const char *home = l_getenv("HOME");
    char path[1200];
    snprintf(path, sizeof(path), "%s/.view-passed-%d", home ? home : "", (int)getpid());
    const int owner_file = l_open("/proc/driver/nvidia/params", 0, 0), home_file = l_open(path, L_O_RDWR | L_O_CREAT | L_O_CLOEXEC, 0600);
    struct { unsigned long bytes; int level, type; int fd[2]; } rights = {16 + 8, 1, 1 /* SCM_RIGHTS */, {owner_file, home_file}};
    struct { unsigned long bytes; int level, type; int data[10]; } notes[2];
    memset(notes, 0, sizeof(notes));
    const int yes = 1;
    long args[6] = {server, 1, 16 /* SO_PASSCRED */, (long)&yes, sizeof(yes), 0};
    part = (struct linux_vector){"fds", 3};
    message = (struct linux_message){.vectors = &part, .count = 1, .control = &rights, .control_bytes = sizeof(rights)};
    fact("sendmsg with two descriptors", owner_file >= 0 && home_file >= 0 && !lkl_syscall(NR_SETSOCKOPT, args) &&
         call(NR_SENDMSG, client, (long)&message, 0, 0) == 3, "fd", owner_file, home_file);
    part = (struct linux_vector){text, sizeof(text)};
    message = (struct linux_message){.vectors = &part, .count = 1, .control = notes, .control_bytes = sizeof(notes)};
    const long got = call(NR_RECVMSG, server, (long)&message, 0, 0);
    /* The sender's identity first (SO_PASSCRED), then the descriptors. */
    const bool identity = notes[0].level == 1 && notes[0].type == 2 && notes[0].data[0] == (int)getpid();
    const int *passed = (const int *)((const char *)notes + 32 + 16);
    const bool arrived = got == 3 && message.control_bytes == 32 + 24 && identity && passed[0] >= 0 && passed[1] >= 0 && passed[0] != owner_file && passed[1] != home_file;
    fact("recvmsg: who sent it and two new numbers", arrived, "control_bytes", (long)message.control_bytes, got);
    if (arrived) {
        struct linux_stat one = {0}, two = {1};
        char line[32] = {0};
        fact("the owner's file reads through its second number", l_read(passed[0], line, sizeof(line) - 1) > 0 && !strncmp(line, "ModifyDeviceFiles", 17), "fd", passed[0], *l_errno());
        fact("the home's file is the same file", !l_fxstat(0, home_file, &one) && !l_fxstat(0, passed[1], &two) && one.st_ino == two.st_ino, "fd", passed[1], *l_errno());
        fact("the first numbers close, the second stay open", !l_close(owner_file) && !l_close(home_file) && !l_fxstat(0, passed[1], &two) && !l_close(passed[0]) && !l_close(passed[1]),
             "errno", *l_errno(), *l_errno());
        fact("and then they are gone", l_close(passed[0]) == -1 && *l_errno() == L_EBADF, "errno", *l_errno(), *l_errno());
    }
    (void)l_unlink(path);
    /* A message with a descriptor that nobody reads: closed with the connection, and the owner's count stays right. */
    const int lost = l_open("/proc/driver/nvidia/params", 0, 0);
    rights.bytes = 16 + 4; rights.fd[0] = lost;
    part = (struct linux_vector){"x", 1};
    message = (struct linux_message){.vectors = &part, .count = 1, .control = &rights, .control_bytes = 16 + 4};
    fact("a descriptor nobody will read", lost >= 0 && call(NR_SENDMSG, server, (long)&message, 0, 0) == 1 && !l_close(lost), "fd", lost, 0);
    /* The ends: one side stops writing, the other reads the end; then it closes. */
    fact("shutdown of the writing side", !call(NR_SHUTDOWN, client, 1, 0, 0) && six(NR_SENDTO, client, (long)"no", 2, 0x4000, 0, 0) == -L_EPIPE, "fd", client, 0);
    fact("the reader sees the end", six(NR_RECVFROM, server, (long)text, sizeof(text), 0, 0, 0) == 0, "fd", server, 0);
    fact("the other direction still carries", six(NR_SENDTO, server, (long)"back", 4, 0, 0, 0) == 4, "fd", server, 0);
    fact("close of the server end", !l_close(server), "errno", *l_errno(), *l_errno());
    poll.fd = client; poll.events = 1; poll.revents = 0;
    fact("poll shows the hang-up, with the records still to read", call(NR_PPOLL, (long)&poll, 1, (long)&brief, 0) == 1 && (poll.revents & 0x11) == 0x11, "revents", poll.revents, 0);
    fact("what was sent before is read, then the end", six(NR_RECVFROM, client, (long)text, sizeof(text), 0, 0, 0) == 1 &&
         six(NR_RECVFROM, client, (long)text, sizeof(text), 0, 0, 0) == 4 && six(NR_RECVFROM, client, (long)text, sizeof(text), 0, 0, 0) == 0, "fd", client, 0);
    /* A stream has no boundaries. */
    const int stream_listener = (int)call(NR_SOCKET, 1, 1, 0, 0);
    struct unix_address other = {1, "\0view-stream"};
    const bool listening = !call(NR_BIND, stream_listener, (long)&other, 2 + 12, 0) && !call(NR_LISTEN, stream_listener, 1, 0, 0) && !call(NR_CONNECT, stream, (long)&other, 2 + 12, 0);
    const int far = listening ? (int)call(NR_ACCEPT, stream_listener, 0, 0, 0) : -1;
    fact("a stream connection", far >= 0 && l_write(stream, "abc", 3) == 3 && l_write(stream, "def", 3) == 3, "fd", far, 0);
    fact("is read in any pieces", l_read(far, text, 4) == 4 && !memcmp(text, "abcd", 4) && l_read(far, text, 16) == 2 && !memcmp(text, "ef", 2), "fd", far, *l_errno());
    fact("close them all", !l_close(client) && !l_close(listener) && !l_close(stream) && !l_close(stream_listener) && (far < 0 || !l_close(far)), "errno", *l_errno(), *l_errno());
}

/* A write to an end nobody reads any more: EPIPE, and Linux's SIGPIPE through the loader. libcuda's one sendmsg
 * passes no MSG_NOSIGNAL, and no driver library in the logs installs a handler for it. */
static int pipe_signals, pipe_code, pipe_sender, program_signals;
static void pipe_handler(int number, void *info, void *context)
{
    (void)context;
    if (number == 13 && ((const int *)info)[0] == 13) { ++pipe_signals; pipe_code = ((const int *)info)[2]; pipe_sender = ((const int *)info)[4]; }
}
static void program_handler(int number) { if (number == SIGPIPE) ++program_signals; }
static void broken_pipe(void)
{
    const int listener = (int)call(NR_SOCKET, 1, 5, 0, 0), client = (int)call(NR_SOCKET, 1, 5, 0, 0);
    struct unix_address name = {1, "\0view-pipe"};
    const bool joined = !call(NR_BIND, listener, (long)&name, 2 + 10, 0) && !call(NR_LISTEN, listener, 1, 0, 0) && !call(NR_CONNECT, client, (long)&name, 2 + 10, 0);
    const int server = joined ? (int)call(NR_ACCEPT, listener, 0, 0, 0) : -1;
    fact("a connection whose reader closes", server >= 0 && !l_close(server), "fd", server, 0);
    /* No library has set an action yet: the program's own applies, as in one Linux process. */
    signal(SIGPIPE, SIG_IGN);
    fact("the program ignores SIGPIPE: only EPIPE", l_send(client, "x", 1, 0) == -1 && *l_errno() == L_EPIPE, "errno", *l_errno(), *l_errno());
    signal(SIGPIPE, program_handler);
    fact("the program's handler runs", l_send(client, "x", 1, 0) == -1 && *l_errno() == L_EPIPE && program_signals == 1, "signals", program_signals, *l_errno());
    /* A handler a library installs: Linux's siginfo for a signal sent on the writer's behalf. */
    struct { void *handler; uint64_t mask[16]; int flags, pad; void *restorer; } action = {pipe_handler, {0}, 4 /* SA_SIGINFO */, 0, NULL};
    fact("sigaction(SIGPIPE) from a library", !l_sigaction(13, &action, NULL), "errno", *l_errno(), *l_errno());
    fact("send to the closed end: EPIPE and the library's handler", l_send(client, "x", 1, 0) == -1 && *l_errno() == L_EPIPE && pipe_signals == 1 &&
         pipe_code == 0 && pipe_sender == (int)getpid() && program_signals == 1, "signals", pipe_signals, pipe_code);
    fact("MSG_NOSIGNAL: EPIPE alone", l_send(client, "x", 1, 0x4000) == -1 && *l_errno() == L_EPIPE && pipe_signals == 1, "signals", pipe_signals, *l_errno());
    struct linux_vector part = {"x", 1};
    struct linux_message message = {.vectors = &part, .count = 1};
    fact("write and sendmsg raise it too", l_write(client, "x", 1) == -1 && *l_errno() == L_EPIPE && l_sendmsg(client, &message, 0) == -1 &&
         *l_errno() == L_EPIPE && pipe_signals == 3, "signals", pipe_signals, *l_errno());
    uint64_t set[16] = {UINT64_C(1) << 12}, old[16];
    fact("blocked: EPIPE alone", !l_sigmask(0 /* SIG_BLOCK */, set, old) && l_send(client, "x", 1, 0) == -1 && *l_errno() == L_EPIPE && pipe_signals == 3 &&
         !l_sigmask(2 /* SIG_SETMASK */, old, NULL), "signals", pipe_signals, *l_errno());
    int ends[2] = {-1, -1};
    fact("a pipe whose reading end is closed", !call(59 /* pipe2 */, (long)ends, 0, 0, 0) && !l_close(ends[0]) && l_write(ends[1], "x", 1) == -1 &&
         *l_errno() == L_EPIPE && pipe_signals == 4 && !l_close(ends[1]), "signals", pipe_signals, *l_errno());
    action.handler = (void *)1; /* SIG_IGN */
    fact("a library ignores it: EPIPE alone", !l_sigaction(13, &action, NULL) && l_send(client, "x", 1, 0) == -1 && *l_errno() == L_EPIPE &&
         pipe_signals == 4 && program_signals == 1, "signals", pipe_signals, program_signals);
    signal(SIGPIPE, SIG_DFL);
    fact("close", !l_close(client) && !l_close(listener), "errno", *l_errno(), *l_errno());
}

/* libcuda's own use of that listener: a process that opens the memory handle it exported itself. On Linux the two
 * calls stay inside one process too; the lines say what the library answered and RK_SOCKET what it did on the way. */
struct ipc_handle { char reserved[64]; };
static void own_handle(void)
{
    int (*init)(unsigned) = ready_linux_cuda_symbol_v1("cuInit");
    int (*device_get)(int *, int) = ready_linux_cuda_symbol_v1("cuDeviceGet");
    int (*create)(void **, unsigned, int) = ready_linux_cuda_symbol_v1("cuCtxCreate_v2");
    int (*allocate)(uint64_t *, size_t) = ready_linux_cuda_symbol_v1("cuMemAlloc_v2");
    int (*export)(struct ipc_handle *, uint64_t) = ready_linux_cuda_symbol_v1("cuIpcGetMemHandle");
    int (*import)(uint64_t *, struct ipc_handle, unsigned) = ready_linux_cuda_symbol_v1("cuIpcOpenMemHandle_v2");
    int (*release)(uint64_t) = ready_linux_cuda_symbol_v1("cuIpcCloseMemHandle");
    int (*destroy)(void *) = ready_linux_cuda_symbol_v1("cuCtxDestroy_v2");
    if (!init || !device_get || !create || !allocate || !export || !import || !release || !destroy) { fact("libcuda's IPC entry points", false, "found", 0, 0); return; }
    int device = 0;
    void *context = NULL;
    uint64_t memory = 0, again = 0;
    struct ipc_handle handle = {{0}};
    const int started = init(0) ? -1 : device_get(&device, 0) ? -2 : create(&context, 0, device) ? -3 : allocate(&memory, 1 << 20) ? -4 : 0;
    const int exported = started ? -1 : export(&handle, memory);
    const int imported = exported ? -1 : import(&again, handle, 1 /* CU_IPC_MEM_LAZY_ENABLE_PEER_ACCESS */);
    printf("LINUX_VIEW cuda_ipc context=%d export=%d open_in_the_same_process=%d same_address=%d\n", started, exported, imported, again == memory);
    fact("libcuda exports a handle and answers an open of it in the same process", !started && exported >= 0 && imported >= 0, "open", imported, exported);
    if (!imported && again) (void)release(again);
    if (context) fact("the context ends", !destroy(context), "started", started, 0);
}



static volatile int name_go;
static char name_taken[64];
static void *name_taker(void *number)
{
    uint64_t self = 0;
    pthread_threadid_np(NULL, &self);
    *(uint64_t *)number = self;
    while (!name_go) usleep(1000);
    struct { int fd; short events, revents; } nothing = {-1, 0, 0};
    int (*l_poll)(void *, unsigned long, int) = linux_elf_test_import("poll");
    if (l_poll) (void)l_poll(&nothing, 1, 1); /* a wait, where the loader hands the name over */
    pthread_getname_np(pthread_self(), name_taken, sizeof(name_taken));
    return NULL;
}

/* POSIX shared memory of one process, and what describes the process and the Mac. */
static void own_files(void)
{
    char name[64], text[4096] = {0};
    snprintf(name, sizeof(name), "/view-probe-%d", (int)getpid());
    fact("shm_open of a name nobody made", l_shm_open(name, L_O_RDWR, 0600) == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    const int made = l_shm_open(name, L_O_RDWR | L_O_CREAT | L_O_EXCL, 0600);
    fact("shm_open creates", made >= 0 && !l_ftruncate(made, 65536) && l_write(made, "s", 1) == 1, "fd", made, *l_errno());
    fact("only once", l_shm_open(name, L_O_RDWR | L_O_CREAT | L_O_EXCL, 0600) == -1 && *l_errno() == L_EEXIST, "errno", *l_errno(), *l_errno());
    const int second = l_shm_open(name, L_O_RDWR, 0);
    struct linux_stat seen = {0};
    fact("the same memory by name", second >= 0 && !l_fxstat(0, second, &seen) && seen.st_size == 65536, "size", seen.st_size, *l_errno());
    fact("shm_unlink", !l_shm_unlink(name) && l_shm_open(name, L_O_RDWR, 0) == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    fact("unlink again", l_shm_unlink(name) == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    if (made >= 0) (void)l_close(made);
    if (second >= 0) (void)l_close(second);

    FILE *status = l_fopen("/proc/self/status", "r");
    const size_t bytes = status ? fread(text, 1, sizeof(text) - 1, status) : 0;
    if (status) fclose(status);
    char pid[32];
    snprintf(pid, sizeof(pid), "\nPid:\t%d\n", (int)getpid());
    const char *threads = strstr(text, "\nThreads:\t");
    fact("/proc/self/status from the Mac", bytes && !strncmp(text, "Name:\t", 6) && strstr(text, pid) && threads && atoi(threads + 10) >= 1 &&
         strstr(text, "\nVmRSS:\t") && strstr(text, "\nCpus_allowed_list:\t0") && !strstr(text, "Mems_allowed"), "bytes", (long)bytes, 0);
    FILE *lowest = l_fopen("/proc/sys/vm/mmap_min_addr", "r");
    unsigned long long address = 0;
    fact("/proc/sys/vm/mmap_min_addr is the end of the zero page", lowest && fscanf(lowest, "%llu", &address) == 1 && address >= 4096 &&
         !(address & 4095), "megabytes", (long)(address >> 20), 0);
    if (lowest) fclose(lowest);
    uint64_t self = 0;
    char path[96], held[64] = "";
    pthread_threadid_np(NULL, &self);
    snprintf(path, sizeof(path), "/proc/self/task/%llu/comm", (unsigned long long)self);
    FILE *comm = l_fopen(path, "wb");
    const bool named = comm && fwrite("view-probe\n", 1, 11, comm) == 11 && !fclose(comm) && !pthread_getname_np(pthread_self(), held, sizeof(held)) &&
                       !strcmp(held, "view-probe");
    fact("a thread names itself through its comm file", named, "found", comm != NULL, 0);
    comm = l_fopen(path, "r");
    fact("and reads the name back", comm && fgets(held, sizeof(held), comm) && !strcmp(held, "view-probe\n"), "found", comm != NULL, 0);
    if (comm) fclose(comm);
    snprintf(path, sizeof(path), "/proc/self/task/%llu/comm", (unsigned long long)self + 1000000);
    fact("a number that is no thread of this process", !l_fopen(path, "wb") && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    /* libcuda names the threads it starts: the name is there at once and the thread takes it when it next waits. */
    pthread_t other;
    uint64_t number = 0;
    if (!pthread_create(&other, NULL, name_taker, &number)) {
        while (!number) usleep(1000);
        snprintf(path, sizeof(path), "/proc/self/task/%llu/comm", (unsigned long long)number);
        comm = l_fopen(path, "wb");
        const bool given = comm && fwrite("cuda-EvtHandlr\n", 1, 15, comm) == 15 && !fclose(comm);
        comm = l_fopen(path, "r");
        fact("another thread's name reads back at once", given && comm && fgets(held, sizeof(held), comm) && !strcmp(held, "cuda-EvtHandlr\n"), "found", comm != NULL, 0);
        if (comm) fclose(comm);
        name_go = 1;
        pthread_join(other, NULL);
        fact("and that thread takes it when it waits", !strcmp(name_taken, "cuda-EvtHandlr"), "length", (long)strlen(name_taken), 0);
    }

    int cpus = 0;
    size_t size = sizeof(cpus);
    sysctlbyname("hw.ncpu", &cpus, &size, NULL, 0);
    FILE *package = l_fopen("/sys/devices/system/cpu/cpu0/topology/physical_package_id", "r"), *level = l_fopen("/sys/devices/system/cpu/cpu0/cache/index0/level", "r");
    fact("cpu0 topology and cache level", package && level && fgetc(package) == '0' && fgetc(level) == '1', "cpus", cpus, 0);
    if (package) fclose(package);
    if (level) fclose(level);
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_cpus", cpus - 1);
    fact("the last processor", !l_xstat(0, path, &seen) && seen.st_mode == 0100444, "cpu", cpus - 1, *l_errno());
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_cpus", cpus);
    fact("no processor after it", l_xstat(0, path, &seen) == -1 && *l_errno() == L_ENOENT, "cpu", cpus, *l_errno());
    struct { long uptime; unsigned long loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap; unsigned short procs, pad;
             unsigned long totalhigh, freehigh; unsigned unit; char rest[8]; } info = {0};
    uint64_t memory = 0;
    size = sizeof(memory);
    sysctlbyname("hw.memsize", &memory, &size, NULL, 0);
    fact("sysinfo: the Mac's memory as measured", !call(NR_SYSINFO, (long)&info, 0, 0, 0) && info.totalram == memory && info.freeram > 0 &&
         info.freeram < info.totalram && info.freeram != info.totalram / 2 && info.unit == 1 && info.procs >= 1 && info.uptime > 0 &&
         info.freeswap <= info.totalswap, "free_mb", (long)(info.freeram >> 20), 0);

    /* The list of PCI devices: there, and empty for a client. */
    fact("stat /sys/bus/pci/devices", !l_xstat(0, "/sys/bus/pci/devices", &seen) && (seen.st_mode & 0170000) == 0040000, "mode", seen.st_mode, *l_errno());
    const long list = call(NR_OPENAT, L_AT_FDCWD, (long)"/sys/bus/pci/devices", 0200000 /* O_DIRECTORY */ | 02000000, 0);
    fact("its list is empty", list >= 0 && call(NR_GETDENTS64, list, (long)text, sizeof(text), 0) == 0 && !l_close((int)list), "fd", list, 0);
    char executable[1024], resolved[1024], expected[1024];
    uint32_t room = sizeof(executable);
    fact("realpath /proc/self/exe as libcuda asks", !_NSGetExecutablePath(executable, &room) && realpath(executable, expected) &&
         l_realpath("/proc/self/exe", resolved) && !strcmp(resolved, expected), "errno", *l_errno(), *l_errno());
    FILE *profiles = l_fopen("/usr/share/nvidia/nvidia-application-profiles-620.85.02-rc", "r");
    printf("LINUX_VIEW application_profiles=%d (share/nvidia beside the profile's lib/)\n", profiles != NULL);
    fact("the package's profiles: read when the profile has them", profiles ? fgetc(profiles) != EOF : *l_errno() == L_ENOENT, "found", profiles != NULL, *l_errno());
    if (profiles) fclose(profiles);
}

int main(int argc, char **argv)
{
    (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) return 64;
    const int opened = ready_linux_cuda_open_v1();
    printf("LINUX_VIEW driver=%d\n", opened);
    if (opened || !imports()) return 65;
    home();
    changes();
    timers();
    sockets();
    own_files();
    own_handle();
    broken_pipe();

    /* Files of the owner's kernel. */
    fact("access /sys/module/nvidia/initstate", !l_access("/sys/module/nvidia/initstate", 4), "errno", *l_errno(), *l_errno());
    owner_text("/sys/module/nvidia/initstate", "live");
    owner_text("/sys/module/nvidia_uvm/initstate", "live");
    owner_text("/sys/module/nvidia_modeset/initstate", "live");
    owner_text("/proc/driver/nvidia/params", "ModifyDeviceFiles");
    owner_text("/proc/devices", "Character devices:");
    owner_text("/proc/sys/kernel/modprobe", "/");
    owner_text("/proc/meminfo", "MemTotal:");
    owner_text("/sys/devices/system/memory/block_size_bytes", NULL);
    const uint64_t before = rk_elf_requests();
    const int state = l_access("/sys/module/nvidia_uvm/initstate", 4), state_errno = *l_errno();
    fact("access nvidia_uvm/initstate asks the owner", rk_elf_requests() > before && (!state || state_errno == L_ENOENT), "status", state, state_errno);
    character_link("/dev/char/195:255", "../nvidiactl");
    character_link("/dev/char/195:0", "../nvidia0");
    /* nvidia-uvm's link has the major the kernel gave it: the libraries read it from /proc/devices, as here. */
    char devices[4096] = {0}, link[64];
    const int list = l_open("/proc/devices", 0, 0);
    const char *uvm = list >= 0 && l_read(list, devices, sizeof(devices) - 1) > 0 ? strstr(devices, " nvidia-uvm\n") : NULL;
    if (list >= 0) (void)l_close(list);
    while (uvm && uvm > devices && uvm[-1] >= '0' && uvm[-1] <= '9') --uvm;
    if (uvm) {
        struct linux_stat node, through;
        snprintf(link, sizeof(link), "/dev/char/%d:0", atoi(uvm));
        const bool there = !l_xstat(0, "/dev/nvidia-uvm", &node);
        fact("nvidia-uvm's link is there when its node is", there == !l_xstat(0, link, &through) && (!there || through.st_rdev == node.st_rdev), "major", atoi(uvm), there);
        character_link(link, "../nvidia-uvm");
    } else printf("LINUX_VIEW no nvidia-uvm in the owner's /proc/devices\n");
    refused_node("/dev/nvidia-uvm-tools"); /* the view into other processes' UVM state */
    refused_node("/dev/nvidia-modeset");
    refused_node("/dev/mods");

    /* Files that only this process can answer. */
    char executable[1024], name[1024] = {0};
    uint32_t size = sizeof(executable);
    struct stat host;
    struct linux_stat seen = {0};
    const int exe = l_open("/proc/self/exe", L_O_PATH | L_O_CLOEXEC, 0);
    fact("open /proc/self/exe as libcuda does", exe >= 0 && !_NSGetExecutablePath(executable, &size) && !stat(executable, &host) &&
         !l_fxstat(0, exe, &seen) && seen.st_ino == host.st_ino && (seen.st_mode & 0170000) == 0100000, "fd", exe, *l_errno());
    if (exe >= 0) (void)l_close(exe);
    fact("never for writing", l_open("/proc/self/exe", L_O_RDWR, 0) == -1 && *l_errno() == L_EACCES, "errno", *l_errno(), *l_errno());
    memset(&seen, 0, sizeof(seen));
    fact("stat /proc/self/ns/pid", !l_xstat(0, "/proc/self/ns/pid", &seen) && seen.st_mode == 0100444 && seen.st_ino >= 0xf0000000ul &&
         seen.st_ino <= 0xfffffffful, "ino", (long)seen.st_ino, *l_errno());
    const unsigned long pid_space = seen.st_ino;
    fact("another kind has another number", !l_xstat(0, "/proc/self/ns/net", &seen) && seen.st_ino != pid_space, "ino", (long)seen.st_ino, *l_errno());
    const long length = l_readlink("/proc/self/ns/pid", name, sizeof(name) - 1);
    char expected[64];
    snprintf(expected, sizeof(expected), "pid:[%lu]", pid_space);
    fact("readlink /proc/self/ns/pid", length > 0 && !strcmp(name, expected), "length", length, *l_errno());
    fact("another process's namespace", l_xstat(0, "/proc/1/ns/pid", &seen) == -1 && *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());
    fact("shm_open cuda_injection_path_shm", l_shm_open("/cuda_injection_path_shm", L_O_CLOEXEC | 0100000 /* O_NOFOLLOW */, 0) == -1 &&
         *l_errno() == L_ENOENT, "errno", *l_errno(), *l_errno());

    /* What a Linux with this card and this driver does not have either, or what this design leaves out (the reason
     * of each is in the document). */
    absent("/proc/driver/nvidia/gpus/0000:01:00.0/numa_status", "RM makes it only with NUMA onlining");
    absent("/sys/kernel/realtime", "a PREEMPT_RT kernel");
    absent("/usr/bin/nvidia-modprobe", "no Linux programs: the owner loads the modules");
    absent("/sbin/modprobe", "no Linux programs");
    absent("/sys/bus/pci/devices/0000:01:00.0/resource", "bus addresses and BAR positions never reach a client");
    absent("/dev/shm/cuda_injection_path_shm", "no shared memory between clients");
    absent("/etc/nvidia/nvidia-application-profiles-rc", "not installed");
    printf("LINUX_VIEW done failures=%d\n", failures);
    return failures > 100 ? 100 : failures;
}
