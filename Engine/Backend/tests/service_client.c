/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A program of the service test. It speaks the typed requests without an ICD and
 * checks at every step that nobody else writes to the video memory it was lent. */
#include "Peer.h"
#include "NVGraph.h"
#include "RangeGrant.h"
#include "Registers.h"
#include "service_sim.h"
#include <lkl/linux/fcntl.h>
#include <mach/mach_vm.h>
#include <signal.h>

#define NEED(x) do { if (!(x)) { fprintf(stderr, "CLIENT %s:%d %s\n", mode, __LINE__, #x); _exit(9); } } while (0)
static const char *mode;
static RKClient c;
static uint64_t control;
static uint32_t root, device = 1, subdevice = 2, names = 16;
static volatile sig_atomic_t stop;
static volatile uint64_t *registers;
typedef struct { uint32_t object, name; uint64_t file, bytes, seed; volatile uint64_t *at; } Window;

static void on_term(int number) { stop = number; }

static uint64_t call(unsigned op, uint64_t id, uint64_t offset, uint64_t length)
{
    uint64_t out = 0;
    const int rc = rk_call(&c, op, id, offset, length, &out);
    if (rc) fprintf(stderr, "CLIENT %s op=%u rc=%d\n", mode, op, rc);
    NEED(!rc);
    return out;
}

static void child(uint32_t parent, uint32_t alias, uint32_t kind, uint32_t bytes)
{
    RKCreate create = {.kind = kind, .alias = alias, .bytes = bytes, .declared = bytes};
    memcpy(c.stage, &create, sizeof(create));
    NEED((uint32_t)call(RK_NV_ALLOC_CHILD, control, (uint64_t)root << 32 | parent, sizeof(NVOS64_PARAMETERS)) == alias);
}

