/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Admission.h"
#include "Join.h"
#include "Service.h"
#include "SignedAdmission.h"
#include "ready_host_format.h"
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <sys/event.h>

#ifndef RK_GRACE_MS
#define RK_GRACE_MS 8000 /* between TERM and KILL */
#endif
enum { PROGRAMS = 16, MEMBERS = RK_PEERS - PROGRAMS, OLD_S = 30, MANY = 32, LARGE = 64 << 20, STATUS_MS = 10000, STEP = 16 << 20,
       ADDED = 6 /* variables that take_text() gives a program */ };

typedef struct Program {
    struct Program *next;
    int proxy, queue; /* its thread sleeps on the queue */
    RKServer server;
    RKAdmission admission;
    RKControl control;
    pthread_t worker;
    unsigned role;
    bool serving, reaped;
    /* A family: its descendants are entries of their own, with `family` set. They have no
     * proxy, and their process is nobody's child here, so it is known by its audit token. */
    struct Program *family;
    bool kin;
    unsigned members;
    pthread_mutex_t turn; /* one introduction at a time reads the family's port */
    /* A title: Ready's session host starts it, so it is nobody's child here either. `path`
     * is its executable. It must run that code and come from the process that asked. */
    bool title, known; /* known: its process is verified, and no other door lets that one in */
    unsigned char hash[RK_CODE_HASH];
    RKOrigin asker;
    char *text, **args, **env, *added[ADDED], path[PATH_MAX];
    unsigned given;
    int from[RK_GIVEN];
    RKDescriptor give[RK_GIVEN];
} Program;

static struct {
    const RKServiceOptions *options;
    pthread_mutex_t lock; /* before the window's */
    pthread_cond_t changed;
    Program *programs;
    unsigned running, threads, members;
    uint64_t generation, number;
    bool closing, done, unsettled;
    char root[PATH_MAX], directory[104]; /* of the address, for those of the programs too */
    RKRegisters registers;
    RKWindow window;
    int asked[2]; /* the pipe the signal handler writes to */
} service = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER,
             .registers = {.lock = PTHREAD_MUTEX_INITIALIZER},
             .window = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER, .service = true},
             .asked = {-1, -1}};

static uint64_t now_ms(void)
{
    return rk_now() / 1000000;
}

void rk_service_say(const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    int length = ready_host_vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0) return;
    if (length > (int)sizeof(line) - 2) length = sizeof(line) - 2;
    line[length] = '\n';
    fflush(stdout);
    (void)!write(STDOUT_FILENO, line, (size_t)length + 1);
}

/* ---- One program ---- */

static void tell(const Program *p, int number)
{
    if (p->title) (void)rk_member_signal(&p->admission.peer, number); /* no child: its number may be another's by now */
    else (void)kill(p->admission.pid, number);
}

static void ask_to_end(Program *p, uint64_t *kill_at)
{
    if (*kill_at) return;
    tell(p, SIGTERM);
    *kill_at = now_ms() + RK_GRACE_MS;
}

/* The request's head brings the descriptors. They are kept only with their number. */
static bool take_request(Program *p, RKJoinRequest *r)
{
    struct iovec data = {r, sizeof(*r)};
    union { struct cmsghdr align; char space[CMSG_SPACE(RK_GIVEN * sizeof(int))]; } rights = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = rights.space, .msg_controllen = sizeof(rights)};
    ssize_t n;
    do n = recvmsg(p->proxy, &message, 0); while (n < 0 && errno == EINTR);
    if (n <= 0) return false;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const unsigned count = (unsigned)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (unsigned i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(fd), sizeof(fd));
            (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
            if (p->given < RK_GIVEN) p->from[p->given++] = fd;
            else close(fd);
        }
    }
    if ((message.msg_flags & MSG_CTRUNC) || !recv_all(p->proxy, (char *)r + n, sizeof(*r) - (size_t)n) ||
        r->version != RK_JOIN_VERSION || r->size != sizeof(*r) || r->kind > RK_KIND_TITLE ||
        (r->role != RK_ROLE_LIBRARY && r->role != RK_ROLE_GAME && r->role != RK_ROLE_RECORDER) || !r->arguments || r->arguments > RK_JOIN_STRINGS ||
        r->variables > RK_JOIN_STRINGS || r->extra > RK_JOIN_EXTRA ||
        r->bytes > RK_JOIN_TEXT || r->bytes < r->arguments + r->variables) return false;
    if (r->kind == RK_KIND_TITLE) return !p->given && !r->extra && !r->variables && r->arguments == 2 && r->role == RK_ROLE_GAME;
    if (p->given != 4 + r->extra) return false;
    for (unsigned i = 0; i < 3; ++i) p->give[i] = (RKDescriptor){p->from[1 + i], (int)i};
    for (unsigned i = 0; i < r->extra; ++i) {
        if (r->number[i] < 5 || r->number[i] > 65535) return false;
        for (unsigned j = 0; j < i; ++j) if (r->number[j] == r->number[i]) return false;
        p->give[3 + i] = (RKDescriptor){p->from[4 + i], r->number[i]};
    }
    return true;
}

static bool names(const char *entry, const char *name)
{
    const size_t length = strlen(name);
    return !strncmp(entry, name, length) && entry[length] == '=';
}

static const char *role_name(unsigned role)
{
    return role == RK_ROLE_LIBRARY ? "library" : role == RK_ROLE_RECORDER ? "recorder" : "game";
}

