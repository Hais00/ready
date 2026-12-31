// SPDX-License-Identifier: GPL-3.0-only
// Stands in for ReadyEngine, ReadySessionHost and the game, chosen by the name it is run as.
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
static volatile sig_atomic_t child, stopped;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int64_t number(const char *name, int64_t fallback) {
    const char *value = getenv(name);
    return value ? atoll(value) : fallback;
}
static void pause_ns(uint64_t ns) {
    struct timespec t = {ns / 1000000000u, ns % 1000000000u};
    nanosleep(&t, NULL);
}
static int launch(const char *variable) {
    char *path = getenv(variable), *args[] = {path, NULL};
    pid_t pid;
    return path && !posix_spawn(&pid, path, NULL, NULL, args, environ) ? pid : 0;
}
static void put(FILE *f, uint64_t kind, uint64_t start, uint64_t end, uint64_t bytes, uint64_t decode) {
    uint64_t row[8] = {kind, start, end, 0, bytes, decode, 3, 0};
    fwrite(row, sizeof row, 1, f);
}
// SIM_DELAY_MS: first valid row. SIM_RATE: rows per second. SIM_VALID_MS: how long they go on.
static int engine(void) {
    if (!(child = launch("SIM_HOST")))
        return 1;
    char name[1024];
    snprintf(name, sizeof name, "%s/host-%d.rnp", getenv("SIM_TRACES"), getpid());
    FILE *f = fopen(name, "wbx");
    if (!f)
        return 1;
    uint64_t begin = now(), first = begin + number("SIM_DELAY_MS", 200) * 1000000u;
    uint64_t period = 1000000000u / number("SIM_RATE", 60), due = first;
    int64_t valid = number("SIM_VALID_MS", -1);
    int ignored = 0, split = 0, status;
    while (!waitpid(child, &status, WNOHANG) && now() - begin < 150000000000u) {
        uint64_t t = now();
        // Ahead of the first valid row: a timer that accepted one of these would stop early.
        if (!ignored && t + 100000000u >= first) {
            put(f, 2, t, t + 100, 8192, t + 20);
            put(f, 1, t, t + 100, 7, t + 20);
            put(f, 1, t, t - 1, 8192, t);
            put(f, 1, t, t + 100, 8192, t - 1);
            put(f, 1, t, t + 100, 8192, t + 101);
            put(f, 1, 0, t, 8192, t);
            fflush(f);
            ignored = 1;
        }
        while ((t = now()) >= due && (valid < 0 || due < first + valid * 1000000u)) {
            if (!split) { // The first valid row arrives in two pieces.
                uint64_t row[8] = {1, t, t + 100, 0, 8192, t + 20, 3, 0};
                fwrite(row, 32, 1, f);
                fflush(f);
                pause_ns(20000000);
                fwrite(row + 4, 32, 1, f);
                split = 1;
            } else
                put(f, 1, t, t + 100, 8192, t + 20);
            fflush(f);
            due += period;
        }
        t = now();
        pause_ns(due > t && due - t < 5000000 ? due - t : 5000000);
    }
    fclose(f);
    return 0;
}
static void forward(int signal) {
    stopped = 1;
    if (child)
        kill(child, signal);
}
// SIM_HOST_LINGER_MS: how long the host outlives a game that closed by itself.
static int host(void) {
    signal(SIGTERM, forward);
    if (!(child = launch("SIM_GAME")))
        return 1;
    int status;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    child = 0;
    if (!stopped)
        pause_ns(number("SIM_HOST_LINGER_MS", 0) * 1000000u);
    return 0;
}
static void quit(int signal) {
    (void)signal;
    _exit(0);
}
int main(int argc, char **argv) {
    (void)argc;
    const char *slash = strrchr(argv[0], '/'), *name = slash ? slash + 1 : argv[0];
    if (!strcmp(name, "ReadyEngine"))
        return engine();
    if (!strcmp(name, "ReadySessionHost"))
        return host();
    if (!strcmp(name, "Cyberpunk2077")) {
        signal(SIGTERM, quit);
        pause_ns(number("SIM_LIFE_MS", 120000) * 1000000u);
        return 0;
    }
    return 64;
}
