// SPDX-License-Identifier: GPL-3.0-only
// Bound a single lab-owned session using ReadySessionHost and PyroWave timestamps.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/qos.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
// Overridable only so that the simulation can run fast.
#ifndef WINDOW_NS
#define WINDOW_NS 30000000000ull // Short mode: measured time after the first frame.
#endif
#ifndef SAFETY_NS
#define SAFETY_NS 59500000000ull // Short mode: limit from the creation of the game.
#endif
#ifndef STALL_NS
#define STALL_NS 300000000000ull // Full mode: longest wait for the next frame.
#endif
_Static_assert(WINDOW_NS < SAFETY_NS, "the window must fit inside the safety limit");
struct process {
    int pid;
    struct proc_bsdinfo id;
    const char *path;
};
struct trace {
    int root, fd;
    off_t here;
    char name[64];
};
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int info(int p, struct proc_bsdinfo *b) {
    return proc_pidinfo(p, PROC_PIDTBSDINFO, 0, b, sizeof *b) == sizeof *b;
}
static int same(int p, const struct proc_bsdinfo *before) {
    struct proc_bsdinfo b;
    return info(p, &b) && b.pbi_start_tvsec == before->pbi_start_tvsec &&
           b.pbi_start_tvusec == before->pbi_start_tvusec && b.pbi_uid == geteuid();
}
static int match(int p, const char *path) {
    char actual[PROC_PIDPATHINFO_MAXSIZE] = {0};
    return proc_pidpath(p, actual, sizeof actual) > 0 && !strcmp(actual, path);
}
// Receive time of the next accepted packet, 0 at the current end of the trace.
// A row that is still being written is left for the next call.
static uint64_t next(struct trace *t) {
    uint64_t row[8];
    if (t->fd < 0)
        t->fd = openat(t->root, t->name, O_RDONLY | O_NOFOLLOW);
    while (t->fd >= 0 && pread(t->fd, row, sizeof row, t->here) == sizeof row) {
        t->here += sizeof row;
        if (row[0] == 1 && row[1] > 0 && row[2] >= row[1] && row[4] >= 8 && row[5] >= row[1] &&
            row[5] <= row[2])
            return row[1];
    }
    return 0;
}
// Short mode stop time: the full window, unless the safety limit comes first.
static uint64_t cut(uint64_t start, uint64_t frame) {
    uint64_t limit = start + SAFETY_NS;
    return frame && frame + WINDOW_NS < limit ? frame + WINDOW_NS : limit;
}
static void until(uint64_t deadline) {
    mach_timebase_info_data_t tb;
    assert(!mach_timebase_info(&tb) && tb.numer);
    uint64_t ticks = (uint64_t)(((__uint128_t)deadline * tb.denom + tb.numer - 1) / tb.numer);
    uint64_t pad = (uint64_t)(((__uint128_t)20000000ull * tb.denom) / tb.numer);
    if (ticks > pad)
        mach_wait_until(ticks - pad);
    while (now() < deadline) {
        __asm__ volatile("yield");
    }
}
static void seen(uint64_t frame, uint64_t start) {
    printf("first %llu delay %.6f\n", (unsigned long long)frame, (double)(frame - start) / 1e9);
}
// Signals only the host, and only while all three processes are still the ones first identified.
static int stop(const struct process *game, const struct process *host, const struct process *ready,
                uint64_t start, uint64_t frame, uint64_t *request) {
    if (!same(game->pid, &game->id) || !same(host->pid, &host->id) || !same(ready->pid, &ready->id) ||
        !match(game->pid, game->path) || !match(host->pid, host->path) || !match(ready->pid, ready->path))
        return 68;
    *request = now();
    if (kill(host->pid, SIGTERM))
        return 69;
    printf("stop clock %llu after_frame %.6f after_start %.6f\n", (unsigned long long)*request,
           frame ? (double)(*request - frame) / 1e9 : 0., (double)(*request - start) / 1e9);
    for (int i = 0; i < 600 && same(game->pid, &game->id); ++i)
        usleep(10000);
    if (same(game->pid, &game->id))
        return 70;
    printf("closed %.6f s after request\n", (double)(now() - *request) / 1e9);
    return 0;
}
static int window(const struct process *game, const struct process *host, const struct process *ready,
                  struct trace *trace, uint64_t start) {
    uint64_t frame = 0, deadline = cut(start, 0), request = 0;
    while (!frame && now() < deadline && same(game->pid, &game->id)) {
        if ((frame = next(trace)))
            seen(frame, start);
        else
            usleep(3000);
    }
    deadline = cut(start, frame);
    // Watch for an early exit, then leave the last stretch to the precise wait.
    while (now() + 40000000ull < deadline && same(game->pid, &game->id))
        usleep(10000);
    if (same(game->pid, &game->id))
        until(deadline);
    if (!same(game->pid, &game->id)) {
        uint64_t gone = now();
        if (!frame && (frame = next(trace)))
            seen(frame, start);
        puts("guest already closed");
        if (frame) {
            uint64_t covered = gone > frame ? gone - frame : 0;
            printf("covered window %.6f\n", (double)(covered < WINDOW_NS ? covered : WINDOW_NS) / 1e9);
        }
        return 2;
    }
    int failed = stop(game, host, ready, start, frame, &request);
    if (failed)
        return failed;
    if (!frame)
        return 71;
    if (frame + WINDOW_NS > start + SAFETY_NS) {
        printf("incomplete window %.6f\n", (double)(request - frame) / 1e9);
        return 72;
    }
    return 0;
}
static int full(const struct process *game, const struct process *host, const struct process *ready,
                struct trace *trace, uint64_t start) {
    uint64_t frame = 0, progress = now(), look = 0, request = 0, row, gone;
    for (;;) {
        int alive = same(game->pid, &game->id);
        gone = now();
        // Read rarely once running, so that the benchmark is left alone.
        if (!alive || gone >= look) {
            while ((row = next(trace))) {
                if (!frame)
                    seen(frame = row, start);
                progress = now();
            }
            look = now() + (frame ? 100000000ull : 3000000ull);
        }
        if (!alive)
            break;
        if (now() - progress >= STALL_NS) {
            puts("stalled");
            int failed = stop(game, host, ready, start, frame, &request);
            return failed ? failed : 73;
        }
        usleep(frame ? 10000 : 3000);
    }
    if (!frame) {
        puts("guest already closed");
        return 71;
    }
    printf("finished %.6f s after first frame\n", gone > frame ? (double)(gone - frame) / 1e9 : 0.);
    return 0;
}
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IONBF, 0);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    if (argc == 2 && !strcmp(argv[1], "--test")) {
        FILE *f = tmpfile();
        assert(f);
        uint64_t t = now(), data[16] = {2, t, t + 1, 0, 0, 0, 0, 0, 1, t, t + 2, 0, 8192, t + 1, 3, 0};
        assert(fwrite(data, sizeof data, 1, f) == 1 && !fflush(f));
        struct trace trace = {.root = -1, .fd = fileno(f)};
        assert(next(&trace) == t && !next(&trace));
        uint64_t row[8] = {1, t + 5, t + 9, 0, 8192, t + 6, 3, 0};
        assert(fwrite(row, 1, 24, f) == 24 && !fflush(f) && !next(&trace));
        assert(fwrite(row + 3, 1, 40, f) == 40 && !fflush(f) && next(&trace) == t + 5);
        fclose(f);
        assert(cut(t, 0) == t + SAFETY_NS && cut(t, t + 1) == t + 1 + WINDOW_NS);
        assert(cut(t, t + SAFETY_NS - WINDOW_NS + 1) == t + SAFETY_NS);
        printf("window %.6f safety %.6f stall %.6f\n", WINDOW_NS / 1e9, SAFETY_NS / 1e9, STALL_NS / 1e9);
        t = now();
        until(t + 20000000);
        printf("Fixture timer delta %llu ns\n", (unsigned long long)(now() - t - 20000000));
        return 0;
    }
    if (argc != 5 && !(argc == 6 && !strcmp(argv[5], "--full")))
        return 64;
    const char *target = argv[1], *app = argv[2], *traces = argv[3];
    if (!strstr(target, "/macOS/Cyberpunk2077.app/Contents/MacOS/Cyberpunk2077") ||
        !strstr(app, "/Ready.app/Contents/MacOS/ReadyEngine"))
        return 64;
    uint64_t begin = now(), start = 0;
    int game = 0, host = 0, engine = 0;
    struct proc_bsdinfo g, h, r;
    int root = open(traces, O_DIRECTORY | O_RDONLY | O_NOFOLLOW);
    if (root < 0)
        return 65;
    puts("armed");
    while (!game && now() - begin < 60000000000ull) {
        pid_t pids[8192];
        int n = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof pids) / sizeof(pid_t);
        for (int j = 0; j < n; ++j) {
            pid_t p = pids[j];
            char name[70] = {0};
            if (p <= 0 || proc_name(p, name, sizeof name) <= 0 || strcmp(name, "Cyberpunk2077") ||
                !match(p, target) || !info(p, &g) || g.pbi_uid != geteuid())
                continue;
            host = g.pbi_ppid;
            char hostpath[PROC_PIDPATHINFO_MAXSIZE] = {0};
            if (!info(host, &h) || proc_pidpath(host, hostpath, sizeof hostpath) <= 0 ||
                strcmp(hostpath, argv[4]))
                continue;
            engine = h.pbi_ppid;
            if (!match(engine, app) || !info(engine, &r) || h.pbi_uid != geteuid() || r.pbi_uid != geteuid())
                continue;
            game = p;
            uint64_t stamp = clock_gettime_nsec_np(CLOCK_REALTIME);
            uint64_t birth = g.pbi_start_tvsec * 1000000000ull + g.pbi_start_tvusec * 1000ull;
            start = now() - (stamp >= birth ? stamp - birth : 0);
            const uint64_t parentBirth = r.pbi_start_tvsec * 1000000000ull + r.pbi_start_tvusec * 1000ull;
            if (start < begin || stamp < parentBirth || stamp - parentBirth > now() - begin + 2000000ull)
                return 66;
            printf("game %d host %d ready %d start %llu\n", game, host, engine, (unsigned long long)start);
            break;
        }
        if (!game)
            usleep(30000);
    }
    if (!game)
        return 67;
    struct process owned = {game, g, target}, parent = {host, h, argv[4]}, ready = {engine, r, app};
    struct trace trace = {.root = root, .fd = -1};
    snprintf(trace.name, sizeof trace.name, "host-%d.rnp", engine);
    return (argc == 6 ? full : window)(&owned, &parent, &ready, &trace, start);
}