/* The program's own environment, with what a client of this owner needs. */
static bool take_text(Program *p, const RKJoinRequest *r)
{
    /* The program's own choice of a user-space driver stays; the others are the owner's. */
    static const char *const mine[ADDED] = {"READY_SHARED_OWNER", "READY_SHARED_GPU", "READY_NVIDIA_ICD", "READY_SHARED_FAMILY",
                                            "READY_AMD_ICD", "READY_SHARED_ROLE"};
    p->text = malloc(r->bytes);
    p->args = calloc(r->arguments + 1, sizeof(char *));
    p->env = calloc(r->variables + ADDED + 1, sizeof(char *));
    if (!p->text || !p->args || !p->env || !recv_all(p->proxy, p->text, r->bytes) || p->text[r->bytes - 1]) return false;
    char *at = p->text, *const end = p->text + r->bytes;
    unsigned used = 0;
    bool driver[ADDED] = {false};
    for (unsigned i = 0; i < r->arguments + r->variables; ++i, at += strlen(at) + 1) {
        if (at >= end) return false;
        if (i < r->arguments) { p->args[i] = at; continue; }
        if (names(at, mine[0]) || names(at, mine[1]) || names(at, mine[3]) || names(at, mine[5]) ||
            names(at, "READY_JOIN_FDS")) continue;
        driver[2] = driver[2] || names(at, mine[2]);
        driver[4] = driver[4] || names(at, mine[4]);
        p->env[used++] = at;
    }
    if (at != end) return false;
    for (unsigned i = 0; i < ADDED && r->kind != RK_KIND_TITLE; ++i) {
        const char *value = i == 3 ? r->kind == RK_KIND_FAMILY ? p->server.address.sun_path : NULL : i == 5 ? role_name(r->role) :
                            driver[i] ? NULL : getenv(mine[i]);
        if (!value) continue;
        const size_t bytes = strlen(mine[i]) + strlen(value) + 2;
        if (!(p->added[i] = malloc(bytes))) return false;
        (void)ready_host_snprintf(p->added[i], bytes, "%s=%s", mine[i], value);
        p->env[used++] = p->added[i];
    }
    return true;
}

/* Only what belongs to the same app runs as a client. */
static bool in_app(Program *p)
{
    struct stat file;
    const size_t length = strlen(service.root);
    return p->args[0][0] == '/' && realpath(p->args[0], p->path) && !strncmp(p->path, service.root, length) &&
           p->path[length] == '/' && !stat(p->path, &file) && S_ISREG(file.st_mode) && !access(p->path, X_OK);
}

static void close_door(Program *p)
{
    if (p->server.listener < 0) return;
    close(p->server.listener); /* and its event in the queue */
    unlink(p->server.address.sun_path);
    p->server.listener = -1;
}

static int open_door(Program *p)
{
    char name[12]; /* NUMBER of rk_service_listen() with its slash */
    if (p->title) { /* not to be guessed, and so not to be taken before */
        name[0] = 't';
        for (unsigned i = 1; i < 10; ++i) name[i] = "abcdefghijklmnopqrstuvwxyz234567"[arc4random_uniform(32)];
        name[10] = 0;
    } else {
        pthread_mutex_lock(&service.lock);
        const unsigned long long number = ++service.number;
        pthread_mutex_unlock(&service.lock);
        (void)ready_host_snprintf(name, sizeof(name), "p%llu", number);
    }
    p->server.address.sun_family = AF_UNIX;
    (void)ready_host_snprintf(p->server.address.sun_path, sizeof(p->server.address.sun_path), "%s/%s", service.directory, name);
    p->server.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    return p->server.listener < 0 || bind(p->server.listener, (struct sockaddr *)&p->server.address, sizeof(p->server.address)) ||
           listen(p->server.listener, 4) ? -1 : 0;
}

static bool watch(Program *p, uintptr_t ident, int16_t filter, unsigned notes)
{
    struct kevent event;
    EV_SET(&event, ident, filter, filter == EVFILT_USER ? EV_ADD | EV_CLEAR : EV_ADD, notes, 0, NULL);
    return !kevent(p->queue, &event, 1, NULL, 0, NULL);
}

/* 0, or a reason to refuse. */
static int begin(Program *p)
{
    RKJoinRequest r;
    pid_t proxy;
    if (!rk_deadline(p->proxy, 10) || !rk_same_program(p->proxy, &proxy)) return RK_JOIN_FOREIGN;
    pthread_mutex_lock(&service.lock);
    const int refused = service.closing ? RK_JOIN_CLOSING : service.running >= PROGRAMS ? RK_JOIN_FULL : 0;
    pthread_mutex_unlock(&service.lock);
    if (refused) return refused;
    if (!rk_note(p->proxy, RK_JOIN_READY, 0) || !take_request(p, &r)) return RK_JOIN_BAD_REQUEST;
    p->title = r.kind == RK_KIND_TITLE;
    if (open_door(p)) return RK_JOIN_NOT_STARTED;
    if (!take_text(p, &r)) return RK_JOIN_BAD_REQUEST;
    p->role = r.role;
    if (p->title) {
        RKOrigin own;
        return rk_title_file(p->args[0], p->path) && rk_parse_cdhash(p->args[1], p->hash) && rk_origin(proxy, &own) &&
               rk_parent(&own, &p->asker) ? 0 : RK_JOIN_BAD_REQUEST;
    }
    if (!in_app(p)) return RK_JOIN_NOT_IN_APP;
    p->kin = r.kind == RK_KIND_FAMILY;
    const RKServer door = p->server;
    p->server = (RKServer){.generation = service.generation, .listener = door.listener, .address = door.address,
                           .program = p->path, .args = p->args, .env = p->env,
                           .give = p->give, .gives = 3 + r.extra, .directory = p->from[0], .group = getpgid(proxy)};
    if (p->server.group <= 1) return RK_JOIN_NOT_STARTED;
    /* A service that closes from now on leaves its word in this thread's queue. */
    const int error = rk_start(&p->server, &p->admission, 0, RK_DISCOVER);
    pthread_mutex_lock(&service.lock);
    if (p->admission.pid > 0) ++service.running;
    pthread_mutex_unlock(&service.lock);
    return error ? RK_JOIN_NOT_STARTED : 0;
}

