/* SPDX-License-Identifier: GPL-3.0-only
 * pipe2, eventfd2, timerfd, AF_UNIX sockets and ppoll for the driver's event
 * threads, and the few other calls that need no owner. Pipes, counters, timers
 * and sockets never leave this process. Driver files are watched by the owner
 * through the event page. */
#include "EventPage.h"
#include <lkl/asm-generic/poll.h>

typedef struct Pipe {
    unsigned char data[4096];
    unsigned start, used, ends;
    bool counter; /* an eventfd: one number, read and written at one end */
    uint64_t count;
    bool timer;   /* a timerfd: read gives how often it ran out since the last read */
    clockid_t clock;
    uint64_t next, interval; /* rk_now() of the next time it runs out, 0 when not set; nanoseconds between two */
    bool directory; /* an open directory with nothing to list (FilesClient.inc) */
    unsigned readers, writers; /* of a pipe: how many numbers of each end are open */
    int socket;   /* an AF_UNIX socket: its Linux type (1 stream, 2 datagram, 5 sequenced packets) */
    bool listening, shut;
    unsigned bound; /* bytes of its name: a path, or an abstract name that begins with a zero byte */
    unsigned char name[108];
    /* A connection inside the process: the other end, what it sent and this end has not read, the ends closed for
     * reading and writing. A listener keeps the server ends nobody has accepted yet. */
    struct Pipe *peer;
    struct Packet *first, *last;
    uint64_t queued;
    bool connected, read_shut, write_shut, credentials;
    struct Pipe *waiting[16];
    unsigned pending, backlog;
} Pipe;
/* One send: its bytes, and the descriptors that travel with it (numbers of this process, made when it was sent). */
typedef struct Packet {
    struct Packet *next;
    uint32_t bytes, taken, files;
    int file[8];
    unsigned char data[];
} Packet;
static void socket_gone(Pipe *p);
enum { SOCKET_ROOM = 212992 /* Linux's default send buffer */, HOST_NUMBERS = 1 << 24 /* files of the Mac, elf_host_files.inc */ };
static RKEventPage *events;
static int events_error; /* asked once */

static int need_events(void)
{
    if (events || events_error) return events_error;
    uint64_t nonce, bytes = 0;
    mach_port_t reply = MACH_PORT_NULL;
    do { arc4random_buf(&nonce, sizeof(nonce)); } while (!nonce);
    if (rk_view_request(service->grants, nonce, &reply)) return -LKL_EIO;
    memcpy(service->stage, &nonce, sizeof(nonce));
    int rc = rk_call(service, RK_NV_EVENT_PAGE, 0, 0, 0, &bytes);
    void *view = NULL;
    if (!rc && (bytes != RK_EVENT_BYTES || rk_view_receive(&reply, nonce, bytes, true, &view))) rc = -LKL_EIO;
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    events = view;
    events_error = rc;
    printf("RK_EVENTS status=%d\n", rc);
    return rc;
}

static int local_pipe(int *out, int flags)
{
    int rc = flags & ~(LKL_O_CLOEXEC | LKL_O_NONBLOCK) ? -LKL_EINVAL : need_events();
    Pipe *pipe = rc ? NULL : calloc(1, sizeof(*pipe));
    if (!pipe) return rc ? rc : -LKL_ENOMEM;
    int ends[2];
    for (unsigned i = 0; i < 2; ++i) {
        ends[i] = publish(-1, UINT64_MAX - (uintptr_t)pipe - i, false);
        if (ends[i] < 0) {
            if (i) (void)close_local(lookup(-1, ends[0]));
            else free(pipe);
            return ends[i];
        }
        LocalObject *end = *lookup(-1, ends[i]);
        end->pipe = pipe;
        end->writer = i;
        end->nonblock = flags & LKL_O_NONBLOCK;
        ++pipe->ends;
        ++*(i ? &pipe->writers : &pipe->readers);
    }
    return store_data(out, ends, sizeof(ends));
}

static int local_counter(uint64_t count, int flags)
{
    int rc = flags & ~(LKL_O_CLOEXEC | LKL_O_NONBLOCK) ? -LKL_EINVAL : need_events();
    Pipe *pipe = rc ? NULL : calloc(1, sizeof(*pipe));
    if (!pipe) return rc ? rc : -LKL_ENOMEM;
    *pipe = (Pipe){.counter = true, .count = count, .ends = 1};
    const int number = publish(-1, UINT64_MAX - (uintptr_t)pipe, false);
    if (number < 0) { free(pipe); return number; }
    LocalObject *end = *lookup(-1, number);
    end->pipe = pipe;
    end->writer = true;
    end->nonblock = flags & LKL_O_NONBLOCK;
    return number;
}

/* timerfd_create, timerfd_settime and timerfd_gettime, as Linux numbers their arguments. libcuda makes one for the
 * connection it tries to NVIDIA's profiler (Nsight Perf), then arms it; nothing outside this process sees it. */
static int local_timer(int clock, int flags)
{
    const clockid_t host = clock == 0 || clock == 8 ? CLOCK_REALTIME : clock == 1 || clock == 7 || clock == 9 ? CLOCK_MONOTONIC : (clockid_t)-1;
    if (host == (clockid_t)-1 || (flags & ~(LKL_O_CLOEXEC | LKL_O_NONBLOCK))) return -LKL_EINVAL;
    const int number = local_counter(0, flags);
    if (number < 0) return number;
    Pipe *p = (*lookup(-1, number))->pipe;
    p->counter = false;
    p->timer = true;
    p->clock = host;
    return number;
}

