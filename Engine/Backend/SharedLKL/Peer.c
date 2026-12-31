/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Peer.h"
#ifdef READY_LKL_CONTROL_LAB
#include "RangeGrant.h"
#include "Join.h"
#include "Ring.h"
#include <servers/bootstrap.h>
#endif

static bool admission_valid(const RKJoin *join, int stage)
{
    const Hello *h = &join->hello;
    struct stat s;
    return h->version == RK_VERSION && h->size == sizeof(RKJoin) && h->generation && h->client &&
        h->role <= RK_REPLACEMENT && h->path[0] && !h->path[sizeof(h->path)-1] && !h->reserved &&
        !(join->flags & ~(RK_DROP_TEST | RK_RESTART | RK_ALIGN | RK_DISCOVER)) && join->revision == 1 &&
        !fstat(stage, &s) && s.st_uid == geteuid() && !(s.st_mode & 077) && s.st_size == RK_STAGE;
}

static int owner_socket(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlcpy(address.sun_path, path, sizeof(address.sun_path)) >= sizeof(address.sun_path)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        /* Out of the way of a program's own descriptors, and not for its children. */
        const int high = fcntl(fd, F_DUPFD_CLOEXEC, 900);
        if (high >= 0) { close(fd); fd = high; }
    }
    if (fd >= 0 && (!rk_deadline(fd, 90) || connect(fd, (struct sockaddr *)&address, sizeof(address)))) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* Both ends test that they have the stage at different addresses. `alone`: a copy of this
 * process, made with fork(), is another client or none, so it does not get the stage. */
static int map_stage(RKClient *c, int stage, bool alone)
{
    void *view = mmap(NULL, RK_STAGE, PROT_READ | PROT_WRITE, MAP_SHARED, stage, 0);
    if (view == MAP_FAILED) return -5;
    unsigned char hash[32];
    address_tag(&c->join.hello, view, hash);
    if (!memcmp(hash, c->join.address_tag, sizeof(hash))) {
        void *other = mmap(NULL, RK_STAGE, PROT_READ | PROT_WRITE, MAP_SHARED, stage, 0);
        munmap(view, RK_STAGE);
        if (other == MAP_FAILED) return -6;
        view = other;
    }
    if (alone && minherit(view, RK_STAGE, VM_INHERIT_NONE)) { munmap(view, RK_STAGE); return -6; }
    c->stage = view;
    return 0;
}

#ifdef READY_LKL_CONTROL_LAB
/* The record and the stage, for a process that the owner did not start. */
static int receive_admission(RKClient *c, int fd)
{
    struct iovec data = {&c->join, sizeof(c->join)};
    union { struct cmsghdr align; char space[CMSG_SPACE(sizeof(int))]; } rights = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = rights.space, .msg_controllen = sizeof(rights)};
    int stage = -1;
    int rc = recvmsg(fd, &message, MSG_WAITALL) != (ssize_t)sizeof(c->join) || (message.msg_flags & MSG_CTRUNC) ? -1 : 0;
    const struct cmsghdr *item = rc ? NULL : CMSG_FIRSTHDR(&message);
    if (item && item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_RIGHTS && item->cmsg_len == CMSG_LEN(sizeof(int)))
        memcpy(&stage, CMSG_DATA(item), sizeof(stage));
    if (!rc && (stage < 0 || c->join.flags != RK_DISCOVER || !admission_valid(&c->join, stage))) rc = -2;
    if (!rc) rc = map_stage(c, stage, true);
    if (stage >= 0) close(stage);
    memset(c->join.hello.challenge, 0, sizeof(c->join.hello.challenge));
    return rc;
}

/* A process that its own kernel interface made with fork(). It was never started by the
 * owner, so it shows the right that only such a copy can have (Service.c, introduce()). */
static int join_family(RKClient *c, const char *door)
{
    const char *owner = getenv("READY_SHARED_OWNER");
    pid_t pid = 0;
    socklen_t bytes = sizeof(pid);
    RKFamilyTurn turn;
    mach_port_t family = rk_grants_copy(), reply = MACH_PORT_NULL;
    if (family == MACH_PORT_NULL || !owner) return -8;
    int rc = -4;
    const int fd = owner_socket(door);
    if (fd >= 0 && !getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &bytes) && trusted(fd, pid, owner) &&
        recv_all(fd, &turn, sizeof(turn)) && turn.version == RK_FAMILY_VERSION && turn.size == sizeof(turn) &&
        !rk_view_request(family, turn.nonce, &reply))
        rc = rk_right_receive(&reply, turn.nonce, &c->grants) ? -8 : receive_admission(c, fd);
    (void)mach_port_deallocate(mach_task_self(), family);
    c->socket = fd;
    if (rc) rk_leave(c);
    return rc;
}