/* Asks for a view. `*status` is RM's. */
static void *lend(uint64_t file, uint32_t parent, uint32_t object, uint64_t bytes, uint32_t *name, uint32_t *status)
{
    RKMap map = {.file = file, .object = object};
    mach_port_t reply;
    void *view = NULL;
    arc4random_buf(&map.nonce, sizeof(map.nonce));
    NEED(!rk_view_request(c.grants, map.nonce, &reply));
    memcpy(c.stage, &map, sizeof(map));
    const uint64_t out = call(RK_NV_LEND_REGISTERS, control, (uint64_t)root << 32 | parent, bytes);
    *status = (uint32_t)(out >> 32);
    *name = (uint32_t)out;
    if (!*status) NEED(!rk_view_receive(&reply, map.nonce, bytes, true, &view));
    else (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    return view;
}

static void begin(void)
{
    NEED(!rk_join(&c));
    control = call(RK_FS_OPEN, CONTROL, LKL_O_RDWR, 0);
    (void)call(RK_NV_CARDS, control, 0, sizeof(nv_ioctl_card_info_t));
    root = (uint32_t)call(RK_NV_NEW_SESSION, control, NV01_ROOT_CLIENT, sizeof(NVOS64_PARAMETERS));
    const uint32_t gpu = SIM_GPU;
    memcpy(c.stage, &gpu, sizeof(gpu));
    (void)call(RK_NV_QUERY, control, root, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2);
    child(root, device, NV01_DEVICE_0, sizeof(NV0080_ALLOC_PARAMETERS));
    child(device, subdevice, NV20_SUBDEVICE_0, sizeof(NV2080_ALLOC_PARAMETERS));
    child(subdevice, 3, VOLTA_USERMODE_A, 0);
    uint32_t name, status;
    const uint64_t file = call(RK_FS_OPEN, GPU, LKL_O_RDWR, 0);
    registers = lend(file, subdevice, 3, 65536, &name, &status);
    NEED(registers && *registers == SIM_REGISTER);
}

static uint32_t allocate(uint64_t bytes, bool on_card)
{
    RKReserve p = {.size = bytes, .handle = ++names, .flags = NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED,
                   .attr = (on_card ? NVOS32_ATTR_LOCATION_VIDMEM : NVOS32_ATTR_LOCATION_PCI) << 25};
    memcpy(c.stage, &p, sizeof(p));
    const uint64_t out = call(RK_NV_HEAP_ALLOC, control, (uint64_t)root << 32 | device, 0);
    return out >> 32 ? 0 : (uint32_t)out;
}

static void drop(uint32_t object)
{
    NEED(!call(RK_NV_FREE_CHILD, control, (uint64_t)root << 32 | object, 0));
}

static void paint(Window *w)
{
    arc4random_buf(&w->seed, sizeof(w->seed));
    for (uint64_t i = 0; i < w->bytes / 8; i += 8) w->at[i] = w->seed + i;
}

static void check(const Window *w)
{
    for (uint64_t i = 0; i < w->bytes / 8; i += 8)
        if (w->at[i] != w->seed + i) {
            fprintf(stderr, "CLIENT_MISMATCH mode=%s word=%llu found=%#llx\n", mode, i, w->at[i]);
            _exit(3);
        }
}

static bool map(Window *w)
{
    uint32_t status;
    w->at = lend(w->file, device, w->object, w->bytes, &w->name, &status);
    return w->at != NULL;
}

static bool make(Window *w, uint64_t bytes)
{
    *w = (Window){.bytes = bytes, .object = allocate(bytes, true)};
    if (!w->object) return false;
    w->file = call(RK_FS_OPEN, GPU, LKL_O_RDWR, 0);
    if (!map(w)) {
        (void)call(RK_FS_CLOSE, w->file, 0, 0);
        drop(w->object);
        *w = (Window){0};
        return false;
    }
    paint(w);
    return true;
}

static void give_back(const Window *w)
{
    NEED(!call(RK_NV_RETURN_REGISTERS, control, (uint64_t)root << 32 | w->object, w->name));
}

static void end(void)
{
    NEED(!call(RK_BYE, 0, 0, 0));
    rk_leave(&c);
}

/* Buffers that come and go, in every order a driver can take. */
static unsigned work(unsigned rounds, unsigned *windows, unsigned *refused)
{
    Window slots[8] = {0};
    unsigned done = 0;
    for (; !stop && done < rounds; ++done) {
        Window *w = &slots[arc4random_uniform(8)];
        if (!w->object) {
            if (make(w, 65536 * (1 + arc4random_uniform(8)))) ++*windows;
            else ++*refused;
        } else {
            check(w);
            const unsigned how = arc4random_uniform(4);
            if (how == 0) { /* unmap and map again: the content is still there */
                NEED(!rk_view_drop((void *)(uintptr_t)w->at, w->bytes));
                give_back(w);
                if (!map(w)) { drop(w->object); (void)call(RK_FS_CLOSE, w->file, 0, 0); *w = (Window){0}; ++*refused; continue; }
                check(w);
            } else if (how == 1) { /* the memory goes first, the view later */
                drop(w->object);
                (void)call(RK_FS_CLOSE, w->file, 0, 0);
                usleep(arc4random_uniform(300));
                check(w);
                NEED(!rk_view_drop((void *)(uintptr_t)w->at, w->bytes));
                *w = (Window){0};
            } else if (how == 2) {
                NEED(!rk_view_drop((void *)(uintptr_t)w->at, w->bytes));
                give_back(w);
                drop(w->object);
                (void)call(RK_FS_CLOSE, w->file, 0, 0);
                *w = (Window){0};
            } else paint(w);
        }
        usleep(arc4random_uniform(400));
    }
    for (unsigned i = 0; i < 8; ++i) if (slots[i].object) check(&slots[i]);
    return done;
}

/* Processes that the owner never started. `main` of each runs after fork() alone. */
static pid_t make_kin(void (*body)(void))
{
    const pid_t pid = fork();
    NEED(pid >= 0);
    if (pid) return pid;
    body();
    _exit(0);
}

static int ended(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) < 0) NEED(errno == EINTR);
    return status;
}

static void kin_work(void)
{
    unsigned windows = 0, refused = 0;
    begin();
    const unsigned done = work(60, &windows, &refused);
    printf("CLIENT_KIN pid=%d rounds=%u windows=%u\n", getpid(), done, windows);
    end();
}

static void kin_again(void)
{
    RKClient twice;
    begin();
    NEED(rk_join(&twice)); /* one session for each process */
    make_kin(kin_work); /* and one for its own child, which starts with a copy of this one's */
    unsigned windows = 0, refused = 0;
    (void)work(60, &windows, &refused);
    end();
    NEED(!ended(-1));
}

static void kin_killed(void)
{
    Window w;
    begin();
    while (!make(&w, 262144)) usleep(10000);
    raise(SIGKILL);
}

static void kin_stays(void)
{
    unsigned windows = 0, refused = 0;
    if (fork()) _exit(0); /* its parent is gone, nobody here can wait for it */
    begin();
    printf("CLIENT_ORPHAN pid=%d parent=%d\n", getpid(), getppid());
    (void)work(UINT_MAX, &windows, &refused);
}

static int family(unsigned rounds)
{
    NEED(getenv("READY_SHARED_FAMILY"));
    printf("CLIENT_FAMILY pid=%d door=%s\n", getpid(), getenv("READY_SHARED_FAMILY"));
    NEED(!ended(make_kin(kin_stays)));
    for (unsigned i = 0; i < rounds; ++i) {
        const pid_t bad = make_kin(kin_killed), good[] = {make_kin(kin_work), make_kin(kin_again), make_kin(kin_work)};
        NEED(ended(bad) == SIGKILL);
        for (unsigned n = 0; n < 3; ++n) NEED(!ended(good[n]));
    }
    return 0; /* with the orphan still at work */
}