static uint64_t timer_nanoseconds(const int64_t *pair) { return (uint64_t)pair[0] * 1000000000u + (uint64_t)pair[1]; }

/* How often it ran out until now. A timer without interval is then not set any more. */
static uint64_t timer_ran_out(Pipe *p)
{
    const uint64_t now = rk_now();
    if (!p->next || now < p->next) return 0;
    const uint64_t times = 1 + (p->interval ? (now - p->next) / p->interval : 0);
    p->next = p->interval ? p->next + times * p->interval : 0;
    return times;
}

static int timer_left(Pipe *p, void *to)
{
    p->count += timer_ran_out(p);
    const uint64_t now = rk_now(), left = p->next > now ? p->next - now : 0;
    const int64_t value[4] = {(int64_t)(p->interval / 1000000000u), (int64_t)(p->interval % 1000000000u),
                              (int64_t)(left / 1000000000u), (int64_t)(left % 1000000000u)}; /* struct itimerspec */
    return store_data(to, value, sizeof(value));
}

static int timer_set(LocalObject *file, int flags, const void *from, void *old)
{
    int64_t value[4];
    if (!file || !file->pipe || !file->pipe->timer) return file ? -LKL_EINVAL : -LKL_EBADF;
    if (flags & ~3 /* TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET */) return -LKL_EINVAL;
    if (load_data(value, from, sizeof(value))) return -LKL_EFAULT;
    for (unsigned i = 0; i < 4; ++i) if (value[i] < 0 || ((i & 1) && value[i] > 999999999)) return -LKL_EINVAL;
    Pipe *p = file->pipe;
    if (old && timer_left(p, old)) return -LKL_EFAULT;
    uint64_t wait = timer_nanoseconds(value + 2);
    if (wait && (flags & 1)) { /* a time of its clock: how far away that is now */
        struct timespec now;
        clock_gettime(p->clock, &now);
        const uint64_t at = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
        wait = wait > at ? wait - at : 1;
    }
    p->interval = timer_nanoseconds(value);
    p->next = wait ? rk_now() + wait : 0;
    p->count = 0;
    rk_events_wake(events); /* a thread that polls it counts again */
    return 0;
}

/* --- AF_UNIX sockets ---------------------------------------------------------------------------------------------
 * A client is alone: no other process can name, find or reach a socket of its, and it reaches none of theirs. Every
 * call has the answer Linux gives a process in that position. libcuda makes three (sequenced packets): one it binds to
 * the abstract name "cuda-uvmfd-<namespace>-<pid>" and listens on, for whoever imports its memory (it polls it with
 * its other files and closes it at the end); one it connects to the MPS control path; one, with a timerfd, to
 * NVIDIA's profiler at /run/nvidia/nsight-perf/router.*. Nobody listens at either path here, as on a Linux without
 * those services. A connection to a name this process itself listens at is a real one, inside the process: both ends
 * carry data with the boundaries of their type, descriptors pass as SCM_RIGHTS (a second number for the same file,
 * as dup gives), and the ends close and shut down as on Linux. A writer whose reader is gone gets EPIPE here and
 * Linux's SIGPIPE from the loader (linux_broken_pipe in nvml_elf_probe.c), unless it asked for MSG_NOSIGNAL. */
static bool view_parent(const char *name); /* FilesClient.inc */
static int view_has(const char *name);
static int copy_file(int number);
static int transit_orphan[64]; /* descriptors of messages nobody read: closed by transit_reap() */
static unsigned transit_orphans;

/* A second number for the same open file, as dup(): a file of the owner, of the Mac, or an object of this file. */
static int transit_dup(int number)
{
    if (number >= HOST_NUMBERS) {
        const int copy = dup(number - HOST_NUMBERS);
        return copy < 0 ? -LKL_EBADF : copy + HOST_NUMBERS;
    }
    LocalObject *from = *lookup(-1, number);
    if (!from) return -LKL_EBADF;
    if (!from->pipe) return copy_file(number);
    int next = 3;
    while (next < HOST_NUMBERS && *lookup(-1, next)) ++next;
    LocalObject *copy = next < HOST_NUMBERS ? calloc(1, sizeof(*copy)) : NULL;
    if (!copy) return -LKL_EMFILE;
    Pipe *p = from->pipe;
    *copy = (LocalObject){.id = from->id, .number = next, .on = -1, .pipe = p, .writer = from->writer, .nonblock = from->nonblock, .next = objects};
    objects = copy;
    ++p->ends;
    if (!p->counter && !p->timer && !p->socket && !p->directory) ++*(from->writer ? &p->writers : &p->readers);
    return next;
}

/* With the lock, and outside close_local(): what drop_pipe() could not close while a file was being closed. */
static void transit_reap(void)
{
    while (transit_orphans) {
        const int number = transit_orphan[--transit_orphans];
        if (number >= HOST_NUMBERS) (void)close(number - HOST_NUMBERS);
        else (void)close_local(lookup(-1, number));
    }
}

static void socket_drop_packets(Pipe *p)
{
    while (p->first) {
        Packet *packet = p->first;
        p->first = packet->next;
        for (uint32_t i = 0; i < packet->files; ++i)
            if (transit_orphans < sizeof(transit_orphan) / sizeof(*transit_orphan)) transit_orphan[transit_orphans++] = packet->file[i];
        free(packet);
    }
    p->last = NULL;
    p->queued = 0;
}

/* Its last number was closed. The other end reads what is left and then the end; it can send no more. */
static void socket_gone(Pipe *p)
{
    if (p->peer) p->peer->peer = NULL;
    socket_drop_packets(p);
    for (unsigned i = 0; i < p->pending; ++i) { /* connections nobody accepted */
        Pipe *server = p->waiting[i];
        if (server->peer) server->peer->peer = NULL;
        socket_drop_packets(server);
        free(server);
    }
    p->pending = 0;
}

