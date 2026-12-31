/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * ReadyGPUOwner, and the lab with isolated ELF clients. The default build links
 * only the CPU simulator and the no-PCI kernel: device_owner.inc has the card.
 *   --service and --join   one owner for hours, SharedLKL/Service.h and Join.h
 *   --program              one owner for one program, the former way */
#include "Admission.h"
#include "Control.h"
#include "Join.h"
#include "Service.h"
#include "ready_host_format.h"
#include <fcntl.h>
#include <sys/wait.h>
#include <limits.h>
#include <mach/mach_vm.h>

#ifdef READY_DEVICE_PROBE
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ready_openpci.h"
#include "ready_dma_policy.h"
#include "ScanoutOwner.h"
#include <dlfcn.h>
#else
#include "lab_lkl.h"
#include "lab_dma.h"
#include "call_time.h"
#include <lkl/linux/fcntl.h>
#endif

/* On the card the first client leaves and a new process takes its place. */
#ifdef READY_DEVICE_PROBE
enum { PARTS = 3 };
#else
enum { PARTS = 2 };
#endif

#ifdef READY_LOCAL_WINE_ARM
/* The same three clients, each inside its own Wine process and prefix. */
static int admit_wine(RKServer *s, RKAdmission *client, unsigned role)
{
    const char *base = getenv("READY_LAB_ARM_HOME"), *wine = getenv("READY_LAB_ARM_WINE"),
               *fixture = getenv("READY_LAB_ARM_TEST");
    if (!base || !wine || !fixture) return 1;
    char home[PATH_MAX], tmp[PATH_MAX], prefix[PATH_MAX], directory[PATH_MAX], parent[64], module[PATH_MAX];
    if (ready_host_snprintf(home, sizeof(home), "HOME=%s/%u", base, role) >= PATH_MAX ||
        ready_host_snprintf(tmp, sizeof(tmp), "TMPDIR=%s/%u/", base, role) >= PATH_MAX ||
        ready_host_snprintf(prefix, sizeof(prefix), "WINEPREFIX=%s/%u/prefix", base, role) >= PATH_MAX ||
        ready_host_snprintf(directory, sizeof(directory), "READY_WINE_DIR=%s", wine) >= PATH_MAX ||
        ready_host_snprintf(module, sizeof(module), "READY_LAB_CPU_DRIVER=%s", s->args[2]) >= PATH_MAX ||
        ready_host_snprintf(parent, sizeof(parent), "READY_LAB_PARENT=%d", getpid()) >= (int)sizeof(parent)) return 2;
    char *env[] = {"PATH=/usr/bin:/bin", home, tmp, prefix, directory, parent, module,
        "READY_WINE_GPU=0", "READY_WINE_SCREEN=off", "WINEARCH=win64", "WINEDEBUG=-all,err+vulkan",
        "WINEDLLOVERRIDES=winemenubuilder.exe,mscoree,mshtml,winemac.drv=d", NULL};
    char *args[] = {s->program, "--wine", (char *)fixture, role ? "1" : "0", role == 1 ? "360" : "120", "1", NULL};
    RKServer wined = *s;
    wined.args = args;
    wined.env = env;
    return rk_admit(&wined, client, role, RK_DISCOVER);
}
#endif

/* One ordinary program, the Ready engine, as the only client. It brings its own
 * environment and ends when it likes. */
static char **program_args;
static struct RKScanout *program_monitor; /* the card's monitor, when the program may draw on it */
static unsigned program_rank;
static RKAdmission *_Atomic program; /* from before its start until it is reaped */
static volatile sig_atomic_t asked_to_leave;

#ifdef READY_DEVICE_PROBE
/* Ending the owner would end the claim under the program. Ask the program
 * instead: the owner leaves when it has gone and the card is empty. */
static void pass_on(int number)
{
    RKAdmission *one = program;
    asked_to_leave = 1;
    if (one && one->pid > 0) kill(one->pid, number);
}

static void keep_the_card(void)
{
    const struct sigaction action = {.sa_handler = pass_on, .sa_flags = SA_RESTART};
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
}
#endif