static bool serve(Program *p)
{
    RKAdmission *a = &p->admission;
    p->control = (RKControl){.size = sizeof(p->control), .socket = a->socket, .stage = a->stage, .join = a->join,
                             .registers = &service.registers, .window = &service.window, .grants = a->grants, .peer = a->peer,
                             .scanout = service.options->monitor, .scanout_rank = p->role};
    pthread_mutex_lock(&service.lock); /* rk_proof_look() counts this program from now on */
    p->serving = !pthread_create(&p->worker, NULL, service.options->serve, &p->control);
    pthread_mutex_unlock(&service.lock);
    return p->serving;
}

static bool let_in(Program *p)
{
    RKAdmission *a = &p->admission;
    if (rk_meet(&p->server, a)) { /* somebody else, or the program in trouble: the door stays open */
        if (a->socket >= 0) close(a->socket);
        a->socket = -1;
        return false;
    }
    close_door(p);
    if (!serve(p)) (void)kill(a->pid, SIGKILL);
    return p->serving;
}

static void welcome(Program *family);

/* From the proxy: false when whoever wanted this program is gone. */
static bool passed_on(Program *p)
{
    RKJoinNote note;
    if (recv_all(p->proxy, &note, sizeof(note)) && note.version == RK_JOIN_VERSION && note.kind == RK_JOIN_SIGNAL &&
        (note.value == SIGTERM || note.value == SIGINT || note.value == SIGHUP)) {
        tell(p, note.value);
        return true;
    }
    struct kevent event;
    EV_SET(&event, p->proxy, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    (void)kevent(p->queue, &event, 1, NULL, 0, NULL);
    return false;
}

/* Until the program has ended. Returns waitpid()'s status. */
static int attend(Program *p)
{
    const pid_t pid = p->admission.pid;
    uint64_t kill_at = 0;
    bool killed = false;
    if (!watch(p, (uintptr_t)p->proxy, EVFILT_READ, 0) || !watch(p, (uintptr_t)p->server.listener, EVFILT_READ, 0))
        ask_to_end(p, &kill_at);
    bool ended = !watch(p, (uintptr_t)pid, EVFILT_PROC, NOTE_EXIT); /* gone already */
    while (!ended) {
        const uint64_t now = now_ms(), left = kill_at > now ? kill_at - now : 0;
        const struct timespec limit = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
        struct kevent event;
        const int n = kevent(p->queue, NULL, 0, &event, 1, kill_at && !killed ? &limit : NULL);
        if (!n) { killed = true; (void)kill(pid, SIGKILL); continue; }
        if (n < 0) continue;
        if (event.filter == EVFILT_PROC) ended = true;
        else if (event.filter == EVFILT_USER) ask_to_end(p, &kill_at);
        else if ((int)event.ident == p->proxy) {
            if (!passed_on(p)) ask_to_end(p, &kill_at);
        } else if ((int)event.ident == p->server.listener) {
            if (p->kin) welcome(p);
            else (void)let_in(p);
        }
    }
    siginfo_t gone;
    while (waitid(P_PID, (id_t)pid, &gone, WEXITED | WNOWAIT) && errno == EINTR) {}
    int status = 0;
    /* The pid is this program's until here, so the proof never halts a stranger. */
    pthread_mutex_lock(&service.lock);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    p->reaped = true;
    --service.running;
    pthread_mutex_unlock(&service.lock);
    return status;
}

/* Its session ends by itself when the socket closes. What it has seen of the card's
 * memory goes back as soon as the proof allows, which can take until a crash report is
 * written. Nobody waits for that but this thread. */
static void settle(Program *p)
{
    RKControl *w = &p->control;
    (void)shutdown(p->admission.socket, SHUT_RDWR); /* a descendant can hold the other end */
    pthread_join(p->worker, NULL);
    pthread_mutex_lock(&service.registers.lock);
    for (uint64_t n = 0; n < w->lent; ++n) rk_range_retire(&service.registers.range);
    pthread_mutex_unlock(&service.registers.lock);
    const bool whole = w->opened == w->closed && w->sessions == w->retired && w->objects == w->freed;
    rk_service_say("RK_SERVICE_DMA program=%d bytes=%llu peak=%llu", p->admission.pid, w->dma_bytes, w->dma_peak);
    fprintf(stderr, "RK_SERVICE_PROGRAM pid=%d status=%d requests=%llu refused=%llu opened=%llu closed=%llu sessions=%llu "
            "retired=%llu objects=%llu freed=%llu recycled=%llu whole=%d\n", p->admission.pid, w->result, w->requests, w->denied,
            w->opened, w->closed, w->sessions, w->retired, w->objects, w->freed, w->recycled, whole);
    if (whole) return;
    pthread_mutex_lock(&service.lock);
    service.unsettled = true;
    pthread_mutex_unlock(&service.lock);
}

/* Takes the entry out of the list. Whoever waits for its family, or for all, looks again. */
static void forget(Program *p)
{
    pthread_mutex_lock(&service.lock);
    Program **at = &service.programs;
    while (*at != p) at = &(*at)->next;
    *at = p->next;
    close(p->queue);
    if (p->family) { --p->family->members; --service.members; }
    else --service.threads;
    pthread_cond_broadcast(&service.changed);
    pthread_mutex_unlock(&service.lock);
}

/* ---- Those the service did not start ---- */

/* One session for each process, also for a title that comes to two doors at the same time. */
static bool already_in(Program *m)
{
    bool in = false;
    pthread_mutex_lock(&service.lock);
    for (const Program *p = service.programs; p; p = p->next)
        in = in || (p != m && (p->serving || p->known) && !memcmp(&p->admission.peer, &m->admission.peer, sizeof(m->admission.peer)));
    m->known = m->title && !in;
    pthread_mutex_unlock(&service.lock);
    return in;
}

/* The admission itself, for a process that has shown who it is with `nonce`: the right to
 * its own port goes to `reply`, the record and the stage through the socket. */
static bool hand_over(Program *m, const struct sockaddr_un *door, mach_port_t *reply, uint64_t nonce,
                      int (*give)(mach_port_t *, uint64_t, mach_port_t))
{
    RKAdmission *a = &m->admission;
    RKServer server = {.generation = service.generation, .address = *door};
    const int fd = a->socket;
    new_join(&server, a, 0, RK_DISCOVER);
    a->socket = fd;
    const int stage = new_stage(a);
    bool ok = stage >= 0 && !rk_grants_open(&a->grants);
    if (ok) ok = !give(reply, nonce, a->grants);
    else rk_request_refuse(reply);
    if (ok) {
        struct iovec data = {&a->join, sizeof(a->join)};
        union { struct cmsghdr align; char space[CMSG_SPACE(sizeof(int))]; } rights = {0};
        struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = rights.space, .msg_controllen = sizeof(rights)};
        *CMSG_FIRSTHDR(&message) = (struct cmsghdr){(socklen_t)CMSG_LEN(sizeof(int)), SOL_SOCKET, SCM_RIGHTS};
        memcpy(CMSG_DATA(CMSG_FIRSTHDR(&message)), &stage, sizeof(stage));
        ok = sendmsg(a->socket, &message, 0) == (ssize_t)sizeof(a->join);
    }
    if (stage >= 0) close(stage);
    memset(a->join.hello.challenge, 0, sizeof(a->join.hello.challenge));
    return ok && rk_deadline(a->socket, 90);
}