static int local_socket(int domain, int type, int protocol)
{
    const int kind = type & 15;
    if (domain != 1 /* AF_UNIX */) return -LKL_EAFNOSUPPORT;
    if (type & ~(15 | LKL_O_CLOEXEC | LKL_O_NONBLOCK)) return -LKL_EINVAL;
    if (kind != 1 && kind != 2 && kind != 5) return -LKL_ESOCKTNOSUPPORT;
    if (protocol && protocol != 1) return -LKL_EPROTONOSUPPORT;
    const int number = local_counter(0, type & ~15);
    if (number < 0) return number;
    Pipe *p = (*lookup(-1, number))->pipe;
    p->counter = false;
    p->socket = kind;
    return number;
}

/* struct sockaddr_un as the caller gave it: the bytes of the name, or a Linux error. */
static int socket_name(const void *address, unsigned length, unsigned char *name)
{
    unsigned char raw[110];
    if (length < 2 || length > sizeof(raw)) return -LKL_EINVAL;
    if (load_data(raw, address, length)) return -LKL_EFAULT;
    if ((raw[0] | raw[1] << 8) != 1) return -LKL_EINVAL;
    unsigned bytes = length - 2;
    if (bytes && raw[2]) bytes = (unsigned)strnlen((const char *)raw + 2, bytes); /* a path ends at its zero byte */
    memcpy(name, raw + 2, bytes);
    return (int)bytes;
}

static Pipe *socket_bound(const unsigned char *name, unsigned bytes)
{
    for (LocalObject *o = objects; o; o = o->next)
        if (o->pipe && o->pipe->socket && !o->pipe->connected && o->pipe->bound == bytes && !memcmp(o->pipe->name, name, bytes)) return o->pipe;
    return NULL;
}

/* The name of a socket into a struct sockaddr_un of the caller's, with its length. */
static int socket_tell(const Pipe *p, void *address, void *length)
{
    unsigned room = 0;
    unsigned char out[110] = {1, 0};
    if (!address || !length) return 0;
    if (load_data(&room, length, sizeof(room))) return -LKL_EFAULT;
    const unsigned bound = p ? p->bound : 0;
    if (bound) memcpy(out + 2, p->name, bound);
    const unsigned whole = 2 + bound + (bound && p->name[0] ? 1 : 0); /* a path with its zero byte */
    return store_data(address, out, room < whole ? room : whole) || store_data(length, &whole, sizeof(whole)) ? -LKL_EFAULT : 0;
}

/* Linux's struct msghdr and struct iovec (LP64). */
struct socket_message { uint64_t name; uint32_t name_bytes, pad; uint64_t vectors, count, control, control_bytes; int32_t flags, pad2; };
struct socket_vector { uint64_t base, bytes; };
enum { SOCKET_PEEK = 2, SOCKET_CTRUNC = 8, SOCKET_TRUNC = 0x20, SOCKET_DONTWAIT = 0x40 };

/* -EAGAIN when the reader's buffer is full: the caller waits or says so. */
static long socket_send(Pipe *p, const struct socket_message *m)
{
    if (!p->connected) return p->socket == 2 ? -LKL_EDESTADDRREQ : -LKL_ENOTCONN;
    Pipe *to = p->peer;
    if (p->write_shut || !to || to->read_shut) return -LKL_EPIPE;
    struct socket_vector vector[16];
    if (m->count > 16) return -LKL_EMSGSIZE;
    if (m->count && load_data(vector, (void *)(uintptr_t)m->vectors, m->count * sizeof(*vector))) return -LKL_EFAULT;
    uint64_t bytes = 0;
    for (uint64_t i = 0; i < m->count; ++i) bytes += vector[i].bytes;
    if (bytes > SOCKET_ROOM) { if (p->socket != 1) return -LKL_EMSGSIZE; bytes = SOCKET_ROOM; } /* a stream takes a part */
    if (to->first && to->queued + bytes > SOCKET_ROOM) return -LKL_EAGAIN;
    Packet *packet = calloc(1, sizeof(*packet) + bytes);
    if (!packet) return -LKL_ENOBUFS;
    long rc = 0;
    uint64_t at = 0;
    for (uint64_t i = 0; i < m->count && at < bytes && !rc; ++i) {
        const uint64_t part = vector[i].bytes < bytes - at ? vector[i].bytes : bytes - at;
        if (part && load_data(packet->data + at, (void *)(uintptr_t)vector[i].base, part)) rc = -LKL_EFAULT;
        at += part;
    }
    /* Ancillary data: SCM_RIGHTS makes the second numbers now, as Linux takes its references when it sends. */
    for (uint64_t offset = 0; !rc && m->control && offset + 16 <= m->control_bytes;) {
        struct { uint64_t bytes; int32_t level, type; } header;
        if (load_data(&header, (void *)(uintptr_t)(m->control + offset), sizeof(header))) { rc = -LKL_EFAULT; break; }
        if (header.bytes < 16 || header.bytes > m->control_bytes - offset) { rc = -LKL_EINVAL; break; }
        if (header.level == 1 && header.type == 1) {
            const uint64_t count = (header.bytes - 16) / 4;
            int given[8];
            if (count > 8 - packet->files) { rc = -LKL_EINVAL; break; }
            if (count && load_data(given, (void *)(uintptr_t)(m->control + offset + 16), count * 4)) { rc = -LKL_EFAULT; break; }
            for (uint64_t i = 0; i < count && !rc; ++i) {
                const int copy = transit_dup(given[i]);
                if (copy < 0) rc = -LKL_EBADF;
                else packet->file[packet->files++] = copy;
            }
        } else if (header.level != 1 || header.type != 2 /* SCM_CREDENTIALS: its own, which is what the reader is told */) rc = -LKL_EINVAL;
        offset += (header.bytes + 7) & ~7ull;
    }
    if (rc) {
        for (uint32_t i = 0; i < packet->files; ++i)
            if (transit_orphans < sizeof(transit_orphan) / sizeof(*transit_orphan)) transit_orphan[transit_orphans++] = packet->file[i];
        free(packet);
        transit_reap();
        return rc;
    }
    packet->bytes = (uint32_t)bytes;
    if (to->last) to->last->next = packet; else to->first = packet;
    to->last = packet;
    to->queued += bytes;
    rk_events_wake(events);
    return (long)bytes;
}

