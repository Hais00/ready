/* SPDX-License-Identifier: GPL-3.0-only */
/* Linux x86-64 guest. Wine's alternate loader sends the newly created
 * Windows process's server socket and arguments. Only the renderer takes
 * the original FEX slot. No native handle or host pointer crosses into Wine. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WINE "/opt/wine/bin/wine"
#define WINESERVER "/opt/wine/bin/wineserver"
enum { load_wine = 0x52c17355, accepted = load_wine + 1, limit = 1024 * 1024 };

static int read_all(int fd, void *target, size_t count)
{
    char *out = target;
    while (count) {
        ssize_t got = read(fd, out, count);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        out += got;
        count -= got;
    }
    return 0;
}

static char **strings(int fd, size_t reserved)
{
    uint64_t count;
    if (read_all(fd, &count, sizeof(count)) || !count || count > limit) return NULL;
    char *data = malloc(count);
    if (!data || read_all(fd, data, count) || data[count-1]) return NULL;
    char **list = calloc(4097 + reserved, sizeof(*list));
    if (!list) return NULL;
    for (size_t pos = 0, i = 0; pos < count; ++i) {
        if (i == 4096) return NULL;
        list[i + reserved] = data + pos;
        pos += strlen(data + pos) + 1;
    }
    return list;
}

static int receive_fds(int fd, int *fds)
{
    char dummy;
    struct iovec vec = { &dummy, 1 };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(5 * sizeof(int))]; } control;
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1, .msg_control = control.bytes,
                          .msg_controllen = sizeof(control.bytes) };
    ssize_t got;
    do got = recvmsg(fd, &msg, 0); while (got < 0 && errno == EINTR);
    if (got != 1 || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || CMSG_NXTHDR(&msg, c) ||
        (c->cmsg_len != CMSG_LEN(4 * sizeof(int)) && c->cmsg_len != CMSG_LEN(5 * sizeof(int)))) return -1;
    memcpy(fds, CMSG_DATA(c), c->cmsg_len - CMSG_LEN(0));
    return 0;
}

static int enter_child(int fd, const char *target)
{
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || size != sizeof(peer) ||
        peer.uid != geteuid() || peer.pid <= 0) return 78;
    struct timeval timeout = { .tv_sec = 5 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) return 78;
    uint32_t type;
    uint64_t cwd;
    if (read_all(fd, &type, sizeof(type)) || type != load_wine ||
        read_all(fd, &cwd, sizeof(cwd)) || cwd) return 71;
    char **env = strings(fd, 0);
    char **args = strings(fd, 1);
    int fds[5] = {-1,-1,-1,-1,-1};
    if (!env || !args || !args[1] || !args[1][0]) return 72;
    const char *name = args[1];
    for (const char *p = name; *p; ++p) if (*p == '/' || *p == '\\') name = p+1;
    if (receive_fds(fd, fds)) return 72;
    if (strcasecmp(name, target)) {
        // Consume the entire request before declining it. Otherwise Wine
        // could still be writing SCM_RIGHTS when the socket closes.
        for (int i = 0; i < 5; ++i) if (fds[i] >= 0) close(fds[i]);
        const uint32_t declined = 0;
        (void)send(fd, &declined, sizeof(declined), MSG_NOSIGNAL);
        return 73;
    }
    struct stat server;
    if (fds[3] < 3 || fstat(fds[3], &server) || !S_ISSOCK(server.st_mode)) return 78;
    if (clearenv()) return 74;
    for (size_t i = 0; env[i]; ++i) {
        if (!strchr(env[i], '=') || putenv(env[i])) return 74;
    }
    unsetenv("CX_ALT_LOADER_SOCKET");
    unsetenv("READY_WINE_SLOT_IMAGE");
    unsetenv("WINE_WAIT_CHILD_PIPE");
    char number[32];
    snprintf(number, sizeof(number), "%d", fds[3]);
    if (setenv("WINESERVERSOCKET", number, 1) || setenv("WINELOADERNOEXEC", "1", 1)) return 74;
    if (fds[4] >= 0) {
        snprintf(number, sizeof(number), "%d", fds[4]);
        if (setenv("WINE_WAIT_CHILD_PIPE", number, 1)) return 74;
    }
    for (int i=0; i<3; ++i) {
        if (fds[i] < 3 || dup2(fds[i], i) < 0) return 75;
        close(fds[i]);
    }
    args[0] = WINE;
    uint32_t response = accepted;
    if (send(fd, &response, sizeof(response), MSG_NOSIGNAL) != sizeof(response)) return 76;
    close(fd);
    fprintf(stderr, "READY_WINE_SLOT child=accepted linux_pid=%d\n", (int)getpid());
    execv(WINE, args);
    return 77;
}

static int launch_wine(char **argv)
{
    argv[1] = WINE;
    execv(WINE, argv + 1);
    return 68;
}

static int wait_for(pid_t child, int *status)
{
    pid_t rc;
    do rc = waitpid(child, status, 0); while (rc < 0 && errno == EINTR);
    return rc == child ? 0 : -1;
}

/* This process is the first of its family, so Wine's orphans are its
 * children and anti-cheat modules read its /proc entry. A launcher may
 * return before the program it started: stay until Wine has no process
 * left. A joined family belongs to its provider, which is still running. */
