/* SPDX-License-Identifier: GPL-3.0-only */
/* Linux x86-64 guest, static. Takes the place of Wine in a disposable copy of the app and
 * checks what Linux keeps over execve, which Ready's engine carries from one host program
 * to the next. Prints HANDOFF lines; no Windows code, no graphics, no network. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *self = "/proc/self/exe";
static char program[4096];
static int bad;
#define CHECK(x) do { if (!(x)) { bad = 1; dprintf(2, "HANDOFF   line %d: %s (errno %d)\n", __LINE__, #x, errno); } } while (0)

static int number(const char *s) { return atoi(s); }
static void become(char **args) { execv(program, args); _exit(99); }

/* ---- in the new image ---- */
static volatile sig_atomic_t seen;
static void note(int n) { seen = n; }
static void *after_thread(void *p) { become(p); return 0; }

static int child(int argc, char **argv)
{
    const char *test = argv[2];
    char text[256] = "";
    if (!strcmp(test, "identity")) {
        CHECK(getpid() == number(argv[3]) && getppid() == number(argv[4]));
        CHECK(getsid(0) == getpid() && getpgrp() == getpid());
    } else if (!strcmp(test, "files")) {
        struct stat s;
        CHECK(fcntl(51, F_GETFD) < 0 && errno == EBADF);
        CHECK(read(50, text, 5) == 5 && !strcmp(text, "hello"));
        CHECK(lseek(52, 0, SEEK_CUR) == 1234);
        CHECK(read(52, text, 4) == 4 && !memcmp(text, "here", 4));
        CHECK(!fstat(52, &s) && s.st_nlink == 0);
        CHECK(fcntl(53, F_GETFL) & O_APPEND);
        CHECK(lseek(52, 0, SEEK_CUR) == 1238);
        CHECK(write(53, "!", 1) == 1);
    } else if (!strcmp(test, "sockets")) {
        struct sockaddr_un a; socklen_t n = sizeof(a);
        struct timeval limit = {0}; socklen_t l = sizeof(limit); int on = 0; socklen_t o = sizeof(on);
        CHECK(!(fcntl(50, F_GETFL) & O_NONBLOCK) && !(fcntl(51, F_GETFL) & O_NONBLOCK) && fcntl(52, F_GETFL) & O_NONBLOCK);
        CHECK(!getsockopt(52, SOL_SOCKET, SO_RCVTIMEO, &limit, &l) && limit.tv_sec == 3);
        CHECK(!getsockopt(51, SOL_SOCKET, SO_ACCEPTCONN, &on, &o) && on == 1);
        CHECK(!getsockname(51, (struct sockaddr *)&a, &n) && strstr(a.sun_path, "/tmp/handoff."));
        n = sizeof(a);
        CHECK(recv(50, text, 9, 0) == 3 && !memcmp(text, "one", 3)); /* datagrams keep their ends */
        CHECK(recv(50, text, 9, 0) == 3 && !memcmp(text, "two", 3));
        CHECK(send(50, "back", 4, 0) == 4);
        int c = accept(51, (struct sockaddr *)&a, &n);
        CHECK(c >= 0 && read(c, text, 2) == 2 && !memcmp(text, "up", 2));
        union { struct cmsghdr h; char b[CMSG_SPACE(4)]; } m;
        struct iovec v = {text, 1};
        struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = &m, .msg_controllen = sizeof(m)};
        CHECK(recvmsg(c, &h, 0) == 1 && CMSG_FIRSTHDR(&h));
        int got = CMSG_FIRSTHDR(&h) ? *(int *)CMSG_DATA(CMSG_FIRSTHDR(&h)) : -1;
        CHECK(write(got, "through", 7) == 7);
    } else if (!strcmp(test, "memory")) {
        uint64_t value = 0;
        CHECK(read(50, &value, 8) == 8 && value == 7);
        volatile int *shared = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, 51, 0);
        CHECK(shared != MAP_FAILED && shared[0] == 42);
        if (shared != MAP_FAILED) shared[1] = 43;
        value = 9;
        CHECK(write(52, &value, 8) == 8);
    } else if (!strcmp(test, "signals")) {
        sigset_t s;
        struct sigaction a;
        sigprocmask(SIG_SETMASK, 0, &s);
        CHECK(sigismember(&s, SIGUSR2) == 1 && sigismember(&s, SIGTERM) == 0);
        CHECK(!sigaction(SIGHUP, 0, &a) && a.sa_handler == SIG_IGN);
        CHECK(!sigaction(SIGUSR1, 0, &a) && a.sa_handler == SIG_DFL);
        sigpending(&s);
        CHECK(sigismember(&s, SIGUSR2) == 1);
        signal(SIGUSR2, note);
        sigemptyset(&s); sigaddset(&s, SIGUSR2);
        sigprocmask(SIG_UNBLOCK, &s, 0);
        CHECK(seen == SIGUSR2);
        seen = 0;
        signal(SIGALRM, note);
        for (int i = 0; i < 300 && !seen; ++i) usleep(10000);
        CHECK(seen == SIGALRM); /* set before execve */
    } else if (!strcmp(test, "surroundings")) {
        struct rlimit r;
        CHECK(getcwd(text, sizeof(text)) && !strcmp(text, argv[3]));
        CHECK(umask(0) == 027);
        CHECK(argc == 2004 && !strcmp(argv[4], "") && !strcmp(argv[5], "due parole") && !strcmp(argv[2003], "\xc3\xa8"));
        CHECK(getenv("V1999") && !strcmp(getenv("V1999"), "x=y") && getenv("EMPTY") && !*getenv("EMPTY"));
        CHECK(!getenv("LKD_REEXEC_FD") && !getenv("READY_LINUX_TITLE_PAGE") && !getenv("LKD_FAMILY_OWNER"));
        CHECK(!getrlimit(RLIMIT_NOFILE, &r) && r.rlim_cur == 700);
    } else if (!strcmp(test, "lock")) {
        struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
        CHECK(!fcntl(50, F_SETLK, &l)); /* still this process's */
        CHECK(write(51, "r", 1) == 1);
        CHECK(read(52, text, 1) == 1);
    } else if (!strcmp(test, "thread")) {
        CHECK(getpid() == number(argv[3]) && gettid() == getpid());
    } else if (!strcmp(test, "chain")) {
        const int left = number(argv[3]);
        CHECK(getpid() == number(argv[4]) && read(50, text, 1) == 1 && *text == 'a' + left % 26);
        if (left && !bad) {
            char next[16];
            snprintf(next, sizeof(next), "%d", left - 1);
            become((char *[]){program, "--child", "chain", next, argv[4], 0});
        }
    } else if (!strcmp(test, "exit")) _exit(number(argv[3]));
    else if (!strcmp(test, "die")) { kill(getpid(), number(argv[3])); pause(); }
    else if (!strcmp(test, "count")) CHECK(write(50, "x", 1) == 1);
    else return 98;
    return bad ? 1 : 0;
}

