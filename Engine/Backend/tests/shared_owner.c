/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One headless LKL, optional CPU ICDs in separate execs. Test sequencing
 * (cold starts, abandonment and re-entry) stays outside the kernel API. */
#include "Owner.h"
#include "lab_lkl.h"
#include "lab_dma.h"
#include "Admission.h"
#ifdef READY_LOCAL_WINE_ARM
#include "ready_host_format.h"
#endif
#include <sys/wait.h>

typedef struct {
    RKWorker worker;
    pid_t pid;
    pthread_t thread;
    bool started;
} Member;
#ifdef READY_LOCAL_WINE_ARM
static int admit_arm(RKServer *s, RKAdmission *client, unsigned role, unsigned flags)
{
    const char *base = getenv("READY_LAB_ARM_HOME");
    const char *wine = getenv("READY_LAB_ARM_WINE");
    const char *driver = getenv("READY_LAB_ARM_DRIVER");
    const char *fixture = getenv("READY_LAB_ARM_TEST");
    if (!base || !wine || !driver || !fixture || role > RK_REPLACEMENT) return 1;
    char home[PATH_MAX], tmp[PATH_MAX], prefix[PATH_MAX], directory[PATH_MAX], parent[64], module[PATH_MAX];
    if (ready_host_snprintf(home, sizeof(home), "HOME=%s/%u", base, role) >= PATH_MAX ||
        ready_host_snprintf(tmp, sizeof(tmp), "TMPDIR=%s/%u/", base, role) >= PATH_MAX ||
        ready_host_snprintf(prefix, sizeof(prefix), "WINEPREFIX=%s/%u/prefix", base, role) >= PATH_MAX ||
        ready_host_snprintf(directory, sizeof(directory), "READY_WINE_DIR=%s", wine) >= PATH_MAX ||
        ready_host_snprintf(module, sizeof(module), "READY_LAB_CPU_DRIVER=%s", driver) >= PATH_MAX ||
        ready_host_snprintf(parent, sizeof(parent), "READY_LAB_PARENT=%d", getpid()) >= (int)sizeof(parent))
        return 2;
    char *env[] = {"PATH=/usr/bin:/bin", home, tmp, prefix, directory, parent, module,
        "READY_WINE_GPU=0", "READY_WINE_SCREEN=off", "WINEARCH=win64", "WINEDEBUG=-all,err+vulkan",
        "WINEDLLOVERRIDES=winemenubuilder.exe,mscoree,mshtml,winemac.drv=d", NULL};
    char *args[] = {s->program, "--wine", (char *)fixture, role == RK_READER ? "1" : "0",
                    role == RK_READER ? "240" : "120", "1", NULL};
    RKServer arm = *s;
    arm.args = args;
    arm.env = env;
    return rk_admit(&arm, client, role, flags);
}
#endif

static int enroll(RKServer *s, Member *m, RKLink *link, unsigned role, unsigned flags)
{
    RKAdmission joined = {0};
#ifdef READY_LOCAL_WINE_ARM
    int status = admit_arm(s, &joined, role, flags);
#else
    int status = rk_admit(s, &joined, role, flags);
#endif
    m->pid = joined.pid;
    m->worker.join = joined.join;
    m->worker.link = link;
    m->worker.socket = joined.socket;
    m->worker.stage = joined.stage;
    if (status) return status;
    if (pthread_create(&m->thread, NULL, rk_serve, &m->worker)) return 6;
    m->started = true;
    return 0;
}

static void cleanup(Member *m)
{
    if (m->worker.socket >= 0) { close(m->worker.socket); m->worker.socket = -1; }
    if (m->worker.stage) { munmap(m->worker.stage, RK_STAGE); m->worker.stage = NULL; }
}

static int retire(Member *m, int status, unsigned index)
{
    RKWorker *w = &m->worker;
    const unsigned role = w->join.hello.role;
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    const bool lost = role == RK_PRODUCER && (w->join.flags & RK_DROP_TEST);
    if (!m->started || pthread_join(m->thread, NULL)) return 1;
    m->started = false;
    bool ok = code == (lost ? 42 : 0) && !w->status && w->complete != lost &&
              w->task.render == -1 && w->task.exporter == -1 && w->task.pid > 1 &&
              w->start && w->end > w->start && !w->between && !w->entries &&
              w->task.created + w->task.imported == w->task.releases;
    if (role == RK_PRODUCER) rk_link_exit(w->link, ok);
    printf("RK_WORKER index=%u role=%u exit=%d signal=%d closed=%d status=%d ok=%d "
           "requests=%llu rejected=%llu during_render=%llu ioctls=%u imports=%u copies=%llu "
           "created=%u retired=%u waits=%u timeouts=%u render_ns=%llu\n", index, role, code,
           WIFSIGNALED(status) ? WTERMSIG(status) : 0, w->complete, w->status, ok, w->requests,
           w->rejected, w->between, w->task.ioctls, w->task.imported, w->task.copied,
           w->task.created, w->task.releases, w->task.waits, w->task.timeouts,
           w->end > w->start ? w->end - w->start : 0);
    fflush(stdout);
    cleanup(m);
    return ok ? 0 : 1;
}