/* ---- The descendants of a family ---- */

/* Who is at the door: this user, the family's very code, not in yet. */
static bool kinsman(Program *m)
{
    enum { CDHASH = 5 };
    RKAdmission *a = &m->admission;
    socklen_t bytes = sizeof(a->pid), length = sizeof(a->peer);
    unsigned char ours[20], theirs[20];
    if (getsockopt(a->socket, SOL_LOCAL, LOCAL_PEERPID, &a->pid, &bytes) || !trusted(a->socket, a->pid, m->family->path) ||
        getsockopt(a->socket, SOL_LOCAL, LOCAL_PEERTOKEN, &a->peer, &length) || length != sizeof(a->peer) ||
        rk_member_pid(&a->peer) != a->pid || csops(m->family->admission.pid, CDHASH, ours, sizeof(ours)) ||
        csops_audittoken(a->pid, CDHASH, theirs, sizeof(theirs), &a->peer) || memcmp(ours, theirs, sizeof(ours))) return false;
    return !already_in(m);
}

/* The right is the proof of descent: it was given to the family's program when it
 * started, and only fork() makes another holder of it. The kernel puts the sender's
 * identity on the message, so socket and right are in the same hands. */
static bool introduce(Program *m)
{
    RKAdmission *a = &m->admission;
    const RKFamilyTurn turn = {RK_FAMILY_VERSION, sizeof(turn), token()};
    mach_port_t reply = MACH_PORT_NULL;
    if (!rk_deadline(a->socket, 10) || !kinsman(m)) return false;
    pthread_mutex_lock(&m->family->turn);
    const bool known = send_all(a->socket, &turn, sizeof(turn)) &&
        !rk_request_take(m->family->admission.grants, &a->peer, turn.nonce, &reply);
    if (!known) rk_grants_flush(m->family->admission.grants);
    pthread_mutex_unlock(&m->family->turn);
    return known && hand_over(m, &m->family->server.address, &reply, turn.nonce, rk_right_answer);
}

static void *run_member(void *context)
{
    Program *m = context;
    RKAdmission *a = &m->admission;
    if (!introduce(m)) fprintf(stderr, "RK_SERVICE_REFUSED reason=%d family=%d\n", RK_JOIN_FOREIGN, m->family->admission.pid);
    else {
        bool ended = !watch(m, (uintptr_t)a->pid, EVFILT_PROC, NOTE_EXIT) || !serve(m);
        rk_service_say("RK_SERVICE member=%d family=%d", a->pid, m->family->admission.pid);
        if (ended) (void)rk_member_signal(&a->peer, SIGKILL); /* gone, or not served: it must not stay half in */
        while (!ended) {
            struct kevent event;
            if (kevent(m->queue, NULL, 0, &event, 1, NULL) != 1) continue;
            if (event.filter == EVFILT_PROC) ended = true;
            else if (event.filter == EVFILT_USER) (void)rk_member_signal(&a->peer, SIGKILL); /* the family is over */
        }
        pthread_mutex_lock(&service.lock);
        m->reaped = true;
        pthread_mutex_unlock(&service.lock);
        rk_service_say("RK_SERVICE left=%d family=%d", a->pid, m->family->admission.pid);
        if (m->serving) settle(m);
    }
    if (a->socket >= 0) close(a->socket);
    if (a->stage) munmap(a->stage, RK_STAGE);
    rk_grants_close(&a->grants);
    forget(m);
    free(m);
    return NULL;
}

