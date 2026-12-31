/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Host directories for the Linux libraries.
 *
 * Included by nvml_elf_probe.c (NVML_EMBEDDED) after linux_errno and the LKL
 * descriptor tracking. Linux libraries running here see LKL's filesystem: a
 * file they write lives in the kernel's memory and is gone when the process
 * ends. READY_ELF_HOST_DIRS (absolute macOS paths separated by ':') names the
 * directories they may use on the Mac instead, the shader cache Ready keeps
 * per game (__GL_SHADER_DISK_CACHE_PATH): paths under them go to the Mac's
 * filesystem, everything else stays in LKL.
 *
 * The Linux HOME is one of them (host_home below): a private directory of this
 * user on the Mac, where the drivers keep what they keep in $HOME on Linux
 * (~/.nv/ComputeCache, ~/.nv/GLCache, ~/.cache/nvidia, their profile files).
 *
 * Descriptors of host files are handed to Linux code as the host descriptor
 * plus HOST_FD_BASE, above any LKL descriptor, and every descriptor call
 * checks that range first. Flags, errno values and structures are converted
 * between glibc on Linux AArch64 and Darwin. */
#include <dirent.h>
#include <limits.h>
#include <sys/mount.h>
#include <sys/stat.h>

#define HOST_FD_BASE (1 << 24)
#define LINUX_AT_FDCWD (-100)
#define LINUX_AT_SYMLINK_NOFOLLOW 0x100
#define LINUX_AT_EMPTY_PATH 0x1000

static bool host_fd(long fd) { return fd >= HOST_FD_BASE && fd < HOST_FD_BASE + (1 << 20); }
static int host_real(long fd) { return (int)(fd - HOST_FD_BASE); }
static int host_wrap(int fd) { return fd < 0 ? fd : fd + HOST_FD_BASE; }

static struct { char path[1024]; size_t length; } host_dirs[9]; /* eight of the list and the Linux HOME */
static unsigned host_dir_count;
static pthread_once_t host_dirs_once = PTHREAD_ONCE_INIT;
static char host_home_path[1024], host_tmp_path[1024];

/* mkdir -p, every directory it makes private to this user. */
static bool host_private_directory(const char *path)
{
    char part[1024];
    const size_t length = strlen(path);
    if (path[0] != '/' || length < 2 || length >= sizeof(part)) return false;
    memcpy(part, path, length + 1);
    for (size_t i = 1; i <= length; ++i) {
        if (part[i] != '/' && part[i] != 0) continue;
        const char kept = part[i];
        part[i] = 0;
        struct stat above;
        /* A sandbox may refuse the question for a directory above the one it allows. */
        if (mkdir(part, 0700) != 0 && errno != EEXIST && (stat(part, &above) != 0 || !S_ISDIR(above.st_mode))) return false;
        part[i] = kept;
    }
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode) && access(path, R_OK | W_OK | X_OK) == 0;
}

/* The Linux HOME on the Mac. READY_ELF_HOME names it. Without it a process whose
 * Linux kernel is in another process (a client of the GPU owner) has no Linux
 * filesystem of its own to keep one in, so it takes, in this order: "home" in the
 * cache directory Ready gave this game (READY_ELF_CACHE_HOME), the Mac user's
 * Library/Caches/Ready/LinuxHome, the same in the per-user cache directory of
 * macOS. The process that holds the kernel keeps /root there, as before. */