/* The execution at the other end is the owner that Ready named, and whoever started it
 * started this title too. The rest of the admission is held against this token, so nobody
 * can take the owner's place later. */
static bool owner_behind(int fd, const char *owner, audit_token_t *who)
{
    char path[PATH_MAX];
    RKOrigin service, ready;
    socklen_t length = sizeof(*who);
    return *owner == '/' && realpath(owner, path) && !getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, who, &length) &&
           length == sizeof(*who) && trusted(fd, rk_member_pid(who), path) && rk_running(who, path) &&
           rk_origin(rk_member_pid(who), &service) && rk_parent(&service, &ready) && rk_started_by(getpid(), &ready);
}

/* A title that Ready's session host started: the owner opened this door for its executable
 * and checks the running code before it says a word (Service.c, receive_title()). */
static int join_title(RKClient *c, const char *door)
{
    const char *owner = getenv("READY_SHARED_OWNER");
    audit_token_t service;
    RKTitleTurn turn;
    mach_port_t once = MACH_PORT_NULL, reply = MACH_PORT_NULL;
    int rc = -4;
    const int fd = owner ? owner_socket(door) : -1;
    if (fd >= 0 && owner_behind(fd, owner, &service) && recv_all(fd, &turn, sizeof(turn)) &&
        turn.version == RK_TITLE_VERSION && turn.size == sizeof(turn) && memchr(turn.name, 0, sizeof(turn.name))) {
        rc = -8;
        if (!bootstrap_look_up(bootstrap_port, turn.name, &once) && !rk_view_request(once, turn.nonce, &reply) &&
            !rk_title_take(&reply, turn.nonce, &service, &c->grants)) rc = receive_admission(c, fd);
        if (once != MACH_PORT_NULL) (void)mach_port_deallocate(mach_task_self(), once);
    }
    c->socket = fd;
    if (rc) rk_leave(c);
    return rc;
}
#endif

int rk_join(RKClient *c)
{
    *c = (RKClient){.pid = getpid(), .socket = -1};
#ifdef READY_LKL_CONTROL_LAB
    const char *door = getenv("READY_SHARED_DOOR");
    if (door) { /* good for one visit, and nothing for a child of the title */
        char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
        const bool whole = *door == '/' && strlcpy(path, door, sizeof(path)) < sizeof(path);
        unsetenv("READY_SHARED_DOOR");
        return whole ? join_title(c, path) : -4;
    }
    door = getenv("READY_SHARED_FAMILY");
    if (door && *door == '/') return join_family(c, door);
#endif
    Hello *h = &c->join.hello;
    if (!recv_all(3, &c->join, sizeof(c->join))) return -1;
    close(3);
    if (!admission_valid(&c->join, 4)) return -2;
    const char *owner = getenv("READY_SHARED_OWNER"); /* set by the parent that is checked below */
    const int fd = owner_socket(h->path);
    if (fd < 0 || !trusted(fd, getppid(), owner ? owner : "./shared-owner")) {
        if (fd >= 0) close(fd);
        return -4;
    }
    c->socket = fd;
#ifdef READY_LKL_CONTROL_LAB
    const int mapped = map_stage(c, 4, getenv("READY_SHARED_FAMILY") != NULL);
#else
    const int mapped = map_stage(c, 4, false);
#endif
    close(4);
    if (mapped) return mapped;
#ifdef READY_LKL_CONTROL_LAB
    if (c->join.flags == RK_DISCOVER && (c->grants = rk_grants_adopt()) == MACH_PORT_NULL) return -8;
#endif
    if (!send_all(fd, &c->join, sizeof(c->join))) return -7;
    /* The challenge is single-use, not a session bearer value. */
    memset(h->challenge, 0, sizeof(h->challenge));
    return 0;
}

void rk_leave(RKClient *c)
{
    if (c->socket >= 0) close(c->socket);
    if (c->stage) munmap(c->stage, RK_STAGE);
    if (c->grants) (void)mach_port_deallocate(mach_task_self(), c->grants);
    *c = (RKClient){.socket = -1, .closed = true};
}