/* -EAGAIN when nothing has arrived and the other end can still send. */
static long socket_receive(Pipe *p, struct socket_message *m, int flags)
{
    if (!p->connected) return p->socket == 1 ? -LKL_EINVAL : -LKL_ENOTCONN;
    Packet *packet = p->first;
    m->flags = 0;
    m->name_bytes = 0;
    const uint64_t control_room = m->control_bytes;
    m->control_bytes = 0;
    if (!packet) return p->read_shut || !p->peer || p->peer->write_shut ? 0 : -LKL_EAGAIN;
    struct socket_vector vector[16];
    if (m->count > 16) return -LKL_EMSGSIZE;
    if (m->count && load_data(vector, (void *)(uintptr_t)m->vectors, m->count * sizeof(*vector))) return -LKL_EFAULT;
    uint64_t done = 0;
    const uint64_t have = packet->bytes - packet->taken;
    for (uint64_t i = 0; i < m->count && done < have; ++i) {
        const uint64_t part = vector[i].bytes < have - done ? vector[i].bytes : have - done;
        if (part && store_data((void *)(uintptr_t)vector[i].base, packet->data + packet->taken + done, part)) return -LKL_EFAULT;
        done += part;
    }
    const bool whole = p->socket != 1; /* a record is read at once and what does not fit is lost; a stream goes on */
    if (whole && done < have) m->flags |= SOCKET_TRUNC;
    if (flags & SOCKET_PEEK) return (long)(whole && (flags & SOCKET_TRUNC) ? have : done);
    uint64_t at = 0;
    if (p->credentials && m->control && control_room >= 32) {
        const char *root = getenv("READY_ELF_ROOT"); /* the identity the loader gives the libraries */
        const bool own = root && !strcmp(root, "0");
        const struct { uint64_t bytes; int32_t level, type, pid; uint32_t uid, gid; int32_t pad; } note =
            {28, 1, 2, (int32_t)getpid(), own ? getuid() : 0, own ? getgid() : 0, 0};
        if (store_data((void *)(uintptr_t)m->control, &note, 32)) return -LKL_EFAULT;
        at = 32;
    }
    if (packet->files && !packet->taken) {
        const uint64_t need = 16 + 4ull * packet->files, padded = (need + 7) & ~7ull;
        if (m->control && control_room - at >= need) {
            unsigned char note[16 + 4 * 8 + 4] = {0};
            const struct { uint64_t bytes; int32_t level, type; } header = {need, 1, 1};
            memcpy(note, &header, sizeof(header));
            memcpy(note + 16, packet->file, 4ull * packet->files);
            if (store_data((void *)(uintptr_t)(m->control + at), note, control_room - at >= padded ? padded : need)) return -LKL_EFAULT;
            at += control_room - at >= padded ? padded : need;
        } else { /* no room for them: closed, and the reader is told */
            m->flags |= SOCKET_CTRUNC;
            for (uint32_t i = 0; i < packet->files; ++i)
                if (transit_orphans < sizeof(transit_orphan) / sizeof(*transit_orphan)) transit_orphan[transit_orphans++] = packet->file[i];
        }
        packet->files = 0;
    }
    m->control_bytes = at;
    packet->taken += (uint32_t)done;
    p->queued -= whole ? have : done;
    if (whole || packet->taken == packet->bytes) {
        p->first = packet->next;
        if (!p->first) p->last = NULL;
        free(packet);
    }
    /* A stream has no boundaries: the read goes on into what was sent next, up to a send that carries descriptors. */
    uint64_t filled = done, vector_at = 0, inside = 0;
    for (uint64_t skip = done; !whole && vector_at < m->count && skip >= vector[vector_at].bytes;) skip -= vector[vector_at++].bytes, inside = 0;
    if (!whole && vector_at < m->count) { uint64_t before = 0; for (uint64_t i = 0; i < vector_at; ++i) before += vector[i].bytes; inside = done - before; }
    while (!whole && vector_at < m->count && p->first && !p->first->files) {
        Packet *next = p->first;
        const uint64_t left = next->bytes - next->taken, space = vector[vector_at].bytes - inside, part = left < space ? left : space;
        if (part && store_data((void *)(uintptr_t)(vector[vector_at].base + inside), next->data + next->taken, part)) break;
        next->taken += (uint32_t)part; filled += part; inside += part; p->queued -= part;
        if (inside == vector[vector_at].bytes) { ++vector_at; inside = 0; }
        if (next->taken == next->bytes) { p->first = next->next; if (!p->first) p->last = NULL; free(next); }
    }
    done = filled;
    transit_reap();
    rk_events_wake(events); /* room for a writer that waits */
    return (long)(whole && (flags & SOCKET_TRUNC) ? have : done);
}