static int finish_launcher(pid_t launcher, int reaped, int status, int shared)
{
    if (!reaped && wait_for(launcher, &status)) return 70;
    if (!shared) {
        int ended;
        pid_t last = fork();
        if (!last) {
            execl(WINESERVER, WINESERVER, "-w", (char *)NULL);
            _exit(1);
        }
        if (last > 0) (void)wait_for(last, &ended);
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 70;
}

/* The ordinary launch, with this process still there as its parent. */
static int supervise_wine(char **argv, int shared)
{
    if (shared) return launch_wine(argv);
    pid_t launcher = fork();
    if (!launcher) _exit(launch_wine(argv));
    return launcher < 0 ? launch_wine(argv) : finish_launcher(launcher, 0, 0, shared);
}

int main(int argc, char **argv)
{
    /* A joining client must not add rules to the Steam provider's registry.
     * Its socket is private to the original launch and only a matching
     * request is accepted. A declined request uses Wine's ordinary fork. */
    const int shared = argc > 1 && !strcmp(argv[1], "--shared");
    if (shared) { ++argv; --argc; }
    if (argc < 3) return 64;
    size_t length = strlen(argv[1]);
    if (length <= 4 || length > 128 || strcasecmp(argv[1]+length-4, ".exe") ||
        strspn(argv[1], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._- ") != length) return 64;
    int status = 0;
    if (!shared) {
        char stem[129];
        memcpy(stem, argv[1], length - 4);
        stem[length - 4] = 0;
        pid_t setup = fork();
        if (!setup) {
            execl(WINE, WINE, "Z:\\opt\\ready-vulkan\\ready-filter.exe", stem, (char *)NULL);
            _exit(1);
        }
        if (setup < 0) return supervise_wine(argv, shared);
        if (wait_for(setup, &status) || !WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "READY_WINE_SLOT fallback=filter\n");
            return supervise_wine(argv, shared);
        }
    }
    uint64_t token;
    if (getrandom(&token, sizeof(token), 0) != sizeof(token)) return supervise_wine(argv, shared);
    struct sockaddr_un path = { .sun_family = AF_UNIX };
    snprintf(path.sun_path, sizeof(path.sun_path), "/tmp/ready-%016llx", (unsigned long long)token);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0) return supervise_wine(argv, shared);
    if (bind(listener, (struct sockaddr *)&path, sizeof(path))) {
        close(listener);
        return supervise_wine(argv, shared);
    }
    if (listen(listener, 1)) {
        close(listener);
        unlink(path.sun_path);
        return supervise_wine(argv, shared);
    }
    pid_t launcher = fork();
    if (launcher == 0) {
        close(listener);
        if (setenv("READY_WINE_SLOT_IMAGE", argv[1], 1) ||
            setenv("CX_ALT_LOADER_SOCKET", path.sun_path, 1)) _exit(67);
        _exit(launch_wine(argv));
    }
    if (launcher < 0) {
        close(listener);
        unlink(path.sun_path);
        return supervise_wine(argv, shared);
    }
    fprintf(stderr, "READY_WINE_SLOT linux_pid=%d launcher=%d\n", (int)getpid(), (int)launcher);
    int fd = -1;
    // A bootstrap may exit before another process in its family starts
    // the renderer. The host still supervises and can cancel the family.
    int grace = -1, reaped = 0;
    for (int i=0; i<1200 && grace != 0; ++i) {
        struct pollfd poller = { .fd=listener, .events=POLLIN };
        int n = poll(&poller, 1, 100);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) break;
        if (n > 0) {
            fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
            break;
        }
        if (grace > 0) --grace;
        else if (waitpid(launcher, &status, WNOHANG) == launcher) {
            reaped = 1;
            if (!WIFEXITED(status) || WEXITSTATUS(status)) break;
            grace = 300;
        }
    }
    close(listener);
    unlink(path.sun_path);
    // Once the launcher exists never start it again. Keep the guest
    // lifetime open when Wine took its normal process-creation route.
    if (fd < 0) return finish_launcher(launcher, reaped, status, shared);
    int code = enter_child(fd, argv[1]);
    if (code == 73) {
        close(fd);
        fprintf(stderr, "READY_WINE_SLOT fallback=unmatched\n");
        return finish_launcher(launcher, reaped, status, shared);
    }
    fprintf(stderr, "READY_WINE_SLOT failed=%d errno=%d\n", code, errno);
    return code;
}