/* In the family's thread, which never waits for what a visitor does. */
static void welcome(Program *family)
{
    const int fd = accept(family->server.listener, NULL, NULL);
    if (fd < 0) return;
    Program *m = calloc(1, sizeof(*m));
    const int queue = m ? kqueue() : -1;
    pthread_t thread;
    pthread_attr_t detached;
    (void)pthread_attr_init(&detached);
    (void)pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    bool ok = queue >= 0;
    if (ok) {
        *m = (Program){.proxy = -1, .queue = queue, .server.listener = -1, .admission.socket = fd, .family = family, .role = family->role};
        ok = watch(m, 1, EVFILT_USER, 0);
    }
    pthread_mutex_lock(&service.lock);
    if (ok && !service.closing && family->members < RK_FAMILY_MOST && service.members < MEMBERS &&
        !pthread_create(&thread, &detached, run_member, m)) {
        m->next = service.programs;
        service.programs = m;
        ++family->members;
        ++service.members;
        m = NULL;
    }
    pthread_mutex_unlock(&service.lock);
    (void)pthread_attr_destroy(&detached);
    if (!m) return;
    fprintf(stderr, "RK_SERVICE_REFUSED reason=%d family=%d\n", RK_JOIN_FULL, family->admission.pid);
    if (queue >= 0) close(queue);
    free(m);
    close(fd);
}

