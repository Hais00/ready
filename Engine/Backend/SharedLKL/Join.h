/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * What a program that wants to use the card's owner and the owner's service say to
 * each other. ReadyGPUOwner --join is the one side, ReadyGPUOwner --service the other.
 * The program itself is not involved: it is a child of the service, or a title that
 * Ready starts as always and that comes to a door of its own. */
#pragma once
#include <sys/wait.h>
#include "lab_service.h"
#include <mach/mach.h>

enum { RK_JOIN_VERSION = 0x524a0003, RK_JOIN_EXTRA = 32, RK_JOIN_TEXT = 4 << 20, RK_JOIN_STRINGS = 16384 };
enum { RK_ROLE_LIBRARY = 1, RK_ROLE_GAME = 2, RK_ROLE_RECORDER = 16 }; /* the ranks of Scanout.h */
enum { RK_KIND_PROGRAM, RK_KIND_FAMILY, RK_KIND_TITLE };

/* With it travel the working directory, descriptors 0 to 2 and `extra` more, then
 * `bytes` of text: the program, its arguments and its environment, each with its zero.
 * A title brings no descriptor and no environment, only its executable and that file's
 * code directory hash. */
typedef struct {
    uint32_t version, size, role, arguments, variables, extra, bytes, kind;
    int32_t number[RK_JOIN_EXTRA];
} RKJoinRequest;

/* RK_KIND_FAMILY: the program itself never asks for the card. Each process that descends
 * from it by fork() alone can, with a session of its own (READY_SHARED_FAMILY is the door).
 * It stays at the door until it is told a number, sends that number with the right it
 * inherited, and gets its stage, its port and its admission. */
typedef struct { uint32_t version, size; uint64_t nonce; } RKFamilyTurn;
enum { RK_FAMILY_VERSION = 0x52460001, RK_FAMILY_MOST = 24 };

/* RK_KIND_TITLE: ReadySessionHost starts the title, so it inherits nothing from here
 * (READY_SHARED_DOOR is the door, for one visitor). When the service has verified the
 * running code it says a number and the name of a port that lives for this one exchange.
 * The number goes there, the right to the title's own port comes back, and the kernel's
 * trailer shows each side that the other is the process at the end of the socket. */
typedef struct { uint32_t version, size; uint64_t nonce; char name[48]; } RKTitleTurn;
enum { RK_TITLE_VERSION = 0x52540001, RK_TITLE_RIGHT_MS = 9000, RK_CODE_HASH = 20 };
#ifndef RK_TITLE_MS
#define RK_TITLE_MS 180000 /* how long a door waits for its title */
#endif

enum RKJoinKind {
    RK_JOIN_SIGNAL = 1, /* to the service: pass this signal on */
    RK_JOIN_READY,      /* the service listens to this one now */
    RK_JOIN_STARTED,    /* the program's pid */
    RK_JOIN_REFUSED,    /* one of RKJoinReason */
    RK_JOIN_ENDED,      /* waitpid()'s status, 0 for a title: the service is not its parent */
    RK_JOIN_DOOR,       /* the length of the door's path, which follows */
    RK_JOIN_ADMITTED,   /* the title's pid */
};
enum RKJoinReason {
    RK_JOIN_BAD_REQUEST = 1, RK_JOIN_FOREIGN, RK_JOIN_NOT_IN_APP, RK_JOIN_FULL, RK_JOIN_CLOSING, RK_JOIN_NOT_STARTED,
    RK_JOIN_EXPIRED, /* nobody came to the door */
    RK_JOIN_LEFT,    /* whoever asked for the door is gone */
};
typedef struct { uint32_t version, kind; int32_t value, reserved; } RKJoinNote;

static inline int rk_exit_code(int status)
{
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

extern int csops(pid_t pid, unsigned operation, void *data, size_t bytes);
extern int csops_audittoken(pid_t pid, unsigned operation, void *data, size_t bytes, audit_token_t *token);

/* The process at the other end runs the very code of this one, for the same user.
 * The kernel compares the running images, so a file replaced meanwhile is another. */
static inline bool rk_same_program(int fd, pid_t *pid)
{
    enum { STATUS = 0, CDHASH = 5, VALID = 1 };
    char self[PROC_PIDPATHINFO_MAXSIZE];
    socklen_t bytes = sizeof(*pid), length = sizeof(audit_token_t);
    audit_token_t token;
    uint32_t flags = 0;
    unsigned char mine[RK_CODE_HASH], theirs[RK_CODE_HASH];
    return !getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, pid, &bytes) && proc_pidpath(getpid(), self, sizeof(self)) > 0 &&
           trusted(fd, *pid, self) && !getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &length) &&
           length == sizeof(token) && !csops_audittoken(*pid, STATUS, &flags, sizeof(flags), &token) && (flags & VALID) &&
           !csops(getpid(), CDHASH, mine, sizeof(mine)) && !csops_audittoken(*pid, CDHASH, theirs, sizeof(theirs), &token) &&
           !memcmp(mine, theirs, sizeof(mine));
}