static void host_home_load(void)
{
    char path[1024] = "";
    const char *named = getenv("READY_ELF_HOME");
    if (named && named[0] == '/' && !strstr(named, "..") && strlen(named) < sizeof(path) - 8) {
        snprintf(path, sizeof(path), "%s", named);
    }
#ifdef READY_ISOLATED_ICD_LAB
    else if (!named) {
        const char *cache = getenv("READY_ELF_CACHE_HOME"), *home = getenv("HOME");
        char real[PATH_MAX];
        if (cache && cache[0] == '/' && !strstr(cache, "..") && strlen(cache) < sizeof(path) - 16)
            snprintf(path, sizeof(path), "%s/home", cache);
        else if (home && *home && realpath(home, real) && strlen(real) < sizeof(path) - 48)
            snprintf(path, sizeof(path), "%s/Library/Caches/Ready/LinuxHome", real);
        else {
            const size_t length = confstr(_CS_DARWIN_USER_CACHE_DIR, real, sizeof(real)); /* ends with '/' */
            if (length > 1 && length < sizeof(path) - 32) snprintf(path, sizeof(path), "%sReady/LinuxHome", real);
        }
    }
#endif
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') path[--length] = 0;
    if (length < 2 || !host_private_directory(path)) {
        if (length > 1) fprintf(stderr, "ELF_HOST_HOME %s unusable errno=%d\n", path, errno);
        return;
    }
    char tmp[1024 + 8];
    /* As in the home of any Linux user: without ~/.cache NVIDIA's Vulkan driver keeps no shader cache at all
     * (it makes ~/.cache/nvidia, not ~/.cache). */
    snprintf(tmp, sizeof(tmp), "%s/.cache", path);
    (void)host_private_directory(tmp);
    snprintf(tmp, sizeof(tmp), "%s/tmp", path);
    if (host_private_directory(tmp)) memcpy(host_tmp_path, tmp, strlen(tmp) + 1);
    memcpy(host_home_path, path, length + 1);
    fprintf(stderr, "ELF_HOST_HOME %s\n", host_home_path);
}

/* READY_ELF_CACHE_HOME as it was at the first look: a hosted game's process has
 * Ready's names removed from its environment before the game runs. */
static char host_cache_path[1024];
static void host_dirs_load(void)
{
    const char *cache = getenv("READY_ELF_CACHE_HOME");
    if (cache && strlen(cache) < sizeof(host_cache_path)) memcpy(host_cache_path, cache, strlen(cache) + 1);
    const char *list = getenv("READY_ELF_HOST_DIRS");
    while (list && *list && host_dir_count < sizeof(host_dirs) / sizeof(host_dirs[0]) - 1) {
        const char *end = strchr(list, ':');
        size_t length = end ? (size_t)(end - list) : strlen(list);
        while (length > 1 && list[length - 1] == '/') --length;
        if (list[0] == '/' && length > 1 && length < sizeof(host_dirs[0].path)) {
            memcpy(host_dirs[host_dir_count].path, list, length);
            host_dirs[host_dir_count].path[length] = 0;
            host_dirs[host_dir_count].length = length;
            fprintf(stderr, "ELF_HOST_DIR %s\n", host_dirs[host_dir_count].path);
            ++host_dir_count;
        }
        list = end ? end + 1 : NULL;
    }
    host_home_load();
    if (host_home_path[0]) {
        host_dirs[host_dir_count].length = strlen(host_home_path);
        memcpy(host_dirs[host_dir_count].path, host_home_path, host_dirs[host_dir_count].length + 1);
        ++host_dir_count;
    }
}
/* The Linux HOME and its temporary directory on the Mac, or NULL: then both are in the Linux filesystem. */
static const char *host_home(void)
{
    pthread_once(&host_dirs_once, host_dirs_load);
    return host_home_path[0] ? host_home_path : NULL;
}
static const char *host_tmp(void)
{
    pthread_once(&host_dirs_once, host_dirs_load);
    return host_tmp_path[0] ? host_tmp_path : NULL;
}
/* An absolute path inside one of the host directories (no ".." component). */
static bool host_path(const char *path)
{
    if (!path || path[0] != '/') return false;
    pthread_once(&host_dirs_once, host_dirs_load);
    if (!host_dir_count) return false;
    for (const char *dots = strstr(path, ".."); dots; dots = strstr(dots + 2, ".."))
        if (dots[-1] == '/' && (dots[2] == '/' || dots[2] == 0)) return false;
    for (unsigned i = 0; i < host_dir_count; ++i)
        if (!strncmp(path, host_dirs[i].path, host_dirs[i].length) &&
            (path[host_dirs[i].length] == 0 || path[host_dirs[i].length] == '/')) return true;
    return false;
}

/* A directory of the Mac above one of the host directories, "/" too: it exists for
 * the Linux libraries as well (they make the directories of a path one by one,
 * libcuda from the first), and they can change nothing in it. */
