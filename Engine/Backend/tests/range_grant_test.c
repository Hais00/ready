/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Real processes and real Darwin VM objects. No kernel, PCI or GPU. */
#include "../SharedLKL/RangeGrant.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno); abort(); } } while (0)
#define BYTES 65536u
#define NONCE 0x5ead1234u
extern char **environ;
typedef struct { pid_t pid; int fd; mach_port_t port; audit_token_t token; } Peer;

static void say(int fd, char c) { CHECK(write(fd, &c, 1) == 1); }
static char hear(int fd) { char c = 0; CHECK(read(fd, &c, 1) == 1); return c; }

static int child(const char *how)
{
    mach_port_t grants = rk_grants_adopt(), reply;
    CHECK(grants);
    CHECK(!rk_grants_adopt()); /* single use, nothing left for descendants */
    uint64_t nonce = strcmp(how, "badnonce") ? NONCE : NONCE + 1;
    CHECK(!rk_view_request(grants, nonce, &reply));
    say(3, 'a');
    if (!strcmp(how, "badnonce")) for (;;) pause();
    if (!strcmp(how, "inflight")) { say(3, 'r'); for (;;) pause(); } /* never receives */
    volatile uint64_t *v;
    bool writable = strcmp(how, "readonly");
    CHECK(!rk_view_receive(&reply, nonce, BYTES, writable, (void **)&v));
    CHECK(v[8] == 0x1122334455667788ull);
    CHECK(v[BYTES / 8 - 1] == 0x99aabbccddeeff00ull);
    if (!writable) {
        /* Neither the view nor its maximum protection can gain writes. */
        CHECK(mach_vm_protect(mach_task_self(), (uintptr_t)v, BYTES, FALSE, VM_PROT_READ | VM_PROT_WRITE));
        CHECK(mprotect((void *)v, BYTES, PROT_READ | PROT_EXEC));
    }
    if (!strcmp(how, "fork")) {
        /* Deliberately hostile: undo the inheritance chosen by the library. */
        CHECK(!mach_vm_inherit(mach_task_self(), (uintptr_t)v, BYTES, VM_INHERIT_SHARE));
        if (!fork()) { say(3, 'r'); for (;;) ++v[0]; }
        for (;;) pause();
    }
    if (!strcmp(how, "coop")) { CHECK(!rk_view_drop((void *)v, BYTES)); say(3, 'r'); for (;;) pause(); }
    say(3, 'r');
    for (;;) if (writable) ++v[1];
}

static Peer start(const char *self, const char *how)
{
    Peer p = {0};
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!rk_grants_open(&p.port));
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t files;
    CHECK(!posix_spawnattr_init(&attr) && !posix_spawn_file_actions_init(&files));
    CHECK(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP));
    CHECK(!rk_grants_inherit(&attr, p.port));
    CHECK(!posix_spawn_file_actions_adddup2(&files, pair[1], 3));
    CHECK(!posix_spawn_file_actions_addinherit_np(&files, 2));
    char *argv[] = {(char *)self, "child", (char *)how, NULL};
    CHECK(!posix_spawn(&p.pid, self, &files, &attr, argv, environ));
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attr);
    close(pair[1]);
    p.fd = pair[0];
    CHECK(hear(p.fd) == 'a');
    /* Same identity the kernel stamps on messages from this exact process. */
    mach_port_t name;
    mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
    CHECK(!task_name_for_pid(mach_task_self(), p.pid, &name));
    CHECK(!task_info(name, TASK_AUDIT_TOKEN, (task_info_t)&p.token, &n));
    mach_port_deallocate(mach_task_self(), name);
    return p;
}