static void reap(RKAdmission *g, RKControl *w, RKRegisters *registers, int *code)
{
    if (g->socket >= 0) close(g->socket);
    g->socket = -1;
    int status = 0;
    pid_t finished = -1;
    if (g->pid > 0) do { finished = waitpid(g->pid, &status, 0); } while (finished < 0 && errno == EINTR);
    program = NULL;
    rk_grants_close(&g->grants);
    pthread_mutex_lock(&registers->lock);
    for (uint64_t n = 0; finished == g->pid && n < w->lent; ++n) rk_range_retire(&registers->range);
    pthread_mutex_unlock(&registers->lock);
    *code = finished == g->pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void await_end(RKWindow *window, RKControl *w)
{
    pthread_mutex_lock(&window->lock);
    while (!w->ended) pthread_cond_wait(&window->changed, &window->lock);
    pthread_mutex_unlock(&window->lock);
}

static int clients(RKServeControl serve, const char *path)
{
    const bool bench = getenv("READY_PATH_BENCH") != NULL;
    const unsigned parts = program_args ? 1 : bench ? 2 : PARTS;
    char *args[] = {"./shared-elf", bench ? "bench" : "control", (char *)path, NULL};
    int errors = -1;
    /* No parent driver, device selectors, credentials or profile in a child. */
    char *env[] = {"PATH=/usr/bin:/bin", "HOME=.", "TMPDIR=./", NULL};
    RKServer server = {.generation = token(), .listener = -1, .program = args[0], .args = args, .env = env};
#ifdef READY_LOCAL_WINE_ARM
    server.program = getenv("READY_LAB_ARM_HOST");
    if (!server.program || *server.program != '/') return 1;
#endif
    if (program_args) {
        server.program = program_args[0];
        server.args = program_args;
        server.env = NULL;
        server.whole_app = true;
    }
    /* The engine changes its directory, so its way back is absolute. */
    char local[] = "./control.XXXXXXXX", shared[] = "/private/tmp/rk.XXXXXXXX";
    char *directory = program_args ? shared : local;
    const size_t length = strlen(directory);
    if (!mkdtemp(directory)) return 1;
    server.address.sun_family = AF_UNIX;
    memcpy(server.address.sun_path, directory, length);
    memcpy(server.address.sun_path + length, "/owner", sizeof("/owner"));
    int rc = 0;
    server.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server.listener < 0 || bind(server.listener, (struct sockaddr *)&server.address,
                                   sizeof(server.address)) || listen(server.listener, 2)) rc = 2;
    RKAdmission grants[PARTS] = {0};
    for (unsigned i = 0; i < PARTS; ++i) grants[i].socket = -1;
    RKControl workers[PARTS] = {0};
    RKRegisters registers = {.lock = PTHREAD_MUTEX_INITIALIZER};
    RKWindow window = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    int codes[PARTS];
    bool reaped = false;
    pthread_t threads[PARTS];
    unsigned live = 0;
    if (bench) { /* no log writes between the requests of a timing run */
        const int none = open("/dev/null", O_WRONLY | O_CLOEXEC);
        errors = dup(STDERR_FILENO);
        dup2(none, STDERR_FILENO);
        close(none);
    }
    for (unsigned i = 0; i < parts && !rc; ++i) {
        if (i == 2) {
            await_end(&window, &workers[0]);
            reap(&grants[0], &workers[0], &registers, &codes[0]);
            reaped = true;
            pthread_mutex_lock(&window.lock);
            window.stage = 2;
            pthread_cond_broadcast(&window.changed);
            pthread_mutex_unlock(&window.lock);
            if (codes[0]) { rc = 9; break; }
        }
        RKAdmission *g = &grants[i];
        if (program_args) program = g;
        if (asked_to_leave) { rc = 11; break; }
#ifdef READY_LOCAL_WINE_ARM
        rc = admit_wine(&server, g, i);
#else
        rc = rk_admit(&server, g, i, RK_DISCOVER);
#endif
        if (rc) break;
        RKControl *w = &workers[i];
        *w = (RKControl){.size = sizeof(*w), .socket = g->socket, .stage = g->stage, .join = g->join,
                         .registers = &registers, .window = &window, .grants = g->grants, .peer = g->peer,
                         .scanout = program_monitor, .scanout_rank = program_rank};
        if (pthread_create(&threads[i], NULL, serve, w)) rc = 7;
        else ++live;
    }
    if (server.listener >= 0) close(server.listener);
    unlink(server.address.sun_path);
    rmdir(directory);
    if (rc) fprintf(stderr, "RK_ADMIT failed=%d\n", rc);
    if (rc && rc != 9) for (unsigned i = 0; i < parts; ++i)
        if (grants[i].socket >= 0) shutdown(grants[i].socket, SHUT_RDWR);
    /* First every client is gone, then the views are counted, then the workers
     * give back the memory they kept for them. */
    for (unsigned i = 0; i < live; ++i) await_end(&window, &workers[i]);
    for (unsigned i = reaped; i < parts; ++i) reap(&grants[i], &workers[i], &registers, &codes[i]);
    if (errors >= 0) {
        dup2(errors, STDERR_FILENO);
        close(errors);
    }
    if (window.object) {
        unsigned outside = UINT_MAX;
        bool clean = false;
        /* The card stays here for as long as a view is left anywhere. After a
         * crash macOS keeps a copy of the client's memory until the report is
         * written, which took 37 seconds for a game. */
        for (unsigned i = 0; !clean; ++i) {
            clean = rk_outside_references(window.alias, window.object, &outside) && outside == window.constant;
            if (clean) break;
            if (i == 100) fprintf(stderr, "RK_WINDOW_RETAINED constant=%u outside=%u\n", window.constant, outside);
            usleep(i < 100 ? 20000 : 500000);
        }
        printf("RK_WINDOW clean=%d lent=%llu constant=%u outside=%u\n", clean, window.lent, window.constant, outside);
        (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)window.alias, RK_RANGE_PAGE);
    }
    pthread_mutex_lock(&window.lock);
    window.open = true;
    pthread_cond_broadcast(&window.changed);
    pthread_mutex_unlock(&window.lock);
    for (unsigned i = 0; i < parts; ++i) {
        RKControl *w = &workers[i];
        RKAdmission *g = &grants[i];
        void *done = NULL;
        if (i < live && (pthread_join(threads[i], &done) || done != w || (w->result && !program_args))) rc = 8;
        if (g->stage) munmap(g->stage, RK_STAGE);
        if (g->pid <= 0) continue;
        const int code = codes[i];
        printf("RK_CONTROL role=%u exit=%d status=%d requests=%llu refused=%llu opened=%llu "
               "closed=%llu versions=%llu fd_updates=%llu card_queries=%llu "
               "sessions=%llu retired=%llu queries=%llu objects=%llu freed=%llu private_va=%llu lent=%llu shared_views=%llu channels=%llu binds=%llu wakeups=%llu user=%u reserve=%d\n",
               i, code, w->result, w->requests, w->denied, w->opened,
               w->closed, w->version_checks, w->fd_updates, w->card_queries,
               w->sessions, w->retired, w->queries, w->objects, w->freed, w->private_va, w->lent, w->shared_views, w->channels, w->binds, w->wakeups, w->user, w->reserve);
        if (w->opened != w->closed || w->task <= 1 || w->sessions != w->retired || w->objects != w->freed ||
            (!program_args && (code || w->denied < 5))) rc = 9;
    }
    if (!rc && parts > 1 && workers[0].task == workers[1].task) rc = 10;
    if (registers.range.state != RK_RANGE_CLOSED) {
        const bool settled = rk_range_settled(&registers.range, 3000);
        printf("RK_REGISTERS settled=%d baseline=%u references=%u granted=%llu retired=%llu outstanding=%u replace_refused=%d\n",
               settled, registers.range.baseline, rk_range_references(&registers.range),
               registers.range.granted, registers.range.retired, registers.range.outstanding,
               rk_range_replace(&registers.range) == ENOTSUP);
        /* A register view of unknown reach must not outlive the PCI claim. */
        if (!settled) {
            fprintf(stderr, "RK_REGISTERS_RETAINED\n");
            for (;;) pause();
        }
        (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)registers.alias, registers.range.bytes);
    }
    printf("RK_CONTROL_GROUP separate_tasks=%d status=%d\n", workers[0].task != workers[1].task, rc);
    return rc;
}