/* The program has ended, so nothing of it draws any more. */
static void dismiss(Program *family)
{
    pthread_mutex_lock(&service.lock);
    for (Program *p = service.programs; p; p = p->next) {
        if (p->family != family) continue;
        struct kevent event;
        EV_SET(&event, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
        (void)kevent(p->queue, &event, 1, NULL, 0, NULL);
    }
    while (family->members) pthread_cond_wait(&service.changed, &service.lock);
    pthread_mutex_unlock(&service.lock);
}

/* ---- A title that Ready's session host starts ---- */

/* The number and the port that exists for this one exchange. Messages of others at that
 * port, which has a name in this login, are thrown away; the title's is known by its trailer. */
static bool exchange_rights(Program *p, const struct sockaddr_un *door)
{
    RKAdmission *a = &p->admission;
    RKTitleTurn turn = {.version = RK_TITLE_VERSION, .size = sizeof(turn), .nonce = token()};
    mach_port_t once = MACH_PORT_NULL, reply = MACH_PORT_NULL;
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    size_t used = strlcpy(turn.name, "app.ready.gpu.", sizeof(turn.name));
    for (unsigned i = 0; i < sizeof(random); ++i) {
        turn.name[used++] = "0123456789abcdef"[random[i] >> 4];
        turn.name[used++] = "0123456789abcdef"[random[i] & 15];
    }
    if (rk_grants_open(&once)) return false;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    const bool named = !bootstrap_register(bootstrap_port, turn.name, once);
    bool known = named && send_all(a->socket, &turn, sizeof(turn));
    for (const uint64_t last = now_ms() + RK_TITLE_RIGHT_MS; known;) {
        const int error = rk_request_take(once, &a->peer, turn.nonce, &reply);
        if (!error) break;
        /* Without the title there is nothing to wait for. */
        if (now_ms() >= last || !rk_running_hash(&a->peer, p->hash)) known = false;
    }
    if (named) (void)bootstrap_register(bootstrap_port, turn.name, MACH_PORT_NULL);
#pragma clang diagnostic pop
    rk_grants_close(&once);
    return known && hand_over(p, door, &reply, turn.nonce, rk_title_give);
}

/* The one visitor of this door, whoever it is. 0, or a reason. Until its running code has
 * been verified it is told nothing. A title's own signature lets libraries be put into it, so
 * anybody of this user can run other code in a second copy with the very same hash. That
 * copy is not the one that Ready, or the session host that Ready started, has started. */
static int receive_title(Program *p)
{
    RKAdmission *a = &p->admission;
    const struct sockaddr_un door = p->server.address;
    socklen_t length = sizeof(a->peer);
    a->socket = accept(p->server.listener, NULL, NULL);
    close_door(p);
    if (a->socket < 0) return RK_JOIN_NOT_STARTED;
    if (!rk_deadline(a->socket, 10) || getsockopt(a->socket, SOL_LOCAL, LOCAL_PEERTOKEN, &a->peer, &length) ||
        length != sizeof(a->peer) || !rk_started_by(rk_member_pid(&a->peer), &p->asker) ||
        !rk_running_title(&a->peer, p->path, p->hash) || already_in(p)) return RK_JOIN_FOREIGN;
    if (!exchange_rights(p, &door)) return RK_JOIN_NOT_STARTED;
    a->pid = rk_member_pid(&a->peer);
    return serve(p) ? 0 : RK_JOIN_NOT_STARTED;
}

/* From the open door until the title has ended. 0, or a reason to refuse. */
static int attend_title(Program *p)
{
    const uint64_t last = now_ms() + RK_TITLE_MS;
    const int length = (int)strlen(p->server.address.sun_path);
    uint64_t kill_at = 0;
    bool in = false, killed = false, ended = false;
    int refused = 0;
    pthread_mutex_lock(&service.lock);
    ++service.running;
    pthread_mutex_unlock(&service.lock);
    if (!watch(p, (uintptr_t)p->proxy, EVFILT_READ, 0) || !watch(p, (uintptr_t)p->server.listener, EVFILT_READ, 0) ||
        !rk_note(p->proxy, RK_JOIN_DOOR, length) || !send_all(p->proxy, p->server.address.sun_path, (size_t)length))
        refused = RK_JOIN_NOT_STARTED;
    while (!refused && !ended) {
        const uint64_t now = now_ms(), until = in ? kill_at : last, left = until > now ? until - now : 0;
        const struct timespec limit = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
        struct kevent event;
        const int n = kevent(p->queue, NULL, 0, &event, 1, !in || (kill_at && !killed) ? &limit : NULL);
        if (n < 0) continue;
        if (!n && !in) refused = RK_JOIN_EXPIRED;
        else if (!n) { killed = true; tell(p, SIGKILL); }
        else if (event.filter == EVFILT_PROC) ended = true;
        else if (event.filter == EVFILT_USER) {
            if (in) ask_to_end(p, &kill_at);
            else refused = RK_JOIN_CLOSING;
        } else if ((int)event.ident == p->proxy) {
            if (!in) refused = RK_JOIN_LEFT;
            else if (!passed_on(p)) ask_to_end(p, &kill_at);
        } else if (!(refused = receive_title(p))) {
            in = true;
            /* Another program in its place is no longer the title, though the number stays. The
             * watch is on the number: make sure that it was still the title's. Its file may have
             * another name by now, which changes nothing. */
            ended = !watch(p, (uintptr_t)p->admission.pid, EVFILT_PROC, NOTE_EXIT | NOTE_EXEC) ||
                    !rk_running_hash(&p->admission.peer, p->hash);
            (void)rk_note(p->proxy, RK_JOIN_ADMITTED, p->admission.pid);
            rk_service_say("RK_SERVICE title=%d", p->admission.pid);
        }
    }
    pthread_mutex_lock(&service.lock);
    p->reaped = true;
    --service.running;
    pthread_mutex_unlock(&service.lock);
    if (in) {
        (void)rk_note(p->proxy, RK_JOIN_ENDED, 0);
        rk_service_say("RK_SERVICE title_ended=%d", p->admission.pid);
    }
    return refused;
}

static void *run_program(void *context)
{
    Program *p = context;
    int refused = begin(p);
    if (p->title && !refused) refused = attend_title(p);
    if (p->title) {
        if (refused) (void)rk_note(p->proxy, RK_JOIN_REFUSED, refused);
    } else if (p->admission.pid > 0) {
        const pid_t pid = p->admission.pid;
        rk_service_say("RK_SERVICE program=%d role=%s", pid,
                       role_name(p->role));
        if (refused) (void)kill(pid, SIGKILL); /* it did not get its admission */
        else (void)rk_note(p->proxy, RK_JOIN_STARTED, pid);
        const int status = attend(p);
        (void)rk_note(p->proxy, RK_JOIN_ENDED, status);
        rk_service_say("RK_SERVICE ended=%d status=%d", pid, rk_exit_code(status));
    } else (void)rk_note(p->proxy, RK_JOIN_REFUSED, refused);
    if (refused) fprintf(stderr, "RK_SERVICE_REFUSED reason=%d\n", refused);
    close(p->proxy);
    close_door(p);
    if (p->kin) dismiss(p);
    for (unsigned i = 0; i < p->given; ++i) close(p->from[i]);
    if (p->serving) settle(p);
    if (p->admission.socket >= 0) close(p->admission.socket);
    if (p->admission.stage) munmap(p->admission.stage, RK_STAGE);
    rk_grants_close(&p->admission.grants);
    forget(p);
    (void)pthread_mutex_destroy(&p->turn);
    for (unsigned i = 0; i < ADDED; ++i) free(p->added[i]);
    free(p->text);
    free(p->args);
    free(p->env);
    free(p);
    return NULL;
}

/* Never waits for anything the other side does. */
static void answer(int listener)
{
    const int proxy = accept(listener, NULL, NULL);
    if (proxy < 0) return;
    Program *p = calloc(1, sizeof(*p));
    const int queue = p ? kqueue() : -1;
    pthread_t thread;
    pthread_attr_t detached;
    (void)pthread_attr_init(&detached);
    (void)pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    bool ok = queue >= 0;
    if (ok) {
        *p = (Program){.proxy = proxy, .queue = queue, .server.listener = -1, .admission.socket = -1, .turn = PTHREAD_MUTEX_INITIALIZER};
        ok = watch(p, 1, EVFILT_USER, 0);
    }
    pthread_mutex_lock(&service.lock);
    if (ok && service.threads < 4 * PROGRAMS && !pthread_create(&thread, &detached, run_program, p)) {
        p->next = service.programs;
        service.programs = p;
        ++service.threads;
        p = NULL;
    }
    pthread_mutex_unlock(&service.lock);
    (void)pthread_attr_destroy(&detached);
    if (!p) return;
    if (queue >= 0) close(queue);
    free(p);
    close(proxy);
}

/* ---- The windows of video memory ---- */

/* The clients that run now. They can have views, the others cannot. */
static unsigned clients_now(audit_token_t peers[RK_PEERS])
{
    unsigned count = 0;
    for (const Program *p = service.programs; p && count < RK_PEERS; p = p->next)
        if (p->serving && !p->reaped) peers[count++] = p->admission.peer;
    return count;
}

/* A proof halts the clients that have a view, for about a millisecond. So a running
 * client's windows wait until there are enough of them or one is old. Those of a
 * client that ended do not, and neither does a client that got no more. */
static bool due(const RKWindow *w)
{
    return w->pressed || w->ended || w->back >= MANY || w->back_bytes >= LARGE ||
           (w->back && rk_now() - w->oldest > OLD_S * UINT64_C(1000000000));
}

static int wait_for(pthread_cond_t *changed, pthread_mutex_t *lock, uint64_t ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += (time_t)(ms / 1000);
    until.tv_nsec += (long)(ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
    return pthread_cond_timedwait(changed, lock, &until);
}

/* Takes the window's lock at a moment when no worker changes the owner's own views. */
static void wait_still(RKWindow *w)
{
    pthread_mutex_lock(&w->lock);
    while (w->moving) pthread_cond_wait(&w->changed, &w->lock);
}

/* The proof needs the address spaces as they are. Programs that get views all the time
 * spoil it, so after a refusal nothing is lent while they are read. */
static bool prove(RKProof *proof, uint64_t object, bool alone)
{
    RKWindow *w = &service.window;
    audit_token_t peers[RK_PEERS], still[RK_PEERS];
    pthread_mutex_lock(&service.lock);
    unsigned count = clients_now(peers);
    if (!alone) pthread_mutex_unlock(&service.lock);
    else wait_still(w);
    bool ok = rk_proof_look(proof, object, peers, count);
    if (!alone) {
        pthread_mutex_lock(&service.lock);
        wait_still(w);
    }
    count = clients_now(still);
    for (unsigned i = 0; i < proof->peers && ok; ++i) {
        bool there = false;
        for (unsigned j = 0; j < count; ++j) there = there || !memcmp(&still[j], &proof->who[i], sizeof(still[j]));
        ok = there;
    }
    ok = ok && rk_proof_settle(proof, w);
    const unsigned left = w->back;
    pthread_mutex_unlock(&w->lock);
    pthread_mutex_unlock(&service.lock);
    if (ok && proof->freed)
        fprintf(stderr, "RK_WINDOW_PROOF freed=%u bytes=%llu waiting=%u halted=%u halted_us=%u alone=%d\n", proof->freed,
                proof->bytes, left, proof->halted, proof->halted_us, alone);
    return ok;
}

static void *warden(void *context)
{
    RKWindow *w = &service.window;
    RKProof proof = {0};
    uint64_t next = 0, looked = 0, since = 0, delay = 0;
    unsigned ended = 0, all = 0, last = 0;
    bool told = false;
    (void)context;
    pthread_mutex_lock(&w->lock);
    while (!service.done) {
        if (!due(w)) { ended = w->ended; since = 0; wait_for(&w->changed, &w->lock, w->back ? 1000 : 60000); continue; }
        const uint64_t now = now_ms();
        if (now < next && !w->pressed && w->ended <= ended) { wait_for(&w->changed, &w->lock, next - now); continue; }
        if (!since) since = now;
        ended = w->ended;
        const void *alias = w->alias;
        const uint64_t object = w->object;
        /* While the same views exist as at the last refusal, look only now and then. */
        const bool news = !delay || !rk_object_references(alias, object, &all) || all != last || now - looked >= 2000;
        pthread_mutex_unlock(&w->lock);
        bool ok = false;
        if (news) {
            ok = object && prove(&proof, object, delay != 0);
            looked = now;
            (void)rk_object_references(alias, object, &last);
        }
        delay = ok ? 0 : delay ? delay < 500 ? 2 * delay : 1000 : 20;
        next = now_ms() + (!ok ? delay : proof.freed ? 250 : 2000);
        if (ok) since = 0;
        else if (now - since > 60000 && !told) { told = true; fprintf(stderr, "RK_WINDOW_RETAINED waiting=1\n"); }
        pthread_mutex_lock(&w->lock);
    }
    pthread_mutex_unlock(&w->lock);
    rk_proof_end(&proof);
    return NULL;
}

/* The end takes longer than programs need for theirs. The user's card is not lost: it
 * is free as soon as macOS lets go of the last view. */
static void say_retained(void)
{
    static bool said;
    if (!said) rk_service_say("RK_SERVICE retained=1");
    said = true;
}

/* No client is left. The same proof as ever before the card goes: not one view of a
 * BAR in any process. Without it the card stays here. */
static void prove_release(void)
{
    RKWindow *w = &service.window;
    RKRegisters *r = &service.registers;
    const bool registers = r->range.state != RK_RANGE_CLOSED;
    unsigned outside = 0, pages = 0;
    for (unsigned i = 0;; ++i) {
        const bool clean = (!w->object || (rk_outside_references(w->alias, w->object, &outside) && outside == w->constant)) &&
            (!registers || (!r->range.outstanding && rk_outside_references(r->alias, r->range.object, &pages) &&
                            pages == r->constant));
        if (clean) break;
        if (i == 100) {
            say_retained();
            fprintf(stderr, "RK_SERVICE_RETAINED windows=%u constant=%u registers=%u constant=%u outstanding=%u\n", outside,
                    w->constant, pages, r->constant, r->range.outstanding);
        }
        usleep(i < 100 ? 20000 : 500000);
    }
    fprintf(stderr, "RK_WINDOW clean=1 lent=%llu constant=%u outside=%u\n", w->lent, w->constant, outside);
    fprintf(stderr, "RK_REGISTERS settled=1 baseline=%u references=%u granted=%llu retired=%llu outstanding=%u replace_refused=1\n",
            r->constant, pages, r->range.granted, r->range.retired, r->range.outstanding);
    if (w->object) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)w->alias, RK_RANGE_PAGE);
    if (registers) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)r->alias, r->range.bytes);
}