/* With the lock. Every socket call that does not wait. */
static long socket_call(long nr, const long *a)
{
    transit_reap();
    if (nr == __lkl__NR_socket) return local_socket((int)a[0], (int)a[1], (int)a[2]);
    LocalObject *file = *lookup(-1, (int)a[0]);
    if (!file) return -LKL_EBADF;
    if (!file->pipe || !file->pipe->socket) return -LKL_ENOTSOCK;
    Pipe *p = file->pipe;
    unsigned char name[108];
    if (nr == __lkl__NR_bind || nr == __lkl__NR_connect) {
        const int bytes = socket_name((void *)a[1], (unsigned)a[2], name);
        if (bytes < 0) return bytes;
        if (!bytes) return -LKL_EINVAL; /* Linux would pick a name itself: nothing here asks for that */
        Pipe *other = socket_bound(name, (unsigned)bytes);
        int rc;
        char path[109];
        memcpy(path, name, (size_t)bytes);
        path[bytes] = 0;
        const int has = name[0] == '/' && bytes < 96 ? view_has(path) : 0;
        if (nr == __lkl__NR_bind) {
            rc = p->bound || p->connected ? -LKL_EINVAL : other || has ? -LKL_EADDRINUSE :
                 !name[0] ? 0 : name[0] == '/' && bytes < 96 && view_parent(path) ? -LKL_EACCES : -LKL_ENOENT;
            if (!rc) { memcpy(p->name, name, (size_t)bytes); p->bound = (unsigned)bytes; }
        } else if (p->connected) rc = -LKL_EISCONN;
        else if (p->listening) rc = -LKL_EINVAL;
        else if (!other || !other->listening || other->shut || p->socket == 2)
            rc = name[0] && !other && !has ? -LKL_ENOENT : -LKL_ECONNREFUSED; /* no such file; or nobody listens there */
        else if (other->socket != p->socket) rc = -LKL_EPROTOTYPE;
        else if (other->pending >= (other->backlog < 16 ? other->backlog : 16)) rc = -LKL_EAGAIN;
        else {
            Pipe *server = calloc(1, sizeof(*server));
            if (!server) return -LKL_ENOMEM;
            server->socket = p->socket;
            server->bound = other->bound; /* an accepted socket has its listener's name */
            memcpy(server->name, other->name, other->bound);
            server->peer = p;
            server->connected = p->connected = true;
            p->peer = server;
            other->waiting[other->pending++] = server;
            rk_events_wake(events);
            rc = 0;
        }
        printf("RK_SOCKET call=%s abstract=%d name=%.*s status=%d\n", nr == __lkl__NR_bind ? "bind" : "connect", !name[0],
               bytes - !name[0], (const char *)name + !name[0], rc);
        return rc;
    }
    if (nr == __lkl__NR_listen) {
        if (p->socket == 2) return -LKL_EOPNOTSUPP;
        if (!p->bound || p->connected) return -LKL_EINVAL;
        p->listening = true;
        p->backlog = a[1] < 1 ? 1 : (unsigned)a[1];
        return 0;
    }
    if (nr == __lkl__NR_shutdown) {
        if ((unsigned long)a[1] > 2) return -LKL_EINVAL;
        if (!p->connected && !p->listening) return -LKL_ENOTCONN;
        if (p->listening) p->shut = true;
        if (a[1] != 1) p->read_shut = true;
        if (a[1] != 0) p->write_shut = true;
        rk_events_wake(events);
        return 0;
    }
    if (nr == __lkl__NR_getsockname) return socket_tell(p, (void *)a[1], (void *)a[2]);
    if (nr == __lkl__NR_getpeername) return p->connected && p->peer ? socket_tell(p->peer, (void *)a[1], (void *)a[2]) : -LKL_ENOTCONN;
    if (nr == __lkl__NR_setsockopt) {
        int value = 0;
        if (a[1] != 1 /* SOL_SOCKET */) return -LKL_EOPNOTSUPP;
        if ((unsigned long)a[4] < 4) return -LKL_EINVAL;
        if (load_data(&value, (void *)a[3], sizeof(value))) return -LKL_EFAULT;
        if (a[2] == 16 /* SO_PASSCRED */) p->credentials = value != 0;
        return 0;
    }
    if (nr == __lkl__NR_getsockopt) {
        unsigned room = 0;
        int value[3] = {0};
        unsigned bytes = sizeof(value[0]);
        if (a[1] != 1) return -LKL_EOPNOTSUPP;
        if (load_data(&room, (void *)a[4], sizeof(room))) return -LKL_EFAULT;
        switch ((int)a[2]) {
        case 3: value[0] = p->socket; break;       /* SO_TYPE */
        case 4: break;                             /* SO_ERROR */
        case 16: value[0] = p->credentials; break; /* SO_PASSCRED */
        case 30: value[0] = p->listening; break;   /* SO_ACCEPTCONN */
        case 39: value[0] = 1; break;              /* SO_DOMAIN */
        case 17: {                                 /* SO_PEERCRED: the other end is this process */
            const char *root = getenv("READY_ELF_ROOT");
            const bool own = root && !strcmp(root, "0");
            if (!p->connected) return -LKL_ENOTCONN;
            value[0] = (int)getpid(); value[1] = own ? (int)getuid() : 0; value[2] = own ? (int)getgid() : 0;
            bytes = sizeof(value);
            break;
        }
        default: return -LKL_ENOPROTOOPT;
        }
        if (room > bytes) room = bytes;
        return store_data((void *)a[3], value, room) || store_data((void *)a[4], &room, sizeof(room)) ? -LKL_EFAULT : 0;
    }
    return -LKL_EINVAL;
}