static int run(RKServer *server, unsigned count, unsigned flags)
{
    unsigned pairs = count / 2;
    size_t nlinks = pairs + (count % 2);
    size_t capacity = count + (size_t)((flags & RK_RESTART) ? pairs : 0);
    if (capacity > UINT_MAX) return 1;
    Member *members = calloc(capacity, sizeof(*members));
    RKLink *links = calloc(nlinks, sizeof(*links));
    if (!members || !links) { free(members); free(links); return 1; }
    size_t active = 0, used = 0, created_links = 0;
    int error = 0;
    while (created_links < nlinks) {
        if (rk_link_init(&links[created_links])) { error = 1; break; }
        ++created_links;
    }
    for (unsigned i = 0; !error && i < count; ++i) {
        unsigned role = i >= 2 * pairs ? RK_SOLO : i % 2;
        Member *m = &members[used++];
        error = enroll(server, m, links + i/2, role, role == RK_SOLO ? 0 : flags);
        if (m->pid > 0) ++active;
    }
    bool stopping = false;
    while (active) {
        if (error && !stopping) {
            stopping = true;
            for (size_t i = 0; i < created_links; ++i) rk_link_exit(links + i, false);
            for (size_t i = 0; i < used; ++i)
                if (members[i].worker.socket >= 0) shutdown(members[i].worker.socket, SHUT_RDWR);
        }
        int status = 0;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid < 0 && errno == EINTR) continue;
        if (pid < 0) { error = 7; break; }
        unsigned i = 0;
        while (i < used && members[i].pid != pid) ++i;
        if (i == used) continue;
        --active;
        Member *m = &members[i];
        m->pid = 0;
        if (retire(m, status, i)) { if (!error) error = 8; continue; }
        if (!error && (flags & RK_RESTART) && m->worker.join.hello.role == RK_PRODUCER) {
            if (used == capacity) { error = 9; continue; }
            Member *next = &members[used++];
            error = enroll(server, next, m->worker.link, RK_REPLACEMENT, 0);
            if (next->pid > 0) ++active;
        }
    }
    for (size_t i = 0; i < used; ++i) {
        if (members[i].started) {
            shutdown(members[i].worker.socket, SHUT_RDWR);
            (void)pthread_join(members[i].thread, NULL);
        }
        cleanup(&members[i]);
    }
    for (unsigned i = 0; !error && i < pairs; ++i) {
        RKWorker *a = &members[i * 2].worker, *b = &members[i * 2 + 1].worker;
        uint64_t left = a->start > b->start ? a->start : b->start;
        uint64_t right = a->end < b->end ? a->end : b->end;
        printf("RK_PAIR different_tasks=%d imports=%llu overlap_ns=%llu\n",
               a->task.pid != b->task.pid, b->transfers, right > left ? right - left : 0);
        if (a->task.pid == b->task.pid || b->transfers != 1) error = 10;
    }
    if (!error && used != capacity) error = 11;
    for (size_t i = 0; i < created_links; ++i) rk_link_destroy(links + i);
    free(links);
    free(members);
    printf("RK_SESSION participants=%zu expected=%zu relaunches=%zu status=%d\n",
           used, capacity, used >= count ? used - count : 0, error);
    return error;
}

int main(int argc, char **argv)
{
    /* count, bounded test mode, dedicated lab executable */
    if (argc < 4) return 64;
    char *end = NULL;
    unsigned long count = strtoul(argv[1], &end, 10);
    if (!count || count > UINT_MAX || *end) return 64;
    unsigned flags = 0;
    if (!strcmp(argv[2], "drop")) flags = RK_DROP_TEST;
    else if (!strcmp(argv[2], "restart")) flags = RK_RESTART;
    else if (strcmp(argv[2], "normal")) return 64;
    if (getenv("READY_TEST_ALIGN")) flags |= RK_ALIGN;
#ifdef READY_LOCAL_WINE_ARM
    const char *host = getenv("READY_LAB_ARM_HOST");
    static const char suffix[] = "/ReadyEngine.app/Contents/MacOS/ReadyEngine";
    if (!host || *host != '/' || strlen(host) < sizeof(suffix) ||
        strcmp(host + strlen(host) - (sizeof(suffix) - 1), suffix) ||
        strcmp(argv[3], "--darwin-arm") || argc != 4 || count != 2 || !(flags & RK_RESTART)) return 64;
    RKServer server = {.generation = token(), .listener = -1, .program = (char *)host};
#else
    if (strcmp(argv[3], "./shared-peer") && strcmp(argv[3], "./shared-vulkan") &&
        strcmp(argv[3], "./shared-linux-vk") &&
        strcmp(argv[3], "./shared-elf")) return 64;
    RKServer server = {.generation = token(), .listener = -1, .program = argv[3], .args = argv + 3};
#endif
    char directory[] = "./kernel.XXXXXXXX";
    if (!mkdtemp(directory)) return 65;
    server.address.sun_family = AF_UNIX;
    memcpy(server.address.sun_path, directory, sizeof(directory) - 1);
    memcpy(server.address.sun_path + sizeof(directory) - 1, "/owner", sizeof("/owner"));
    int rc = 66;
    server.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server.listener >= 0 && !bind(server.listener, (struct sockaddr *)&server.address,
                                     sizeof(server.address)) && !listen(server.listener, 8)) {
        rc = kernel_up();
        if (!rc) {
            (void)lkl_sys_mkdir("/dev", 0755);
            rc = (int)lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
            if (!rc) {
                rc = lab_dma_begin(count);
                if (!rc) {
                    rc = run(&server, (unsigned)count, flags);
                    lab_dma_finish();
                }
                if (lkl_sys_umount("/dev", 0)) rc = 67;
            }
            kernel_down();
            printf("RK_KERNEL starts=1 stops=1 physical=0 status=%d\n", rc);
        }
    }
    if (server.listener >= 0) close(server.listener);
    unlink(server.address.sun_path);
    rmdir(directory);
    return rc ? 68 : 0;
}