/* ---- The service ---- */

static void leave(int number)
{
    const int kept = errno;
    const char byte = (char)number;
    (void)!write(service.asked[1], &byte, 1);
    errno = kept;
}

int rk_service_listen(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    char *directory = service.directory;
    struct stat place;
    enum { NUMBER = 12 }; /* room for a program's own address next to this one */
    const char *name = strrchr(path, '/');
    if (*path != '/' || name == path || strlcpy(address.sun_path, path, sizeof(address.sun_path)) >= sizeof(address.sun_path) ||
        (size_t)(name - path) + NUMBER >= sizeof(address.sun_path)) {
        fprintf(stderr, "RK_SERVICE_ADDRESS not absolute or longer than %zu\n", sizeof(address.sun_path) - NUMBER);
        return -1;
    }
    (void)ready_host_snprintf(directory, (size_t)(name - path) + 1, "%s", path); /* finds libc's while there is one thread */
    if (lstat(directory, &place) || !S_ISDIR(place.st_mode) || place.st_uid != geteuid() || (place.st_mode & 077)) {
        fprintf(stderr, "RK_SERVICE_ADDRESS not in a private directory\n");
        return -1;
    }
    /* A reader that went away or fell behind must not stop the kernel of the card. */
    signal(SIGPIPE, SIG_IGN);
    for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; ++fd)
        if (!fstat(fd, &place) && S_ISFIFO(place.st_mode)) (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    if (pipe(service.asked)) return -1;
    for (unsigned i = 0; i < 2; ++i) {
        (void)fcntl(service.asked[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(service.asked[i], F_SETFL, O_NONBLOCK);
    }
    const struct sigaction action = {.sa_handler = leave, .sa_flags = SA_RESTART};
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) || bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 64)) {
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

static bool app_root(char root[PATH_MAX])
{
    char self[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(getpid(), self, sizeof(self)) <= 0 || !realpath(self, root)) return false;
    char *name = strrchr(root, '/');
    *name = 0;
    static const char inside[] = "/Contents/Helpers";
    const size_t length = strlen(root), tail = sizeof(inside) - 1;
    if (length > tail && !strcmp(root + length - tail, inside)) root[length - strlen("/Helpers")] = 0;
    return true;
}

/* How much of the one budget is in use, and by whom, when that has changed. */
static void say_budget(void)
{
    static uint64_t said;
    uint64_t charged, limit, peak;
    if (!service.options->dma || !service.options->dma(&charged, &limit, &peak) ||
        (charged > said ? charged - said : said - charged) < STEP) return;
    said = charged;
    pthread_mutex_lock(&service.window.lock);
    const uint64_t waiting = service.window.back_bytes;
    pthread_mutex_unlock(&service.window.lock);
    rk_service_say("RK_SERVICE_DMA charged=%llu limit=%llu peak=%llu video_waiting=%llu", charged, limit, peak, waiting);
    pthread_mutex_lock(&service.lock);
    for (const Program *p = service.programs; p; p = p->next)
        if (p->serving) rk_service_say("RK_SERVICE_DMA program=%d bytes=%llu peak=%llu", p->admission.pid,
                                       p->control.dma_bytes, p->control.dma_peak);
    pthread_mutex_unlock(&service.lock);
}

static void serve_joins(int listener)
{
    struct pollfd wait[] = {{listener, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}, {service.asked[0], POLLIN, 0}};
    for (;;) {
        const int n = poll(wait, 3, STATUS_MS);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || wait[2].revents) return;
        if (wait[1].revents) {
            char ignored[256];
            const ssize_t got = read(STDIN_FILENO, ignored, sizeof(ignored));
            if (!got || (got < 0 && errno != EINTR && errno != EAGAIN)) return; /* Ready quit, or died */
        }
        if (wait[0].revents) answer(listener);
        else if (!n) say_budget();
    }
}

int rk_service_run(const RKServiceOptions *options)
{
    pthread_t proofs;
    service.options = options;
    service.generation = token();
    if (!app_root(service.root) || pthread_create(&proofs, NULL, warden, NULL)) return 1;
    rk_service_say("RK_SERVICE ready");
    serve_joins(options->listener);
    close(options->listener); /* also ends the joins that nobody has answered yet */
    unlink(options->path);
    pthread_mutex_lock(&service.lock);
    service.closing = true;
    for (Program *p = service.programs; p; p = p->next) {
        if (p->family) continue; /* ends with it */
        struct kevent event;
        EV_SET(&event, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
        (void)kevent(p->queue, &event, 1, NULL, 0, NULL);
    }
    while (service.programs)
        if (wait_for(&service.changed, &service.lock, RK_GRACE_MS + 2000) == ETIMEDOUT) say_retained();
    pthread_mutex_unlock(&service.lock);
    pthread_mutex_lock(&service.window.lock);
    service.done = true;
    pthread_cond_broadcast(&service.window.changed);
    pthread_mutex_unlock(&service.window.lock);
    pthread_join(proofs, NULL);
    prove_release();
    return service.unsettled;
}