static bool host_above(const char *path)
{
    if (!path || path[0] != '/') return false;
    pthread_once(&host_dirs_once, host_dirs_load);
    size_t length = strlen(path);
    while (length > 1 && path[length - 1] == '/') --length;
    for (unsigned i = 0; i < host_dir_count; ++i)
        if (length == 1 || (length < host_dirs[i].length && !strncmp(path, host_dirs[i].path, length) && host_dirs[i].path[length] == '/'))
            return true;
    return false;
}

/* An XDG cache must already be in the set of exported host directories.
 * Never pass the launcher's own desktop environment through to Linux. */
static char *host_cache_home(void)
{
    pthread_once(&host_dirs_once, host_dirs_load);
    return host_path(host_cache_path) ? host_cache_path : NULL;
}

/* Darwin errno -> Linux errno (identical below 35 except EDEADLK/EAGAIN). */
static int host_linux_errno(int error)
{
    switch (error) {
    case EAGAIN: return 11;
    case EDEADLK: return 35;
    case ENAMETOOLONG: return 36;
    case ENOLCK: return 37;
    case ENOSYS: return 38;
    case ENOTEMPTY: return 39;
    case ELOOP: return 40;
    case EOVERFLOW: return 75;
    case ENOTSUP: case EOPNOTSUPP: return 95;
    case ETIMEDOUT: return 110;
    case EDQUOT: return 122;
    default: return error;
    }
}
static long host_result(long result)
{
    linux_errno = result < 0 ? host_linux_errno(errno) : 0;
    return result;
}
static int host_fail(int linux_error) { linux_errno = linux_error; return -1; }

/* glibc AArch64 open flags (arm64 numbering) -> Darwin. */
static int host_open_flags(int flags)
{
    int result = flags & 3;
    if (flags & 0100) result |= O_CREAT;
    if (flags & 0200) result |= O_EXCL;
    if (flags & 0400) result |= O_NOCTTY;
    if (flags & 01000) result |= O_TRUNC;
    if (flags & 02000) result |= O_APPEND;
    if (flags & 04000) result |= O_NONBLOCK;
    if (flags & 040000) result |= O_DIRECTORY;
    if (flags & 0100000) result |= O_NOFOLLOW;
    if (flags & 02000000) result |= O_CLOEXEC;
    return result;
}
static int host_linux_status_flags(int flags)
{
    int result = flags & O_ACCMODE;
    if (flags & O_APPEND) result |= 02000;
    if (flags & O_NONBLOCK) result |= 04000;
    return result;
}
static int host_at_flags(int flags)
{
    int result = 0;
    if (flags & LINUX_AT_SYMLINK_NOFOLLOW) result |= AT_SYMLINK_NOFOLLOW;
    return result;
}
/* Directory descriptor for *at() calls on a host path. */
static int host_dirfd(int directory) { return host_fd(directory) ? host_real(directory) : AT_FDCWD; }

/* struct stat as glibc on Linux AArch64 lays it out (struct lkl_stat). */
static void host_linux_stat(const struct stat *info, void *buffer)
{
    struct lkl_stat out = {0};
    out.st_dev = (unsigned long)info->st_dev;
    out.st_ino = (unsigned long)info->st_ino;
    out.st_mode = info->st_mode;       /* S_IFMT and permission bits match */
    out.st_nlink = info->st_nlink;
    out.st_uid = info->st_uid;
    out.st_gid = info->st_gid;
    out.st_rdev = (unsigned long)info->st_rdev;
    out.st_size = info->st_size;
    out.st_blksize = info->st_blksize;
    out.st_blocks = info->st_blocks;
    out.lkl_st_atime = info->st_atimespec.tv_sec;
    out.st_atime_nsec = (unsigned long)info->st_atimespec.tv_nsec;
    out.lkl_st_mtime = info->st_mtimespec.tv_sec;
    out.st_mtime_nsec = (unsigned long)info->st_mtimespec.tv_nsec;
    out.lkl_st_ctime = info->st_ctimespec.tv_sec;
    out.st_ctime_nsec = (unsigned long)info->st_ctimespec.tv_nsec;
    memcpy(buffer, &out, sizeof(out));
}