/* With the lock. send, sendto, sendmsg, recv, recvfrom, recvmsg, and read and write of a socket: one try. */
static long socket_move(long nr, const long *a, bool *waits)
{
    transit_reap();
    LocalObject *file = *lookup(-1, (int)a[0]);
    *waits = false;
    if (!file) return -LKL_EBADF;
    if (!file->pipe || !file->pipe->socket) return -LKL_ENOTSOCK;
    Pipe *p = file->pipe;
    const bool message = nr == __lkl__NR_sendmsg || nr == __lkl__NR_recvmsg;
    const bool sending = nr == __lkl__NR_sendmsg || nr == __lkl__NR_sendto || nr == __lkl__NR_write;
    const int flags = message ? (int)a[2] : nr == __lkl__NR_sendto || nr == __lkl__NR_recvfrom ? (int)a[3] : 0;
    struct socket_message m = {0};
    struct socket_vector one = {(uint64_t)a[1], (uint64_t)a[2]};
    if (message) { if (load_data(&m, (void *)a[1], sizeof(m))) return -LKL_EFAULT; }
    else { m.vectors = (uint64_t)(uintptr_t)&one; m.count = 1; }
    if (sending && nr == __lkl__NR_sendto && a[4] && p->socket != 2 && p->connected) return -LKL_EISCONN;
    long rc = sending ? socket_send(p, &m) : socket_receive(p, &m, flags);
    if (rc == -LKL_EAGAIN && !file->nonblock && !(flags & SOCKET_DONTWAIT)) *waits = true;
    if (!sending && rc >= 0) {
        if (message && store_data((void *)a[1], &m, sizeof(m))) return -LKL_EFAULT;
        if (nr == __lkl__NR_recvfrom && a[4] && a[5]) { const unsigned none = 0; if (store_data((void *)a[5], &none, sizeof(none))) return -LKL_EFAULT; }
    }
    return rc;
}

static bool socket_number(long nr)
{
    return nr == __lkl__NR_socket || nr == __lkl__NR_bind || nr == __lkl__NR_connect || nr == __lkl__NR_listen ||
           nr == __lkl__NR_shutdown || nr == __lkl__NR_getsockname || nr == __lkl__NR_getpeername || nr == __lkl__NR_setsockopt ||
           nr == __lkl__NR_getsockopt;
}
static bool socket_moves(long nr)
{
    return nr == __lkl__NR_sendto || nr == __lkl__NR_sendmsg || nr == __lkl__NR_recvfrom || nr == __lkl__NR_recvmsg;
}

static long move_count(Pipe *p, void *data, size_t bytes, bool writing)
{
    if (p->timer) {
        if (writing) return -LKL_EINVAL;
        p->count += timer_ran_out(p);
    }
    uint64_t value = p->count;
    if (bytes < sizeof(value)) return -LKL_EINVAL;
    if (writing) {
        if (load_data(&value, data, sizeof(value))) return -LKL_EFAULT;
        if (value == UINT64_MAX) return -LKL_EINVAL;
        if (value > UINT64_MAX - 1 - p->count) return -LKL_EAGAIN;
        p->count += value;
        if (value) rk_events_wake(events);
    } else {
        if (!value) return -LKL_EAGAIN;
        if (store_data(data, &value, sizeof(value))) return -LKL_EFAULT;
        p->count = 0;
        rk_events_wake(events);
    }
    return sizeof(value);
}

static void drop_pipe(LocalObject *end)
{
    Pipe *p = end->pipe;
    if (!p->counter && !p->timer && !p->socket && !p->directory) --*(end->writer ? &p->writers : &p->readers);
    if (!--p->ends) {
        if (p->socket) socket_gone(p);
        free(p);
    }
    if (events) rk_events_wake(events);
}

static long move_pipe(LocalObject *end, void *data, size_t bytes, bool writing)
{
    Pipe *p = end->pipe;
    if (p->directory) return writing ? -LKL_EBADF : -LKL_EISDIR;
    if (p->socket) return -LKL_ENOTCONN;
    if (p->counter || p->timer) return move_count(p, data, bytes, writing);
    if (writing != end->writer) return -LKL_EBADF;
    size_t n = writing ? sizeof(p->data) - p->used : p->used;
    if (n > bytes) n = bytes;
    if (!bytes) return 0;
    if (writing && !p->readers) return -LKL_EPIPE; /* nobody can read it any more: the loader adds Linux's SIGPIPE */
    if (!n) return !writing && !p->writers ? 0 : -LKL_EAGAIN;
    for (size_t i = 0; i < n; ++i) {
        unsigned char *slot = &p->data[(p->start + (writing ? p->used + i : i)) % sizeof(p->data)];
        if (writing ? load_data(slot, (char *)data + i, 1) : store_data((char *)data + i, slot, 1)) return -LKL_EFAULT;
    }
    if (writing) { p->used += (unsigned)n; rk_events_wake(events); }
    else { p->used -= (unsigned)n; p->start = (p->start + (unsigned)n) % sizeof(p->data); }
    return (long)n;
}

/* A second number for one file of the owner. The file closes with the last. */
static int copy_file(int number)
{
    LocalObject *from = *lookup(-1, number);
    if (!from) return -LKL_EBADF;
    if (from->pipe) return -LKL_EOPNOTSUPP;
    int next = 3;
    while (next < (1 << 24) && *lookup(-1, next)) ++next;
    LocalObject *copy = next < (1 << 24) ? calloc(1, sizeof(*copy)) : NULL;
    if (!copy) return -LKL_EMFILE;
    *copy = (LocalObject){.id = from->id, .number = next, .on = -1, .slot = from->slot, .seen = from->seen, .next = objects};
    objects = copy;
    return next;
}

