/* SPDX-License-Identifier: GPL-3.0-only */
/* Host test of elf_host_files.inc (no LKL, no GPU):
 *   clang -std=c11 -Wall -Wextra -fsanitize=address,undefined -I../src \
 *     elf_host_files_test.c -o /tmp/elf_host_files_test && /tmp/elf_host_files_test
 * The Linux HOME of a process whose kernel is elsewhere, one choice per run:
 *   clang ... -DREADY_ISOLATED_ICD_LAB elf_host_files_test.c -o /tmp/elf_host_home_test
 *   for how in cache home relative; do /tmp/elf_host_home_test $how; done
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static _Thread_local int linux_errno;
/* struct lkl_stat (asm-generic, 64-bit): glibc's struct stat on Linux AArch64. */
struct lkl_stat {
    unsigned long st_dev, st_ino;
    unsigned int st_mode, st_nlink, st_uid, st_gid;
    unsigned long st_rdev, __pad1;
    long st_size;
    int st_blksize, __pad2;
    long st_blocks, lkl_st_atime;
    unsigned long st_atime_nsec;
    long lkl_st_mtime;
    unsigned long st_mtime_nsec;
    long lkl_st_ctime;
    unsigned long st_ctime_nsec;
    unsigned int __unused4, __unused5;
};
#include "elf_host_files.inc"

static int failures;
#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #condition); ++failures; } } while (0)

#ifdef READY_ISOLATED_ICD_LAB
/* Without READY_ELF_HOME: in the game's cache directory, else in the Mac user's caches. */
static int chosen_home(const char *how)
{
    char made[] = "/tmp/elf-home-XXXXXX", root[PATH_MAX], expected[PATH_MAX + 64], cache[PATH_MAX + 8];
    if (!mkdtemp(made) || !realpath(made, root) || chdir(root)) return 2;
    unsetenv("READY_ELF_HOME");
    unsetenv("READY_ELF_HOST_DIRS");
    unsetenv("READY_ELF_CACHE_HOME");
    snprintf(cache, sizeof(cache), "%s/game", root);
    if (!strcmp(how, "cache")) {
        setenv("READY_ELF_CACHE_HOME", cache, 1);
        setenv("HOME", "/nonexistent", 1);
        snprintf(expected, sizeof(expected), "%s/home", cache);
    } else {
        setenv("HOME", !strcmp(how, "relative") ? "." : root, 1);
        snprintf(expected, sizeof(expected), "%s/Library/Caches/Ready/LinuxHome", root);
    }
    struct stat info;
    CHECK(host_home() && !strcmp(host_home(), expected));
    CHECK(!stat(expected, &info) && S_ISDIR(info.st_mode) && (info.st_mode & 0777) == 0700);
    CHECK(host_path(expected) && host_above(root) && host_above("/") && !host_above(expected) && !host_path(root));
    CHECK(host_tmp() && !strncmp(host_tmp(), expected, strlen(expected)) && !stat(host_tmp(), &info) && S_ISDIR(info.st_mode));
    if (!strcmp(how, "cache")) CHECK(host_cache_home() == NULL); /* the list does not name it: only the home inside is exported */
    char command[PATH_MAX + 16];
    snprintf(command, sizeof(command), "rm -rf '%s'", root);
    if (system(command)) return 2;
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("elf_host_home %s: all checks passed\n", how);
    return 0;
}
#endif