static int host_open(const char *path, int flags, unsigned mode)
{
    return host_wrap((int)host_result(open(path, host_open_flags(flags), (mode_t)mode)));
}
static int host_openat(int directory, const char *path, int flags, unsigned mode)
{
    return host_wrap((int)host_result(openat(host_dirfd(directory), path, host_open_flags(flags), (mode_t)mode)));
}
static int host_stat_path(int directory, const char *path, void *buffer, int flags)
{
    struct stat info;
    if (host_result(fstatat(host_dirfd(directory), path, &info, host_at_flags(flags))) < 0) return -1;
    host_linux_stat(&info, buffer);
    return 0;
}
static int host_fstat(int fd, void *buffer)
{
    struct stat info;
    if (host_result(fstat(host_real(fd), &info)) < 0) return -1;
    host_linux_stat(&info, buffer);
    return 0;
}

/* fcntl: descriptor flags, status flags, duplication and record locks. */
struct linux_flock { short type, whence; int pad; long start, length; int pid, pad2; };
static int host_fcntl(int fd, int command, unsigned long argument)
{
    const int real = host_real(fd);
    switch (command) {
    case 0:     /* F_DUPFD */
    case 1030:  /* F_DUPFD_CLOEXEC */
        return host_wrap((int)host_result(fcntl(real, command ? F_DUPFD_CLOEXEC : F_DUPFD, 0)));
    case 1: return (int)host_result(fcntl(real, F_GETFD));
    case 2: return (int)host_result(fcntl(real, F_SETFD, (int)(argument & 1) ? FD_CLOEXEC : 0));
    case 3: {
        long flags = host_result(fcntl(real, F_GETFL));
        return flags < 0 ? -1 : host_linux_status_flags((int)flags);
    }
    case 4: {
        int flags = 0;
        if (argument & 02000) flags |= O_APPEND;
        if (argument & 04000) flags |= O_NONBLOCK;
        return (int)host_result(fcntl(real, F_SETFL, flags));
    }
    case 5: case 6: case 7:     /* F_GETLK, F_SETLK, F_SETLKW */
    case 36: case 37: case 38: {/* F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW: same here */
        struct linux_flock *lock = (struct linux_flock *)argument;
        if (!lock) return host_fail(EFAULT);
        struct flock host = {.l_start = lock->start, .l_len = lock->length, .l_whence = lock->whence,
                             .l_type = lock->type == 0 ? F_RDLCK : lock->type == 1 ? F_WRLCK : F_UNLCK};
        const int which = command == 5 || command == 36 ? F_GETLK : command == 6 || command == 37 ? F_SETLK : F_SETLKW;
        if (host_result(fcntl(real, which, &host)) < 0) return -1;
        if (which == F_GETLK) {
            lock->type = host.l_type == F_RDLCK ? 0 : host.l_type == F_WRLCK ? 1 : 2;
            lock->whence = host.l_whence;
            lock->start = host.l_start;
            lock->length = host.l_len;
            lock->pid = host.l_pid;
        }
        return 0;
    }
    default:
        return host_fail(EINVAL);
    }
}

/* fallocate/posix_fallocate: Darwin has neither; grow the file instead. */
static int host_allocate(int fd, long offset, long length)
{
    struct stat info;
    if (fstat(host_real(fd), &info) != 0) return host_linux_errno(errno);
    if (offset + length > info.st_size && ftruncate(host_real(fd), offset + length) != 0) return host_linux_errno(errno);
    return 0;
}

/* struct statfs as glibc on Linux AArch64 lays it out. */
struct linux_statfs { long type, bsize; unsigned long blocks, bfree, bavail, files, ffree; int fsid[2]; long namelen, frsize, flags, spare[4]; };
static int host_statfs(const char *path, void *buffer)
{
    struct statfs info;
    if (host_result(statfs(path, &info)) < 0) return -1;
    struct linux_statfs out = {.type = 0xEF53, .bsize = info.f_bsize, .blocks = info.f_blocks, .bfree = info.f_bfree,
                               .bavail = info.f_bavail, .files = info.f_files, .ffree = info.f_ffree,
                               .fsid = {info.f_fsid.val[0], info.f_fsid.val[1]}, .namelen = 255, .frsize = info.f_bsize};
    memcpy(buffer, &out, sizeof(out));
    return 0;
}