static void stop(Peer *p)
{
    int status = 0;
    CHECK(!rk_peer_destroy(p->pid, &status) && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    rk_grants_close(&p->port);
}

static void *backing(bool shm)
{
    void *base;
    if (shm) {
        char name[32];
        snprintf(name, sizeof(name), "/rkg%d", getpid());
        int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(fd >= 0 && !shm_unlink(name) && !ftruncate(fd, 1 << 20));
        base = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
    } else base = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(base != MAP_FAILED);
    memset(base, 0x5a, 1 << 20);
    return base;
}

static void scenario(const char *self, const char *how, bool shm)
{
    char *base = backing(shm);
    volatile uint64_t *cell = (void *)(base + 4 * BYTES);
    cell[8] = 0x1122334455667788ull;
    cell[BYTES / 8 - 1] = 0x99aabbccddeeff00ull;
    RKRange r;
    CHECK(!rk_range_open(&r, (void *)cell, BYTES) && rk_range_settled(&r, 0));
    if (!strcmp(how, "badnonce")) {
        Peer p = start(self, how);
        CHECK(rk_range_lend(&r, p.port, &p.token, NONCE, true) == EACCES && !r.granted && rk_range_settled(&r, 0));
        stop(&p);
        close(p.fd);
        munmap(base, 1 << 20);
        return;
    }
    Peer q = start(self, "badnonce");
    audit_token_t other = q.token;
    ++other.val[7]; /* pid version: a recycled pid is not this process */
    CHECK(rk_range_lend(&r, q.port, &other, NONCE + 1, true) == EACCES && !r.granted);
    stop(&q);
    close(q.fd);
    Peer p = start(self, how);
    CHECK(!rk_range_lend(&r, p.port, &p.token, NONCE, strcmp(how, "readonly")));
    CHECK(hear(p.fd) == 'r');
    CHECK(!rk_range_settled(&r, 0) && r.state == RK_RANGE_READY); /* outstanding is not a failure */
    if (!strcmp(how, "busy")) {
        CHECK(!rk_peer_halt(p.pid, 2000));
        uint64_t a = cell[1];
        usleep(30000);
        CHECK(cell[1] == a);
        CHECK(!rk_peer_resume(p.pid));
        usleep(30000);
        CHECK(cell[1] != a);
        CHECK(!rk_peer_halt(p.pid, 2000)); /* destroy works from the halted state */
    }
    const bool hostile = !strcmp(how, "fork");
    CHECK(rk_range_bounded(&r) == !hostile);
    stop(&p);
    rk_range_retire(&r);
    if (hostile) {
        /* The direct child is dead and reaped. Its descendant still writes. */
        uint64_t a = cell[0];
        usleep(30000);
        CHECK(cell[0] != a);
        CHECK(!rk_range_bounded(&r) && !rk_range_settled(&r, 50) && r.state == RK_RANGE_UNCERTAIN);
        CHECK(rk_range_lend(&r, MACH_PORT_NULL, &p.token, 1, true) == EPERM);
        killpg(p.pid, SIGKILL);
        char c;
        while (read(p.fd, &c, 1) > 0) {}
        CHECK(!rk_range_settled(&r, 1000)); /* sticky even after the alias is gone */
    } else CHECK(rk_range_settled(&r, 1000) && rk_range_references(&r) == r.baseline);
    close(p.fd);
    munmap(base, 1 << 20);
}

static void pair(const char *self)
{
    char *base = backing(true);
    volatile uint64_t *cell = (void *)base;
    cell[8] = 0x1122334455667788ull;
    cell[BYTES / 8 - 1] = 0x99aabbccddeeff00ull;
    RKRange r;
    CHECK(!rk_range_open(&r, base, BYTES));
    Peer a = start(self, "readonly"), b = start(self, "busy");
    CHECK(!rk_range_lend(&r, a.port, &a.token, NONCE, false) && hear(a.fd) == 'r');
    CHECK(!rk_range_lend(&r, b.port, &b.token, NONCE, true) && hear(b.fd) == 'r');
    stop(&a);
    rk_range_retire(&r);
    CHECK(rk_range_bounded(&r) && !rk_range_settled(&r, 0)); /* bounded, never called proof */
    uint64_t seen = cell[1];
    usleep(30000);
    CHECK(cell[1] != seen); /* B continues while A is revoked */
    Peer again = start(self, "readonly");
    CHECK(!rk_range_lend(&r, again.port, &again.token, NONCE, false) && hear(again.fd) == 'r');
    stop(&again);
    rk_range_retire(&r);
    stop(&b);
    rk_range_retire(&r);
    CHECK(rk_range_settled(&r, 1000) && r.granted == 3 && r.retired == 3);
    rk_range_retire(&r);
    CHECK(r.state == RK_RANGE_UNCERTAIN);
    close(a.fd); close(b.fd); close(again.fd);
    munmap(base, 1 << 20);
}

static void scattered(const char *self)
{
    char *base = backing(true);
    memset(base, 0, 1 << 20);
    RKRun runs[4];
    for (unsigned i = 0; i < 4; ++i) runs[i] = (RKRun){(uintptr_t)base + (14 - 4 * i) * 16384u, 16384};
    ((uint64_t *)runs[0].address)[8] = 0x1122334455667788ull;
    ((uint64_t *)runs[3].address)[16384 / 8 - 1] = 0x99aabbccddeeff00ull;
    Peer p = start(self, "busy");
    CHECK(rk_runs_lend(runs, RK_RUNS + 1, p.port, &p.token, NONCE, true) == EPERM);
    CHECK(!rk_runs_lend(runs, 4, p.port, &p.token, NONCE, true) && hear(p.fd) == 'r');
    volatile uint64_t *cell = (void *)runs[0].address;
    uint64_t seen = cell[1];
    usleep(30000);
    CHECK(cell[1] != seen);
    /* The owner maps more of the object meanwhile. Only the client counts. */
    uint64_t object, offset;
    unsigned before, after;
    CHECK(rk_object_at(runs[0].address, 16384, &object, &offset) && rk_outside_references(base, object, &before));
    mach_vm_address_t extra = 0;
    vm_prot_t now, most;
    CHECK(!mach_vm_remap(mach_task_self(), &extra, 32768, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (uintptr_t)base, FALSE,
                         &now, &most, VM_INHERIT_NONE));
    CHECK(rk_outside_references(base, object, &after) && after == before && before >= 4);
    stop(&p);
    for (unsigned i = 0; i < 100 && after > before - 4; ++i) { CHECK(rk_outside_references(base, object, &after)); usleep(5000); }
    CHECK(after == before - 4);
    mach_vm_deallocate(mach_task_self(), extra, 32768);
    close(p.fd);
    munmap(base, 1 << 20);
}

/* Revocation of ordinary memory while the hostile client and its fork both
 * keep writing. Nothing they do reaches the owner or the next client. */
static void replace(const char *self, const char *how, bool shm)
{
    char *base = backing(shm);
    volatile uint64_t *cell = (void *)(base + 4 * BYTES);
    cell[8] = 0x1122334455667788ull;
    cell[BYTES / 8 - 1] = 0x99aabbccddeeff00ull;
    RKRange r;
    CHECK(!rk_range_open(&r, (void *)cell, BYTES));
    Peer p = start(self, how);
    CHECK(!rk_range_lend(&r, p.port, &p.token, NONCE, true) && hear(p.fd) == 'r');
    const unsigned busy = !strcmp(how, "fork") ? 0 : 1;
    uint64_t a = cell[busy];
    usleep(30000);
    CHECK(cell[busy] != a);
    CHECK(!rk_range_replace(&r) && r.state == RK_RANGE_READY && !r.outstanding && r.retired == 1);
    for (unsigned i = 0; i < BYTES / 8; ++i) CHECK(!cell[i]);
    usleep(30000);
    CHECK(!cell[busy] && !kill(p.pid, 0)); /* still alive, writing elsewhere */
    for (unsigned i = 0; i < BYTES; ++i) CHECK(base[3 * BYTES + i] == 0x5a && base[5 * BYTES + i] == 0x5a);
    /* The next client gets the new object from a clean baseline. */
    cell[8] = 0x1122334455667788ull;
    cell[BYTES / 8 - 1] = 0x99aabbccddeeff00ull;
    Peer q = start(self, "readonly");
    CHECK(!rk_range_lend(&r, q.port, &q.token, NONCE, false) && hear(q.fd) == 'r');
    CHECK(rk_range_bounded(&r) && !cell[busy]);
    stop(&q);
    rk_range_retire(&r);
    CHECK(rk_range_settled(&r, 1000) && !cell[busy]); /* settled although the first alias lives */
    killpg(p.pid, SIGKILL);
    stop(&p);
    close(p.fd); close(q.fd);
    munmap(base, 1 << 20);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "child")) return child(argv[2]);
    RKRange r;
    char *base = backing(false);
    CHECK(rk_range_open(&r, base + 4096, BYTES) == EINVAL && rk_range_open(&r, base, 4096) == EINVAL);
    CHECK(rk_range_open(&r, NULL, BYTES) == EINVAL);
    munmap(base, 1 << 20);
    CHECK(rk_range_open(&r, base, BYTES)); /* unmapped owner range */
    const char *cases[] = {"busy", "readonly", "coop", "inflight", "fork", "badnonce"};
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) scenario(argv[0], cases[i], s);
    for (unsigned s = 0; s < 2; ++s) {
        replace(argv[0], "busy", s);
        replace(argv[0], "fork", s);
    }
    pair(argv[0]);
    scattered(argv[0]);
    printf("RANGE_GRANT cases=%zu objects=2 hostile_fork_detected=1 peer_survives=1 live_client_revoked=4\n", sizeof(cases) / sizeof(*cases));
    return 0;
}
