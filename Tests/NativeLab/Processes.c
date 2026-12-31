// SPDX-License-Identifier: GPL-3.0-only
// Watches the processes of one session from outside: which of Ready's programs exist, and how much
// processor time the title, the renderer and the owner have used. It starts nothing and stops nothing.
//
//   processes TITLE DIRECTORY [INTERVAL_MS]     until SIGTERM or SIGINT
//
// DIRECTORY/cpu.csv        time_ns,pid,thread,user_ns,system_ns,name
//                          thread 0 is the whole process, ended threads included
// DIRECTORY/processes.csv  pid,parent,started_us,first_ns,last_ns,samples,role,path, written at the end
//
// Times are the kernel's own accounts and the clock is the profiler's. This is the independent source
// for "no renderer process", "the owner is another process" and for the processor time per frame.
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#ifndef PROC_PIDLISTTHREADIDS
#define PROC_PIDLISTTHREADIDS 28 // The kernel's flavor for unique thread identifiers. The SDK leaves it out.
#endif
enum { Many = 256, Threads = 4096, Pids = 16384 };
struct seen {
    int pid, parent, samples;
    uint64_t started, first, last;
    const char *role;
    int threads; // Also one row for each thread.
    char path[PROC_PIDPATHINFO_MAXSIZE];
};
static struct seen all[Many];
static int known, lost;
static volatile sig_atomic_t over;

static void finish(int number) { (void)number; over = 1; }
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// The second argument of a program tells the service of the card from the envoys that join it.
static const char *option(int pid, char *buffer, size_t size) {
    int name[] = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t length = size - 1;
    if (sysctl(name, 3, buffer, &length, NULL, 0) || length <= sizeof(int)) return "";
    buffer[length] = 0;
    const char *at = buffer + sizeof(int), *end = buffer + length;
    at += strlen(at);                      // The path it was started with, then padding,
    while (at < end && !*at) ++at;
    at += strlen(at) + 1;                  // argv[0], and here argv[1].
    return at < end ? at : "";
}

static const char *role(const char *path, const char *title, int pid, int *threads) {
    static char arguments[1 << 20];
    const char *slash = strrchr(path, '/'), *name = slash ? slash + 1 : path;
    *threads = 0;
    if (!strcmp(path, title)) return *threads = 1, "title";
    if (!strcmp(name, "ReadyNativeGPU")) return *threads = 1, "renderer";
    if (!strcmp(name, "ReadySessionHost")) return "session";
    const int owner = !strcmp(name, "ReadyGPUOwner");
    if (!owner && strcmp(name, "ReadyEngine")) return NULL;
    const char *given = option(pid, arguments, sizeof arguments);
    if (!strcmp(given, "--service") || !strcmp(given, "--gpu-service")) return "service";
    if (!strcmp(given, "--join")) return "envoy";
    return owner ? "owner" : "launcher";
}

static struct seen *find(int pid, uint64_t started) {
    for (int i = known; i-- > 0;)
        if (all[i].pid == pid && all[i].started == started) return &all[i];
    return NULL;
}

static uint64_t scaled(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (uint64_t)((__uint128_t)ticks * base.numer / base.denom);
}

static void cpu(FILE *out, const struct seen *p, uint64_t at) {
    struct rusage_info_v0 use;
    if (proc_pid_rusage(p->pid, RUSAGE_INFO_V0, (rusage_info_t *)&use)) return;
    fprintf(out, "%llu,%d,0,%llu,%llu,\n", at, p->pid, scaled(use.ri_user_time), scaled(use.ri_system_time));
    if (!p->threads) return;
    static uint64_t ids[Threads];
    const int bytes = proc_pidinfo(p->pid, PROC_PIDLISTTHREADIDS, 0, ids, sizeof ids);
    for (int i = 0; i < bytes / (int)sizeof *ids; ++i) {
        struct proc_threadinfo t;
        if (proc_pidinfo(p->pid, PROC_PIDTHREADID64INFO, ids[i], &t, sizeof t) != sizeof t) continue;
        for (char *c = t.pth_name; *c; ++c)
            if (*c == ',' || *c == '"' || *c == '\n' || *c == '\r') *c = ' ';
        fprintf(out, "%llu,%d,%llu,%llu,%llu,%.63s\n", at, p->pid, ids[i], t.pth_user_time, t.pth_system_time, t.pth_name);
    }
}

static void look(const char *title, FILE *out) {
    static pid_t pids[Pids];
    const int count = proc_listallpids(pids, sizeof pids);
    const uint64_t at = now();
    for (int i = 0; i < count; ++i) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        struct proc_bsdinfo info;
        if (pids[i] <= 0 || proc_pidpath(pids[i], path, sizeof path) <= 0) continue;
        const char *slash = strrchr(path, '/');
        if (strcmp(path, title) && strncmp(slash ? slash + 1 : path, "Ready", 5)) continue;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof info) != sizeof info || info.pbi_uid != geteuid()) continue;
        const uint64_t started = info.pbi_start_tvsec * 1000000ull + info.pbi_start_tvusec;
        struct seen *p = find(pids[i], started);
        // A process that has replaced its program (exec) is another entry.
        if (!p || strcmp(p->path, path)) {
            int threads;
            const char *what = role(path, title, pids[i], &threads);
            if (!what) continue;
            if (known == Many) { ++lost; continue; }
            p = &all[known++];
            *p = (struct seen){.pid = pids[i], .parent = (int)info.pbi_ppid, .started = started, .first = at, .role = what, .threads = threads};
            strlcpy(p->path, path, sizeof p->path);
        }
        p->last = at;
        ++p->samples;
        cpu(out, p, at);
    }
    fflush(out);
}

static FILE *create(int directory, const char *name) {
    const int fd = openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "w");
}

int main(int argc, char **argv) {
    const long interval = argc == 4 ? strtol(argv[3], NULL, 10) : 500;
    if (argc < 3 || argc > 4 || argv[1][0] != '/' || interval < 20 || interval > 60000) return 64;
    const int directory = open(argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    FILE *out = directory < 0 ? NULL : create(directory, "cpu.csv");
    if (!out) return 73;
    signal(SIGTERM, finish);
    signal(SIGINT, finish);
    fputs("time_ns,pid,thread,user_ns,system_ns,name\n", out);
    int rounds = 0;
    const uint64_t began = now();
    puts("watching");
    fflush(stdout);
    while (!over) {
        look(argv[1], out);
        ++rounds;
        // A signal ends the pause.
        const struct timespec pause = {interval / 1000, interval % 1000 * 1000000};
        if (!over) nanosleep(&pause, NULL);
    }
    look(argv[1], out);
    FILE *list = create(directory, "processes.csv");
    if (fclose(out) || !list) return 74;
    fputs("pid,parent,started_us,first_ns,last_ns,samples,role,path\n", list);
    for (int i = 0; i < known; ++i)
        fprintf(list, "%d,%d,%llu,%llu,%llu,%d,%s,\"%s\"\n", all[i].pid, all[i].parent, all[i].started, all[i].first,
                all[i].last, all[i].samples, all[i].role, all[i].path);
    // The last row says that the watch was whole: what is not in the list was not there to be seen.
    fprintf(list, "0,0,0,%llu,%llu,%d,%s,\"\"\n", began, now(), rounds + 1, lost ? "incomplete" : "complete");
    return fclose(list) ? 74 : 0;
}
