/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
/* Private synthetic RPC schema. Host and peer are independent arm64
 * executables. No Darwin or Linux FD, pointer or ioctl on the wire. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

enum { VERSION = 1, SHM_SIZE = 2 * 65536, PAYLOAD_OFFSET = 65536 + 4096, PAYLOAD_SIZE = 8192 };
enum Node { NO_NODE, CONTROL, GPU, UVM, MODESET, RENDER, PRIMARY, MODS, PARAMS, INITSTATE, NODE_COUNT };
enum Op { PROBE = 1, MAKE_EVENT, DUP_EVENT, DROP, WAIT, POST, MAP_TEST, MAPPED, VERIFY,
          TEST_FOREIGN_ID, GRANT_EVENT, ACCEPT_EVENT, CLOSE_SESSION };
enum { TO_OWNER = 1, FROM_OWNER = 2 };
typedef struct {
    uint32_t version, size;
    uint64_t generation, client;
    unsigned char challenge[32];
    char path[104];
    uint32_t role, reserved;
} Hello;
typedef struct {
    uint32_t version, size, op, direction;
    uint64_t generation, client, serial, resource, offset, length;
} Request;
typedef struct {
    uint32_t version, size;
    uint64_t generation, serial, token;
    int32_t status;
    uint32_t reserved;
    char mapping[28];
    unsigned char digest[32];
} Reply;
_Static_assert(sizeof(Request) == 64 && sizeof(Reply) == 104, "service ABI");
static inline bool send_all(int fd, const void *input, size_t count)
{
    const char *p = (const char *)input;
    while (count) {
        ssize_t n = send(fd, p, count, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        count -= (size_t)n;
    }
    return true;
}
static inline bool recv_all(int fd, void *target, size_t count)
{
    char *p = (char *)target;
    while (count) {
        ssize_t n = recv(fd, p, count, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        count -= (size_t)n;
    }
    return true;
}
static inline void deadline_socket(int fd)
{
    struct timeval limit = {15, 0};
    assert(!fcntl(fd, F_SETFD, FD_CLOEXEC));
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)));
    assert(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)));
}
static inline bool trusted(int fd, pid_t expected, const char *exe)
{
    pid_t pid = -1;
    uid_t uid;
    gid_t gid;
    socklen_t bytes = sizeof(pid);
    char path[PROC_PIDPATHINFO_MAXSIZE], approved[PATH_MAX];
    struct stat input, actual;
    if (getpeereid(fd, &uid, &gid) || uid != geteuid() ||
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &bytes) || pid <= 0 || pid != expected ||
        proc_pidpath(pid, path, sizeof(path)) <= 0 || !realpath(exe, approved) ||
        strcmp(path, approved) || stat(path, &actual) || stat(approved, &input)) return false;
    return S_ISREG(input.st_mode) && input.st_uid == uid && !(input.st_mode & 022) &&
           input.st_dev == actual.st_dev && input.st_ino == actual.st_ino;
}
static inline void address_tag(const Hello *h, const void *local, unsigned char out[32])
{
    /* Test equality without exporting a usable VA. */
    unsigned char material[40];
    memcpy(material, h->challenge, 32);
    memcpy(material + 32, &local, 8);
    CC_SHA256(material, sizeof(material), out);
}
static inline uint64_t token(void)
{
    uint64_t value;
    do { arc4random_buf(&value, sizeof(value)); } while (!value);
    return value;
}