int main(int argc, char **argv)
{
    if (argc < 3) return 64;
    mode = argv[1];
    const unsigned number = (unsigned)atoi(argv[2]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, strcmp(mode, "hang") && strcmp(mode, "stall") ? on_term : SIG_IGN);
    if (!strcmp(mode, "plain")) return getenv("READY_SHARED_OWNER") && !getenv("READY_JOIN_FDS") ? (int)number : 66;
    if (!strcmp(mode, "signal")) { signal(SIGTERM, SIG_DFL); raise((int)number); return 67; }
    if (!strcmp(mode, "stall")) { printf("CLIENT_STALL pid=%d\n", getpid()); for (;;) pause(); }
    if (!strcmp(mode, "until")) { printf("CLIENT_UNTIL pid=%d\n", getpid()); while (!stop) pause(); return (int)number; }
    if (!strcmp(mode, "fds")) { /* descriptors, directory and group are those of whoever asked */
        char text[256] = {0}, where[PATH_MAX];
        const ssize_t n = read(0, text, sizeof(text) - 1);
        NEED(n > 0 && getcwd(where, sizeof(where)) && fcntl(5, F_GETFD) < 0 == (number != 5));
        for (int fd = 3; fd < 256; ++fd) if (fd != (int)number && fd != 3 && fd != 4) NEED(fcntl(fd, F_GETFD) < 0);
        NEED(write((int)number, text, (size_t)n) == n);
        printf("CLIENT_FDS cwd=%s group=%d argument=%s\n", where, getpgrp(), argv[argc - 1]);
        fprintf(stderr, "CLIENT_FDS error output\n");
        return 0;
    }
    if (!strcmp(mode, "family")) return family(number);
    if (!strcmp(mode, "stranger")) { /* this very program, at the door of a family that it does not descend from */
        setenv("READY_SHARED_FAMILY", argv[3], 1);
        return rk_join(&c) ? 0 : 1;
    }
    begin();
    if (!strcmp(mode, "work")) {
        unsigned windows = 0, refused = 0;
        const unsigned done = work(number ? number : UINT_MAX, &windows, &refused);
        printf("CLIENT_WORK rounds=%u windows=%u refused=%u\n", done, windows, refused);
        end();
        return 0;
    }
    if (!strcmp(mode, "memory")) { /* the Mac's memory, for the budget */
        NEED(allocate((uint64_t)number << 20, false));
        printf("CLIENT_MEMORY\n");
        while (!stop) pause();
        end();
        return 0;
    }
    if (!strcmp(mode, "silent")) { /* asks for a view and never says where to put it */
        Window w = {.bytes = 65536, .object = allocate(65536, true)};
        w.file = call(RK_FS_OPEN, GPU, LKL_O_RDWR, 0);
        printf("CLIENT_SILENT\n");
        while (!stop) {
            RKMap ask = {.file = w.file, .object = w.object, .nonce = 1};
            memcpy(c.stage, &ask, sizeof(ask));
            NEED(rk_call(&c, RK_NV_LEND_REGISTERS, control, (uint64_t)root << 32 | device, w.bytes, NULL) == -LKL_EACCES);
        }
        return 0;
    }
    Window w;
    while (!make(&w, 262144)) usleep(10000);
    if (!strcmp(mode, "crash")) { printf("CLIENT_READY pid=%d\n", getpid()); for (;;) { check(&w); paint(&w); } }
    if (!strcmp(mode, "hang")) { printf("CLIENT_READY pid=%d\n", getpid()); for (;;) pause(); }
    if (!strcmp(mode, "fork")) { /* undoes the library's choice: a descendant keeps the view */
        NEED(!mach_vm_inherit(mach_task_self(), (uintptr_t)w.at, w.bytes, VM_INHERIT_SHARE) &&
             !mach_vm_inherit(mach_task_self(), (uintptr_t)registers, 65536, VM_INHERIT_SHARE));
        const pid_t other = fork();
        if (!other) {
            signal(SIGTERM, SIG_DFL);
            for (int fd = 0; fd < 1024; ++fd) close(fd);
            for (;;) for (uint64_t i = 0; i < w.bytes / 8; i += 8) w.at[i] = 0xbad;
        }
        printf("CLIENT_FORK pid=%d\n", other);
        raise(SIGKILL);
    }
    if (!strcmp(mode, "keep")) { /* the memory is gone, the view is not */
        drop(w.object);
        printf("CLIENT_KEEP pid=%d\n", getpid());
        while (!stop) for (uint64_t i = 0; i < w.bytes / 8; i += 8) w.at[i] = 0xbad;
        return 0;
    }
    return 65;
}