/* One execution, named by its audit token: it is still that execution, of this user, it
 * runs from `path`, its signature holds, and no debugger was allowed to change its code. */
static inline bool rk_running(const audit_token_t *who, const char *path)
{
    enum { STATUS = 0, VALID = 1, DEBUGGED = 0x10000000, EUID = 1, RUID = 3, PID = 5 };
    audit_token_t token = *who;
    char at[PROC_PIDPATHINFO_MAXSIZE];
    uint32_t flags = 0;
    return token.val[EUID] == geteuid() && token.val[RUID] == geteuid() && (pid_t)token.val[PID] > 1 &&
           proc_pidpath_audittoken(&token, at, sizeof(at)) > 0 && !strcmp(at, path) &&
           !csops_audittoken((pid_t)token.val[PID], STATUS, &flags, sizeof(flags), &token) &&
           (flags & VALID) && !(flags & DEBUGGED);
}

/* A process, with the moment of its start and the process that started it. The moment is
 * the machine's own time: the time of day can go back between two starts. */
typedef struct { pid_t pid, parent; uint64_t started; } RKOrigin;
static inline bool rk_origin(pid_t pid, RKOrigin *out)
{
    struct proc_bsdinfo is;
    struct rusage_info_v0 used;
    if (pid <= 1 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &is, sizeof(is)) != (int)sizeof(is) ||
        proc_pid_rusage(pid, RUSAGE_INFO_V0, (rusage_info_t *)&used)) return false;
    *out = (RKOrigin){pid, (pid_t)is.pbi_ppid, used.ri_proc_start_abstime};
    return true;
}

/* The parent of a process is older than it: a younger one got the number of a parent
 * that ended meanwhile. */
static inline bool rk_parent(const RKOrigin *own, RKOrigin *out)
{
    return rk_origin(own->parent, out) && out->started <= own->started;
}

/* By `first` itself, or by one process in between: ReadySessionHost starts the titles. */
static inline bool rk_started_by(pid_t pid, const RKOrigin *first)
{
    RKOrigin own, above;
    if (!rk_origin(pid, &own)) return false;
    for (unsigned i = 0; i < 2; ++i, own = above) {
        if (!rk_parent(&own, &above)) return false;
        if (above.pid == first->pid && above.started == first->started) return true;
    }
    return false;
}

static inline bool rk_note(int fd, unsigned kind, int value)
{
    const RKJoinNote note = {RK_JOIN_VERSION, kind, value, 0};
    return send_all(fd, &note, sizeof(note));
}

/* The answer to a title's number. The service moves it to the title's one-time reply port. */
typedef struct { mach_msg_header_t head; mach_msg_body_t body; mach_msg_port_descriptor_t right; uint64_t nonce; } RKTitleRight;

static inline int rk_title_give(mach_port_t *reply, uint64_t nonce, mach_port_t right)
{
    RKTitleRight out = {.head = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                                 .msgh_size = sizeof(out), .msgh_remote_port = *reply},
                        .body = {1}, .nonce = nonce,
                        .right = {.name = right, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
    *reply = MACH_PORT_NULL;
    if (!mach_msg(&out.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(out), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)) return 0;
    mach_msg_destroy(&out.head);
    return EPIPE;
}

/* Only from `service`. The reply port ends here, whatever came. */
static inline int rk_title_take(mach_port_t *reply, uint64_t nonce, const audit_token_t *service, mach_port_t *right)
{
    struct { RKTitleRight in; mach_msg_audit_trailer_t trailer; } got = {0};
    const mach_msg_option_t options = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    *right = MACH_PORT_NULL;
    const kern_return_t kr = mach_msg(&got.in.head, options, 0, sizeof(got), *reply, RK_TITLE_RIGHT_MS, MACH_PORT_NULL);
    (void)mach_port_mod_refs(mach_task_self(), *reply, MACH_PORT_RIGHT_RECEIVE, -1);
    *reply = MACH_PORT_NULL;
    if (kr) return ETIMEDOUT;
    if (!(got.in.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) || got.in.head.msgh_size != sizeof(RKTitleRight) ||
        memcmp(&got.trailer.msgh_audit, service, sizeof(*service)) || got.in.nonce != nonce ||
        got.in.body.msgh_descriptor_count != 1 || got.in.right.type != MACH_MSG_PORT_DESCRIPTOR ||
        got.in.right.disposition != MACH_MSG_TYPE_MOVE_SEND || got.in.right.name == MACH_PORT_NULL) {
        mach_msg_destroy(&got.in.head);
        return EACCES;
    }
    *right = got.in.right.name;
    return 0;
}

/* --join SOCKET library|game|family|recorder PROGRAM ARGUMENTS...
 * --join SOCKET title EXECUTABLE CDHASH, which prints on standard output
 *     RK_TITLE door=PATH      where the title has RK_TITLE_MS to come, once
 *     RK_TITLE admitted=PID   it is in: compare it with the process that was started
 *     RK_TITLE ended=PID      and this process ends with 0
 *     RK_TITLE refused=REASON one of RKJoinReason. There is no second try at the same door. */
int rk_join_service(int argc, char **argv);
