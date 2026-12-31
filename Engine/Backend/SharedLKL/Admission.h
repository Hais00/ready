/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Channel.h"
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#ifdef READY_LKL_CONTROL_LAB
#include "RangeGrant.h"
#endif

extern char **environ;
enum { RK_GIVEN = 40 }; /* descriptors a program can get from whoever asked for it */
typedef struct {
    pid_t pid;
    RKJoin join;
    int socket;
    unsigned char *stage;
#ifdef READY_LKL_CONTROL_LAB
    mach_port_t grants;
    audit_token_t peer;
#endif
} RKAdmission;
typedef struct { int from, to; } RKDescriptor;
typedef struct {
    uint64_t generation;
    int listener;
    struct sockaddr_un address;
    char *program;
    char **args;
    char **env;
    int wait_ms; /* for the connection, 0: 15 s */
    bool whole_app; /* wait as long as the program lives */
    /* For a program that another process asked for: exactly these descriptors, its
     * working directory and its process group. None: output only, like this one. */
    const RKDescriptor *give;
    unsigned gives;
    int directory;
    pid_t group;
} RKServer;

/* Returns the descriptor of the new stage, or -1. */
static int new_stage(RKAdmission *w)
{
    char name[28] = "/rk";
    unsigned char random[12];
    const char digits[] = "0123456789abcdef";
    arc4random_buf(random, sizeof(random));
    for (unsigned i = 0; i < sizeof(random); ++i) {
        name[3 + i * 2] = digits[random[i] >> 4];
        name[4 + i * 2] = digits[random[i] & 15];
    }
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return -1;
    if (shm_unlink(name) || ftruncate(fd, RK_STAGE)) { close(fd); return -1; }
    void *region = mmap(NULL, RK_STAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (region == MAP_FAILED) { close(fd); return -1; }
    w->stage = region;
    address_tag(&w->join.hello, region, w->join.address_tag);
    return fd;
}

static int launch(RKAdmission *m, RKServer *s, int page, int private_socket)
{
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;
    if (posix_spawnattr_init(&attr)) return -1;
    if (posix_spawn_file_actions_init(&actions)) { posix_spawnattr_destroy(&attr); return -1; }
    /* Allocate scratch descriptor numbers distinct from every target. */
    int above = 5, scratch[RK_GIVEN + 2];
    for (unsigned i = 0; i < s->gives; ++i) if (s->give[i].to >= above) above = s->give[i].to + 1;
    for (unsigned i = 0; i < s->gives; ++i) scratch[i] = fcntl(s->give[i].from, F_DUPFD_CLOEXEC, above);
    scratch[s->gives] = fcntl(private_socket, F_DUPFD_CLOEXEC, above);
    scratch[s->gives + 1] = fcntl(page, F_DUPFD_CLOEXEC, above);
    sigset_t defaults, none; /* the owner handles these, its program starts as usual */
    sigemptyset(&none);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGHUP);
    sigaddset(&defaults, SIGPIPE);
    const short group = s->group ? POSIX_SPAWN_SETPGROUP : 0;
    int error = posix_spawnattr_setsigdefault(&attr, &defaults) || posix_spawnattr_setsigmask(&attr, &none) ||
        (group && posix_spawnattr_setpgroup(&attr, s->group)) ||
        posix_spawnattr_setflags(&attr, (short)(POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF |
                                                POSIX_SPAWN_SETSIGMASK | group));
    if (!s->gives) error = error || posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO) ||
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    else error = error || posix_spawn_file_actions_addfchdir_np(&actions, s->directory);
#pragma clang diagnostic pop
    for (unsigned i = 0; i < s->gives + 2; ++i) {
        const int to = i < s->gives ? s->give[i].to : 3 + (int)(i - s->gives);
        error = error || scratch[i] < 0 || posix_spawn_file_actions_adddup2(&actions, scratch[i], to);
    }
#ifdef READY_LKL_CONTROL_LAB
    if (!error) error = rk_grants_open(&m->grants);
    if (!error) error = rk_grants_inherit(&attr, m->grants);
#endif
    if (!error) error = posix_spawn(&m->pid, s->program, &actions, &attr, s->args, s->env ? s->env : environ);
    for (unsigned i = 0; i < s->gives + 2; ++i) if (scratch[i] >= 0) close(scratch[i]);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (error) {
        m->pid = 0;
        fprintf(stderr, "RK_ADMIT start=%d\n", error);
    }
    return error;
}

static void new_join(RKServer *s, RKAdmission *w, unsigned role, unsigned flags)
{
    w->socket = -1;
    w->join = (RKJoin){.hello = {RK_VERSION, sizeof(RKJoin), s->generation, token(), {0}, {0}, role, 0},
                       .flags = flags, .revision = 1};
    arc4random_buf(w->join.hello.challenge, sizeof(w->join.hello.challenge));
    strlcpy(w->join.hello.path, s->address.sun_path, sizeof(w->join.hello.path));
}

/* Starts the program, with its half of the admission in descriptors 3 and 4. */
static int rk_start(RKServer *s, RKAdmission *w, unsigned role, unsigned flags)
{
    new_join(s, w, role, flags);
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, channel)) return 1;
    int stage = new_stage(w);
    bool ok = stage >= 0 && rk_deadline(channel[0], 10) && rk_deadline(channel[1], 10) &&
              !launch(w, s, stage, channel[1]);
    if (stage >= 0) close(stage);
    close(channel[1]);
    if (ok) ok = send_all(channel[0], &w->join, sizeof(w->join));
    close(channel[0]);
    return ok ? 0 : 2;
}

/* Somebody is at the door. Only that program, in this very execution, gets in. */
static int rk_meet(RKServer *s, RKAdmission *w)
{
    int fd = accept(s->listener, NULL, NULL);
    if (fd < 0) return 4;
    w->socket = fd;
    RKJoin reply;
    if (!rk_deadline(fd, 10) || !trusted(fd, w->pid, s->program) ||
        !recv_all(fd, &reply, sizeof(reply)) || timingsafe_bcmp(&reply, &w->join, sizeof(reply))) return 5;
#ifdef READY_LKL_CONTROL_LAB
    /* The kernel's identity for this execution, pid version included. */
    socklen_t audit = sizeof(w->peer);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &w->peer, &audit) || audit != sizeof(w->peer)) return 7;
#endif
    memset(w->join.hello.challenge, 0, sizeof(w->join.hello.challenge));
    if (!rk_deadline(fd, 90)) return 6;
    return 0;
}

__attribute__((unused)) static int rk_admit(RKServer *s, RKAdmission *m, unsigned role, unsigned flags)
{
    int rc = rk_start(s, m, role, flags);
    if (rc) return rc;
    /* SO_RCVTIMEO does not bound accept() on Darwin. */
    struct pollfd listener = {s->listener, POLLIN, 0};
    int ready;
    if (s->whole_app) {
        /* Ready asks for the card when its user starts a game. Wait for that
         * or for the end of the app, which is left for the caller to reap. */
        siginfo_t gone = {0};
        do ready = poll(&listener, 1, 1000);
        while ((!ready || (ready < 0 && errno == EINTR)) &&
               !waitid(P_PID, (id_t)m->pid, &gone, WEXITED | WNOHANG | WNOWAIT) && !gone.si_pid);
    } else do { ready = poll(&listener, 1, s->wait_ms ? s->wait_ms : 15000); } while (ready < 0 && errno == EINTR);
    if (ready != 1 || listener.revents != POLLIN) return 3;
    return rk_meet(s, m);
}