/* uname and sysinfo. There is no Linux system behind this process to describe:
 * the kernel's name is that of the owner's, memory, swap, load and time since
 * the start are the Mac's as macOS measures them now (free memory is its count
 * of free pages; buffers and shared memory have no counterpart and stay 0), and
 * the tasks are the threads of this process, the only one of its Linux. */
static int describe_system(long nr, void *to)
{
    if (nr == __lkl__NR_uname) {
        const char text[6][65] = {"Linux", "ready", "6.12.0", "#1 Ready", "aarch64", ""};
        return store_data(to, text, sizeof(text));
    }
    struct lkl_sysinfo info = {.mem_unit = 1};
    uint64_t memory = 0;
    size_t size = sizeof(memory);
    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const mach_port_t host = mach_host_self();
    const kern_return_t kr = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr || sysctlbyname("hw.memsize", &memory, &size, NULL, 0)) return -LKL_EIO;
    info.totalram = memory;
    info.freeram = (uint64_t)vm.free_count * vm_kernel_page_size;
    struct xsw_usage swap;
    size = sizeof(swap);
    if (!sysctlbyname("vm.swapusage", &swap, &size, NULL, 0)) { info.totalswap = swap.xsu_total; info.freeswap = swap.xsu_avail; }
    struct timeval boot;
    size = sizeof(boot);
    info.uptime = !sysctlbyname("kern.boottime", &boot, &size, NULL, 0) ? (long)(time(NULL) - boot.tv_sec) : (long)(rk_now() / 1000000000);
    double load[3];
    if (getloadavg(load, 3) == 3) for (unsigned i = 0; i < 3; ++i) info.loads[i] = (unsigned long)(load[i] * 65536.0);
    thread_act_array_t threads;
    mach_msg_type_number_t alive = 0;
    if (!task_threads(mach_task_self(), &threads, &alive)) {
        for (mach_msg_type_number_t i = 0; i < alive; ++i) (void)mach_port_deallocate(mach_task_self(), threads[i]);
        (void)vm_deallocate(mach_task_self(), (vm_address_t)threads, alive * sizeof(*threads));
    }
    info.procs = (unsigned short)(alive ? alive : 1);
    return store_data(to, &info, sizeof(info));
}