#ifdef READY_LKL_CONTROL_LAB
/* READY_SHARED_SLOW_US: name every request that took longer, and once per
 * second how many there were. The caller holds the connection. */
static void note_slow(const Request *r, uint64_t asked)
{
    static uint64_t limit = UINT64_MAX, second, spent;
    static unsigned count;
    if (limit == UINT64_MAX) {
        const char *text = getenv("READY_SHARED_SLOW_US");
        limit = text ? strtoull(text, NULL, 10) * 1000 : 0;
    }
    if (!limit) return;
    const uint64_t now = rk_now(), took = now - asked;
    ++count;
    spent += took;
    if (took > limit) fprintf(stderr, "RK_SLOW op=%u us=%llu bytes=%llu\n", r->op, took / 1000, r->length);
    if (now - second < 1000000000u) return;
    fprintf(stderr, "RK_RATE requests=%u busy_us=%llu\n", count, spent / 1000);
    second = now;
    spent = count = 0;
}
#endif

static int exchange(RKClient *c, Request *r, uint64_t *answer)
{
    const Hello *h = &c->join.hello;
    if (c->pid != getpid() || c->socket < 0 || c->closed || c->sequence == UINT64_MAX) return -LKL_EIO;
    r->serial = ++c->sequence;
    Reply out;
    bool sent;
#ifdef READY_LKL_CONTROL_LAB
    const uint64_t asked = rk_now();
#endif
#ifdef READY_LKL_CONTROL_LAB
    if (c->join.flags == RK_DISCOVER) {
        RKRing *ring = rk_ring(c->stage);
        const uint32_t number = (uint32_t)r->serial;
        ring->request = *r;
        sent = rk_ring_post(c->socket, &ring->asked, number, &ring->owner_sleeps) &&
               !rk_ring_wait(c->socket, &ring->answered, number, &ring->client_sleeps, RK_ANSWER_NS);
        out = ring->reply;
        note_slow(r, asked);
    } else
#endif
    sent = send_all(c->socket, r, sizeof(*r)) && recv_all(c->socket, &out, sizeof(out));
    if (!sent || out.version != RK_VERSION || out.size != sizeof(out) || out.reserved ||
        out.serial != r->serial || out.generation != h->generation || out.status > 0) {
        c->closed = true;
        return -LKL_EIO;
    }
    c->sent += sizeof(*r);
    c->received += sizeof(out);
    if (answer) *answer = out.token;
    return out.status;
}

static Request make(const RKClient *c, unsigned op, uint64_t id, uint64_t offset, uint64_t size)
{
    const Hello *h = &c->join.hello;
    unsigned direction = rk_uvm_op(op) || op == RK_WRITE_END || op == RK_FS_WRITE || op == RK_NV_VERSION ||
                         op == RK_NV_QUERY || op == RK_NV_ALLOC_CHILD || op == RK_NV_QUERY_CHILD ||
                         op == RK_NV_HEAP_INFO || op == RK_NV_RESERVE_VA || op == RK_NV_ALLOC_PAGE ||
                         op == RK_NV_ATTACH_FD || op == RK_NV_EXPORT_PAGE || op == RK_NV_DUP_OBJECT ||
                         op == RK_NV_SYSTEM_ALLOC || op == RK_NV_LEND_REGISTERS ||
                         (op >= RK_NV_HEAP_ALLOC && op <= RK_NV_RENAME_VIEW) || rk_scanout_input(op) || rk_amd_input(op) ?
                         TO_OWNER : FROM_OWNER;
    return (Request){RK_VERSION, sizeof(Request), op, direction,
                     h->generation, h->client, 0, id, offset, size};
}

int rk_call(RKClient *c, unsigned op, uint64_t id, uint64_t offset, uint64_t size, uint64_t *answer)
{
    Request r = make(c, op, id, offset, size);
    return exchange(c, &r, answer);
}

int rk_bad_request(RKClient *c, unsigned check)
{
    Request r = make(c, RK_CREATE, 0, 0, 0);
    switch (check) {
    case 0: ++r.version; break;
    case 1: ++r.size; break;
    case 2: r.generation ^= 1; break;
    case 3: r.client ^= 1; break;
    case 4: r.direction = TO_OWNER; break;
    case 5: r.op = UINT32_MAX; break;
    default: return -LKL_EINVAL;
    }
    return exchange(c, &r, NULL);
}