#ifndef READY_DEVICE_PROBE
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--join")) return rk_join_service(argc, argv);
    const bool service = argc == 3 && !strcmp(argv[1], "--service");
    if (argc != 2 && !service) return 64;
    const int listener = service ? rk_service_listen(argv[2]) : -1;
    if (service && (listener < 0 || setenv("READY_SHARED_OWNER", argv[0], 1))) return 64;
    if (kernel_up() || lab_dma_begin(2)) return 65;
    (void)lkl_sys_mkdir("/dev", 0755);
    int rc = (int)lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    if (!rc) {
        static uint64_t spent[20000];
        int file = (int)lkl_sys_open("/dev/null", LKL_O_RDWR, 0);
        for (int i = -500; i < 20000; ++i) {
            const uint64_t began = rk_now();
            if (lkl_sys_fcntl((unsigned)file, LKL_F_GETFD, 0) < 0) rc = 67;
            if (i >= 0) spent[i] = rk_now() - began;
        }
        rk_print_calls("direct", spent, 20000);
        (void)lkl_sys_close((unsigned)file);
        if (!rc && service) {
            rc = rk_service_run(&(RKServiceOptions){.listener = listener, .path = argv[2], .serve = ready_lkl_control_v1});
            char left[4096]; /* every session has removed its directory */
            const int root = (int)lkl_sys_open("/", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
            const long bytes = lkl_sys_getdents64((unsigned)root, (void *)left, sizeof(left));
            for (long at = 0; at < bytes; at += *(uint16_t *)(left + at + 16)) if (!strncmp(left + at + 19, "rk-", 3)) rc = 68;
            (void)lkl_sys_close((unsigned)root);
            rk_service_say("RK_SERVICE_OFFLINE status=%d", rc);
        } else if (!rc) rc = clients(ready_lkl_control_v1, argv[1]);
        if (lkl_sys_umount("/dev", 0)) rc = 66;
    }
    lab_dma_finish();
    kernel_down();
    return rc;
}
#else
#include "device_owner.inc"
#endif