/* Calls that can sleep. The table lock is never held while they do. */
static bool waiting_call(long nr, const long *a, long *out)
{
    if (nr == __lkl__NR_pipe2) {
        pthread_mutex_lock(&lock);
        *out = local_pipe((int *)a[0], (int)a[1]);
        pthread_mutex_unlock(&lock);
        return true;
    }
    if (nr == __lkl__NR_eventfd2) {
        pthread_mutex_lock(&lock);
        *out = local_counter((unsigned)a[0], (int)a[1]);
        pthread_mutex_unlock(&lock);
        return true;
    }
    if (socket_number(nr)) {
        pthread_mutex_lock(&lock);
        *out = need_events() ? events_error : socket_call(nr, a);
        pthread_mutex_unlock(&lock);
        return true;
    }
    if (socket_moves(nr) || nr == __lkl__NR_read || nr == __lkl__NR_write) {
        for (;;) {
            pthread_mutex_lock(&lock);
            LocalObject *file = *lookup(-1, (int)a[0]);
            if (!socket_moves(nr) && (!file || !file->pipe || !file->pipe->socket)) { pthread_mutex_unlock(&lock); break; } /* another kind of file */
            bool waits = false;
            *out = need_events() ? events_error : socket_move(nr, a, &waits);
            const uint32_t seen = events ? atomic_load(&events->sequence) : 0;
            pthread_mutex_unlock(&lock);
            if (!waits) return true;
            rk_events_wait(events, seen, UINT64_MAX);
        }
    }
    if (nr == __lkl__NR_accept || nr == __lkl__NR_accept4) {
        /* The server end of a connection this process made to its own listener. With none, a listener that waits
         * does so until it is shut down (EINVAL, as Linux) or closed. */
        for (;;) {
            pthread_mutex_lock(&lock);
            LocalObject *file = *lookup(-1, (int)a[0]);
            Pipe *p = file ? file->pipe : NULL;
            const int flags = nr == __lkl__NR_accept4 ? (int)a[3] : 0;
            *out = !file ? -LKL_EBADF : !p || !p->socket ? -LKL_ENOTSOCK : p->socket == 2 ? -LKL_EOPNOTSUPP :
                   !p->listening || p->shut || (flags & ~(LKL_O_CLOEXEC | LKL_O_NONBLOCK)) ? -LKL_EINVAL :
                   p->pending ? 0 : file->nonblock ? -LKL_EAGAIN : 1;
            if (!*out) {
                Pipe *server = p->waiting[0];
                const int number = publish(-1, UINT64_MAX - (uintptr_t)server, false);
                if (number >= 0) {
                    memmove(p->waiting, p->waiting + 1, --p->pending * sizeof(*p->waiting));
                    LocalObject *end = *lookup(-1, number);
                    end->pipe = server;
                    end->writer = true;
                    end->nonblock = flags & LKL_O_NONBLOCK;
                    server->ends = 1;
                    if (socket_tell(server->peer, (void *)a[1], (void *)a[2])) { (void)close_local(lookup(-1, number)); *out = -LKL_EFAULT; }
                    else *out = number;
                } else *out = number;
            }
            const uint32_t seen = events ? atomic_load(&events->sequence) : 0;
            pthread_mutex_unlock(&lock);
            if (*out != 1) return true;
            rk_events_wait(events, seen, UINT64_MAX);
        }
    }
    if (nr == __lkl__NR_timerfd_create || nr == __lkl__NR_timerfd_settime || nr == __lkl__NR_timerfd_gettime) {
        pthread_mutex_lock(&lock);
        LocalObject *file = nr == __lkl__NR_timerfd_create ? NULL : *lookup(-1, (int)a[0]);
        if (nr == __lkl__NR_timerfd_create) *out = local_timer((int)a[0], (int)a[1]);
        else if (nr == __lkl__NR_timerfd_settime) *out = timer_set(file, (int)a[1], (void *)a[2], (void *)a[3]);
        else *out = !file ? -LKL_EBADF : !file->pipe || !file->pipe->timer ? -LKL_EINVAL : timer_left(file->pipe, (void *)a[1]);
        pthread_mutex_unlock(&lock);
        return true;
    }
    if (nr == __lkl__NR_read || nr == __lkl__NR_write) {
        for (;;) {
            pthread_mutex_lock(&lock);
            LocalObject *end = *lookup(-1, (int)a[0]);
            if (!end || !end->pipe) { pthread_mutex_unlock(&lock); return false; }
            const uint32_t seen = atomic_load(&events->sequence);
            *out = move_pipe(end, (void *)a[1], (size_t)a[2], nr == __lkl__NR_write);
            const bool again = *out == -LKL_EAGAIN && !end->nonblock;
            /* A timer that is set wakes its reader by itself; one that is not waits to be set. */
            const uint64_t now = rk_now(), next = end->pipe->timer ? end->pipe->next : 0;
            pthread_mutex_unlock(&lock);
            if (!again) return true;
            rk_events_wait(events, seen, !next ? UINT64_MAX : next > now ? next - now : 1);
        }
    }
    if (nr != __lkl__NR_ppoll) return false;
    struct lkl_pollfd polls[RK_EVENT_FILES];
    const unsigned long count = (unsigned long)a[1];
    struct { int64_t s, ns; } limit = {0, 0};
    *out = count > RK_EVENT_FILES ? -LKL_EINVAL : load_data(polls, (void *)a[0], count * sizeof(*polls));
    if (!*out && a[2]) *out = load_data(&limit, (void *)a[2], sizeof(limit));
    if (*out) return true;
    const uint64_t began = rk_now();
    const uint64_t wait = a[2] ? (uint64_t)limit.s * 1000000000u + (uint64_t)limit.ns : UINT64_MAX;
    for (;;) {
        pthread_mutex_lock(&lock);
        int rc = need_events();
        if (rc) { pthread_mutex_unlock(&lock); *out = rc; return true; }
        const uint32_t seen = atomic_load(&events->sequence);
        long ready = 0;
        uint64_t timer = UINT64_MAX; /* until the first timer among them runs out */
        for (unsigned long i = 0; i < count; ++i) {
            polls[i].revents = 0;
            if (polls[i].fd < 0) continue;
            LocalObject *file = *lookup(-1, polls[i].fd);
            short now = 0;
            if (!file) now = LKL_POLLNVAL;
            else if (file->pipe && file->pipe->timer) {
                Pipe *p = file->pipe;
                p->count += timer_ran_out(p);
                now = p->count ? LKL_POLLIN : 0;
                const uint64_t clock = rk_now();
                if (!now && p->next && (polls[i].events & LKL_POLLIN) && p->next - clock < timer) timer = p->next > clock ? p->next - clock : 1;
            } else if (file->pipe && file->pipe->socket) {
                const Pipe *p = file->pipe;
                /* A listener: a connection to take. A connection: something to read (the end too), room to write,
                 * the other end closed. A socket connected to nobody can only be hung up. */
                if (p->listening) now = (p->pending ? LKL_POLLIN : 0) | (p->shut ? LKL_POLLHUP : 0);
                else if (!p->connected) now = LKL_POLLOUT | LKL_POLLHUP;
                else now = (p->first || p->read_shut || !p->peer || p->peer->write_shut ? LKL_POLLIN : 0) |
                           (p->peer && !p->write_shut && (!p->peer->first || p->peer->queued < SOCKET_ROOM) ? LKL_POLLOUT : 0) |
                           (!p->peer || (p->read_shut && p->write_shut) ? LKL_POLLHUP : 0);
            } else if (file->pipe) {
                if (file->pipe->counter) now = LKL_POLLOUT | (file->pipe->count ? LKL_POLLIN : 0);
                else if (file->writer) now = file->pipe->used < sizeof(file->pipe->data) ? LKL_POLLOUT : 0;
                else now = (file->pipe->used ? LKL_POLLIN : 0) | (!file->pipe->writers ? LKL_POLLHUP : 0);
            } else if (file->slot) {
                const uint32_t pending = atomic_load(&events->pending[file->slot]);
                if (pending != file->seen) { now = LKL_POLLIN | LKL_POLLPRI; file->seen = pending; }
            }
            polls[i].revents = now & (polls[i].events | LKL_POLLNVAL | LKL_POLLHUP | LKL_POLLERR);
            ready += polls[i].revents != 0;
        }
        pthread_mutex_unlock(&lock);
        const uint64_t spent = rk_now() - began;
        if (ready || spent >= wait) {
            *out = store_data((void *)a[0], polls, count * sizeof(*polls));
            if (!*out) *out = ready;
            return true;
        }
        const uint64_t left = wait == UINT64_MAX ? wait : wait - spent;
        rk_events_wait(events, seen, timer < left ? timer : left);
    }
}