/* ---- before it ---- */
static int passed, failed;
static int ended(pid_t p) { int s = -1; while (waitpid(p, &s, 0) < 0 && errno == EINTR) {} return s; }
static void tell(const char *name, int ok)
{
    ok = ok && !bad;
    bad = 0;
    ++*(ok ? &passed : &failed);
    dprintf(2, "HANDOFF %s %s\n", ok ? "ok" : "FAILED", name);
}
static void put(int from, int to) { if (from != to) { dup2(from, to); close(from); } }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv)
{
    const char *base = strrchr(argv[0], '/');
    if (!strcmp(base ? base + 1 : argv[0], "wineserver")) return 0;
    ssize_t n = readlink(self, program, sizeof(program) - 1);
    if (n <= 0) return 97;
    if (argc > 2 && !strcmp(argv[1], "--child")) return child(argc, argv);
    if (argc < 2 || !strstr(argv[1], ".exe") || strstr(argv[1], "filter") || strstr(argv[1], "ready-")) return 0;
    if (!strcmp(argv[1], "reg")) return 0;
    char a[32], b[32], folder[] = "/tmp/handoff.XXXXXX", name[64];
    int p[2], q[2], r[2];
    if (!mkdtemp(folder)) return 96;
    signal(SIGPIPE, SIG_IGN);
    dprintf(2, "HANDOFF start\n");

    pid_t c = fork();
    if (!c) {
        setsid();
        snprintf(a, sizeof(a), "%d", getpid()); snprintf(b, sizeof(b), "%d", getppid());
        become((char *[]){program, "--child", "identity", a, b, 0});
    }
    tell("identity", ended(c) == 0);

    snprintf(name, sizeof(name), "%s/f", folder);
    if (pipe(p)) return 95;
    c = fork();
    if (!c) {
        int f = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600), g = open(name, O_WRONLY | O_APPEND);
        pwrite(f, "here", 4, 1234);
        lseek(f, 1234, SEEK_SET);
        unlink(name);
        write(p[1], "hello", 5);
        put(p[0], 50); put(dup(p[1]), 51); put(f, 52); put(g, 53);
        fcntl(51, F_SETFD, FD_CLOEXEC);
        become((char *[]){program, "--child", "files", 0});
    }
    close(p[0]); close(p[1]);
    tell("files", ended(c) == 0);

    struct sockaddr_un at = {.sun_family = AF_UNIX};
    snprintf(at.sun_path, sizeof(at.sun_path), "%s/s", folder);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, p);
    int door = socket(AF_UNIX, SOCK_STREAM, 0);
    bind(door, (struct sockaddr *)&at, sizeof(at));
    listen(door, 1);
    send(p[0], "one", 3, 0); send(p[0], "two", 3, 0);
    c = fork();
    if (!c) {
        int u[2]; struct timeval limit = {3, 0};
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, u); setsockopt(u[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        close(p[0]); put(p[1], 50); put(door, 51); put(u[0], 52); become((char *[]){program, "--child", "sockets", 0}); }
    close(p[1]); close(door);
    char text[32] = "";
    CHECK(recv(p[0], text, 4, 0) == 4 && !memcmp(text, "back", 4));
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(!connect(s, (struct sockaddr *)&at, sizeof(at)) && write(s, "up", 2) == 2);
    pipe(q);
    { union { struct cmsghdr h; char b[CMSG_SPACE(4)]; } m = {.h = {CMSG_LEN(4), 0, SOL_SOCKET, SCM_RIGHTS}};
      struct iovec v = {"f", 1};
      struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = &m, .msg_controllen = sizeof(m)};
      memcpy(CMSG_DATA(&m.h), &q[1], 4);
      CHECK(sendmsg(s, &h, 0) == 1); }
    close(q[1]);
    CHECK(read(q[0], text, 7) == 7 && !memcmp(text, "through", 7));
    const int sockets = ended(c);
    CHECK(read(q[0], text, 1) == 0); /* nobody else kept the other end */
    close(q[0]); close(p[0]); close(s);
    tell("sockets", sockets == 0);

    int shared = memfd_create("shared", 0), e = eventfd(7, 0), back = eventfd(0, 0);
    ftruncate(shared, 4096);
    int *map = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    map[0] = 42;
    c = fork();
    if (!c) { put(e, 50); put(shared, 51); put(back, 52); become((char *[]){program, "--child", "memory", 0}); }
    const int memory = ended(c);
    uint64_t value = 0;
    CHECK(map[1] == 43 && read(back, &value, 8) == 8 && value == 9);
    close(e); close(shared); close(back);
    tell("memory", memory == 0);

    c = fork();
    if (!c) {
        sigset_t m;
        signal(SIGHUP, SIG_IGN); signal(SIGUSR1, note);
        sigemptyset(&m); sigaddset(&m, SIGUSR2); sigprocmask(SIG_BLOCK, &m, 0);
        kill(getpid(), SIGUSR2);
        signal(SIGALRM, SIG_DFL);
        alarm(2);
        become((char *[]){program, "--child", "signals", 0});
    }
    tell("signals", ended(c) == 0);

    c = fork();
    if (!c) {
        static char *args[2005], names[2000][16];
        struct rlimit l;
        chdir(folder); umask(027);
        getrlimit(RLIMIT_NOFILE, &l); l.rlim_cur = 700; setrlimit(RLIMIT_NOFILE, &l);
        for (int i = 0; i < 2000; ++i) { snprintf(names[i], 16, "V%d", i); setenv(names[i], "x=y", 1); }
        setenv("EMPTY", "", 1);
        args[0] = program; args[1] = "--child"; args[2] = "surroundings"; args[3] = folder; args[4] = ""; args[5] = "due parole";
        for (int i = 6; i < 2003; ++i) args[i] = "argument";
        args[2003] = "\xc3\xa8";
        become(args);
    }
    tell("surroundings", ended(c) == 0);

    snprintf(name, sizeof(name), "%s/l", folder);
    pipe(p); pipe(q);
    c = fork();
    if (!c) {
        int f = open(name, O_RDWR | O_CREAT, 0600);
        struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
        close(p[0]); close(q[1]);
        put(f, 50); fcntl(50, F_SETLK, &l); put(p[1], 51); put(q[0], 52);
        become((char *[]){program, "--child", "lock", 0});
    }
    close(p[1]); close(q[0]);
    CHECK(read(p[0], text, 1) == 1);
    { int f = open(name, O_RDWR); struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
      CHECK(fcntl(f, F_SETLK, &l) < 0); write(q[1], "g", 1); close(f); }
    tell("lock", ended(c) == 0);
    close(p[0]); close(q[1]);

    c = fork();
    if (!c) {
        pthread_t t;
        snprintf(a, sizeof(a), "%d", getpid());
        char *args[] = {program, "--child", "thread", a, 0};
        pthread_create(&t, 0, after_thread, args);
        for (;;) pause();
    }
    tell("thread", ended(c) == 0);

    pipe(p);
    c = fork();
    if (!c) {
        for (int i = 20; i >= 0; --i) { char x = 'a' + i % 26; write(p[1], &x, 1); }
        put(p[0], 50); close(p[1]);
        snprintf(a, sizeof(a), "%d", getpid());
        become((char *[]){program, "--child", "chain", "20", a, 0});
    }
    close(p[0]); close(p[1]);
    tell("chain of 21", ended(c) == 0);

    c = fork(); if (!c) become((char *[]){program, "--child", "exit", "37", 0});
    int x = ended(c); CHECK(WIFEXITED(x) && WEXITSTATUS(x) == 37);
    c = fork(); if (!c) become((char *[]){program, "--child", "die", "11", 0});
    x = ended(c); CHECK(WIFSIGNALED(x) && WTERMSIG(x) == 11);
    c = fork(); if (!c) become((char *[]){program, "--child", "die", "15", 0});
    x = ended(c); CHECK(WIFSIGNALED(x) && WTERMSIG(x) == 15);
    tell("ends", 1);

    c = fork();
    if (!c) {
        execl("/nowhere", "nowhere", (char *)0);
        _exit(errno == ENOENT && getpid() > 1 && !access("/tmp", F_OK) ? 5 : 6);
    }
    x = ended(c); CHECK(WEXITSTATUS(x) == 5);
    tell("failed exec", 1);

    extern char **environ;
    pid_t made = 0;
    CHECK(!posix_spawn(&made, program, 0, 0, (char *[]){program, "--child", "exit", "12", 0}, environ));
    x = ended(made); CHECK(WIFEXITED(x) && WEXITSTATUS(x) == 12);
    c = vfork(); if (!c) become((char *[]){program, "--child", "exit", "13", 0});
    x = ended(c); CHECK(WIFEXITED(x) && WEXITSTATUS(x) == 13);
    tell("spawn and vfork", 1);

    pipe(r);
    c = fork(); /* an orphan, as Wine makes its server and its programs */
    if (!c) { if (!fork()) { setsid(); put(r[1], 50); close(r[0]); usleep(100000); become((char *[]){program, "--child", "count", 0}); } _exit(0); }
    close(r[1]); ended(c);
    CHECK(read(r[0], text, 1) == 1 && read(r[0], text, 1) == 0);
    close(r[0]);
    tell("orphan", 1);

    const double t = now();
    int good = 0;
    for (int round = 0; round < 5; ++round) {
        pid_t many[32];
        for (int i = 0; i < 32; ++i) if (!(many[i] = fork())) { snprintf(a, sizeof(a), "%d", i + 1); become((char *[]){program, "--child", "exit", a, 0}); }
        for (int i = 0; i < 32; ++i) { x = ended(many[i]); good += WIFEXITED(x) && WEXITSTATUS(x) == i + 1; }
    }
    dprintf(2, "HANDOFF together=%d of 160 ms_each=%.1f\n", good, (now() - t) * 1000 / 160);
    tell("32 at a time", good == 160);
    const double u = now();
    for (int i = 0; i < 20; ++i) { c = fork(); if (!c) become((char *[]){program, "--child", "exit", "0", 0}); ended(c); }
    dprintf(2, "HANDOFF alone_ms=%.1f\n", (now() - u) * 1000 / 20);
    dprintf(2, "HANDOFF passed=%d failed=%d\n", passed, failed);
    return failed != 0;
}