int main(int argc, char **argv)
{
#ifdef READY_ISOLATED_ICD_LAB
    if (argc == 2) return chosen_home(argv[1]);
#else
    (void)argc; (void)argv;
#endif
    char root[] = "/tmp/elf-host-XXXXXX";
    if (!mkdtemp(root)) return 2;
    /* The Linux HOME that READY_ELF_HOME names: made private, exported with the list. */
    char home[1100], deep[1200];
    snprintf(home, sizeof(home), "%s-home/a/b", root);
    setenv("READY_ELF_HOME", home, 1);
    char other[1100], list[2300];
    snprintf(other, sizeof(other), "%sx", root);  /* a sibling sharing the prefix */
    snprintf(list, sizeof(list), "%s/:/nonexistent/second", root);
    setenv("READY_ELF_HOST_DIRS", list, 1);

    char path[1200], nested[1200];
    snprintf(path, sizeof(path), "%s/GLCache", root);
    snprintf(nested, sizeof(nested), "%s/GLCache/../../etc/passwd", root);
    CHECK(host_path(root));
    CHECK(host_path(path));
    CHECK(!host_path(other));
    CHECK(!host_path(nested));
    CHECK(!host_path("relative/path"));
    CHECK(!host_path("/root/.nv/GLCache"));
    CHECK(host_path("/nonexistent/second/a"));
    struct stat made;
    CHECK(host_home() && !strcmp(host_home(), home) && !stat(home, &made) && S_ISDIR(made.st_mode) && (made.st_mode & 0777) == 0700);
    snprintf(deep, sizeof(deep), "%s/.nv/ComputeCache", home);
    CHECK(host_path(home) && host_path(deep) && !host_above(home) && !host_above(deep));
    snprintf(deep, sizeof(deep), "%s-home/a", root);
    CHECK(host_above(deep) && host_above("/") && host_above("/tmp") && host_above("/tmp/") && !host_path(deep));
    snprintf(deep, sizeof(deep), "%s-home/a/bb", root);
    CHECK(!host_above(deep) && !host_path(deep) && !host_above("/tm") && !host_above("relative"));
    snprintf(deep, sizeof(deep), "%s/tmp", home);
    CHECK(host_tmp() && !strcmp(host_tmp(), deep) && !stat(deep, &made) && S_ISDIR(made.st_mode));
    CHECK(host_private_directory(home) && !host_private_directory("relative/x") && !host_private_directory("/dev/null/x"));

    unsetenv("READY_ELF_CACHE_HOME");
    CHECK(!host_cache_home());
    setenv("READY_ELF_CACHE_HOME", root, 1);
    CHECK(host_cache_home() && !strcmp(host_cache_home(), root));
    setenv("READY_ELF_CACHE_HOME", other, 1);
    CHECK(!host_cache_home());
    setenv("READY_ELF_CACHE_HOME", nested, 1);
    CHECK(!host_cache_home());
    unsetenv("READY_ELF_CACHE_HOME");

    /* Directory, then a file created with glibc's flags (O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC). */
    CHECK(mkdir(path, 0700) == 0);
    char file[1300];
    snprintf(file, sizeof(file), "%s/index", path);
    int fd = host_open(file, 2 | 0100 | 0200 | 02000000, 0600);
    CHECK(fd >= HOST_FD_BASE && host_fd(fd));
    CHECK(fcntl(host_real(fd), F_GETFD) & FD_CLOEXEC);
    CHECK(host_open(file, 2 | 0100 | 0200, 0600) == -1 && linux_errno == EEXIST);
    CHECK(write(host_real(fd), "hello", 5) == 5);

    struct lkl_stat info;
    CHECK(host_fstat(fd, &info) == 0 && info.st_size == 5 && (info.st_mode & 0170000) == 0100000);
    CHECK(host_stat_path(LINUX_AT_FDCWD, file, &info, 0) == 0 && info.st_size == 5);
    CHECK(host_stat_path(LINUX_AT_FDCWD, path, &info, 0) == 0 && (info.st_mode & 0170000) == 0040000);
    char missing[1400];
    snprintf(missing, sizeof(missing), "%s/absent", path);
    CHECK(host_stat_path(LINUX_AT_FDCWD, missing, &info, 0) == -1 && linux_errno == ENOENT);

    /* fcntl: status flags back in Linux numbering, record locks both ways. */
    CHECK(host_fcntl(fd, 3, 0) == 2);
    CHECK(host_fcntl(fd, 4, 02000) == 0 && (host_fcntl(fd, 3, 0) & 02000));
    struct linux_flock lock = {.type = 1, .whence = SEEK_SET, .start = 0, .length = 0};
    CHECK(host_fcntl(fd, 6, (unsigned long)&lock) == 0);
    struct linux_flock query = {.type = 1, .whence = SEEK_SET};
    CHECK(host_fcntl(fd, 5, (unsigned long)&query) == 0 && query.type == 2 /* F_UNLCK: own lock */);
    lock.type = 2;
    CHECK(host_fcntl(fd, 6, (unsigned long)&lock) == 0);
    int copy = host_fcntl(fd, 1030, 0);
    CHECK(host_fd(copy) && close(host_real(copy)) == 0);

    /* Growing allocation, a shared mapping of the host file, statfs. */
    CHECK(host_allocate(fd, 0, 65536) == 0);
    CHECK(host_fstat(fd, &info) == 0 && info.st_size == 65536);
    char *map = mmap(NULL, 65536, PROT_READ, MAP_SHARED, host_real(fd), 0);
    CHECK(map != MAP_FAILED && !memcmp(map, "hello", 5));
    if (map != MAP_FAILED) munmap(map, 65536);
    struct linux_statfs fs;
    CHECK(host_statfs(path, &fs) == 0 && fs.bsize > 0 && fs.blocks > 0 && fs.namelen == 255);

    /* openat relative to a host directory descriptor. */
    int dir = host_open(path, 0 | 040000 /* O_DIRECTORY */, 0);
    CHECK(host_fd(dir));
    int again = host_openat(dir, "index", 0, 0);
    char text[6] = {0};
    CHECK(host_fd(again) && read(host_real(again), text, 5) == 5 && !strcmp(text, "hello"));
    CHECK(host_stat_path(dir, "index", &info, LINUX_AT_SYMLINK_NOFOLLOW) == 0 && info.st_size == 65536);
    close(host_real(again));
    close(host_real(dir));
    close(host_real(fd));

    CHECK(host_linux_errno(EAGAIN) == 11 && host_linux_errno(ENOTEMPTY) == 39 && host_linux_errno(ENOENT) == 2);
    CHECK(host_open_flags(0100 | 01000 | 1) == (O_CREAT | O_TRUNC | O_WRONLY));

    unlink(file);
    rmdir(path);
    rmdir(root);
    rmdir(deep);
    snprintf(deep, sizeof(deep), "%s/.cache", home);
    CHECK(rmdir(deep) == 0); /* made with the home */
    rmdir(home);
    snprintf(deep, sizeof(deep), "%s-home/a", root);
    rmdir(deep);
    snprintf(deep, sizeof(deep), "%s-home", root);
    rmdir(deep);
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("elf_host_files: all checks passed\n");
    return 0;
}
