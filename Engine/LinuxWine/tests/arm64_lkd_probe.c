// SPDX-License-Identifier: GPL-3.0-only
// Freestanding AArch64 Linux ABI checks. No target libc or sysroot.
#include <stdint.h>

typedef unsigned long word;
static inline long call(word nr, word a, word b, word c, word d, word e, word f)
{
    register word x0 asm("x0") = a, x1 asm("x1") = b, x2 asm("x2") = c;
    register word x3 asm("x3") = d, x4 asm("x4") = e, x5 asm("x5") = f;
    register word x8 asm("x8") = nr;
    asm volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory", "cc");
    return (long)x0;
}
#define SYS(n,a,b,c) call(n, (word)(a), (word)(b), (word)(c), 0, 0, 0)
#define SAY(s) SYS(64, 1, s, sizeof(s)-1)
#define REQUIRE(test) do { if (!(test)) { SAY("failed " #test "\n"); finish(1); } } while (0)
#define CHILD(flags) SYS(220, (flags) | 17, 0, 0)
#define OPEN(path,flags) SYS(56,-100,path,flags)

__attribute__((noreturn)) static void finish(int code)
{
    SYS(94, code, 0, 0);
    __builtin_unreachable();
}

static void reap(long child)
{
    int status = -1;
    REQUIRE(child > 0);
    REQUIRE(SYS(260, child, &status, 0) == child);
    REQUIRE(status == 0);
}

static long put(const char *file, const char *data, word len)
{
    long fd = OPEN(file, 1);
    if (fd < 0) return fd;
    long n = SYS(64, fd, data, len);
    SYS(57, fd, 0, 0);
    return n;
}

static void namespaces(void)
{
    const char *uid = "/proc/self/uid_map", *gid = "/proc/self/gid_map";
    REQUIRE(CHILD(0x20000000) == -1); // no CAP_SYS_ADMIN
    REQUIRE(SYS(51, "/", 0, 0) == -1);
    long parent = SYS(172, 0, 0, 0);
    long pid = CHILD(0x70000000); // NEWUSER | NEWNET | NEWPID
    if (!pid) {
        REQUIRE(SYS(172, 0, 0, 0) == 1 && SYS(178, 0, 0, 0) == 1);
        REQUIRE(SYS(173, 0, 0, 0) == 0 && SYS(129, parent, 0, 0) == -3);
        REQUIRE(SYS(174, 0, 0, 0) == 65534 && SYS(176, 0, 0, 0) == 65534);
        REQUIRE(put(uid, "0 0 1\n", 6) < 0);
        REQUIRE(put(gid, "1000 1000 1\n", 12) < 0);
        REQUIRE(put("/proc/self/setgroups", "deny", 4) == 4);
        REQUIRE(put(uid, "1000 1000 1\n", 12) == 12);
        REQUIRE(put(gid, "1000 1000 1\n", 12) == 12);
        REQUIRE(put(uid, "1000 1000 1\n", 12) < 0);
        REQUIRE(SYS(174, 0, 0, 0) == 1000 && SYS(176, 0, 0, 0) == 1000);
        REQUIRE(SYS(159, 0, 0, 0) == -1);
        REQUIRE(SYS(198, 2, 1, 0) == -13);
        REQUIRE(SYS(51, "/proc/self/fdinfo/", 0, 0) == 0);
        REQUIRE(SYS(49, "/", 0, 0) == 0);
        REQUIRE(OPEN("/probe", 0) < 0 && OPEN("../../probe", 0) < 0);
        REQUIRE(SYS(97, 0x10000000, 0, 0) < 0);
        uint32_t header[2] = {0x20080522, 0}, caps[6] = {};
        REQUIRE(SYS(91, header, caps, 0) == 0);
        REQUIRE(CHILD(0x20000000) == -1 && SYS(51, "/", 0, 0) == -1);
        finish(0);
    }
    reap(pid);
    REQUIRE(OPEN("/probe", 0) >= 0);
    SAY("namespaces ok\n");
}

static void descriptor(void)
{
    long fd = SYS(279, "ready-test", 1, 0);
    REQUIRE(fd >= 0 && fd < 10);
    REQUIRE(SYS(64, fd, "a", 1) == 1);
    char path[] = "/proc/self/fd/0";
    path[sizeof(path)-2] += fd;
    int ro = OPEN(path, 0);
    REQUIRE(ro >= 0 && (SYS(25, ro, 3, 0) & 3) == 0);
    int pair[2];
    REQUIRE(call(199, 1, 1, 0, (word)pair, 0, 0) == 0);
    char marker = 'm';
    word iov[2] = {(word)&marker, 1};
    struct { word len; int level, type, fd, pad; } rights = {20, 1, 1, ro, 0};
    word msg[7] = {0, 0, (word)iov, 1, (word)&rights, sizeof(rights), 0};
    long pid = CHILD(0);
    if (!pid) {
        rights.fd = -1;
        REQUIRE(SYS(212, pair[1], msg, 0) == 1 && rights.fd >= 0);
        REQUIRE((SYS(25, rights.fd, 3, 0) & 3) == 0);
        REQUIRE(SYS(64, rights.fd, "b", 1) < 0);
        REQUIRE(call(222, 0, 4096, 3, 1, rights.fd, 0) < 0);
        char c = 0;
        REQUIRE(SYS(67, rights.fd, &c, 1) == 1 && c == 'a');
        finish(0);
    }
    REQUIRE(pid > 0 && SYS(211, pair[0], msg, 0) == 1);
    reap(pid);
    SAY("readonly SCM_RIGHTS ok\n");
}

// Model handoff of a stream socket. The sender drops its last copy
// before the recipient handles the message. A live stream must not read EOF.
static void socket_handoff(void)
{
    int channel[2];
    REQUIRE(call(199, 1, 1, 0, (word)channel, 0, 0) == 0);
    for (int i = 0; i < 64; ++i) {
        int pair[2];
        REQUIRE(call(199, 1, 1, 0, (word)pair, 0, 0) == 0);
        char data = 'h';
        word iov[2] = {(word)&data, 1};
        struct { word len; int level, type, fd, pad; } rights = {20, 1, 1, pair[1], 0};
        word msg[7] = {0, 0, (word)iov, 1, (word)&rights, sizeof(rights), 0};
        REQUIRE(SYS(211, channel[0], msg, 0) == 1);
        REQUIRE(SYS(57, pair[1], 0, 0) == 0);
        word delay[2] = {0, 15000000};
        SYS(101, delay, 0, 0);
        rights.fd = -1;
        REQUIRE(SYS(212, channel[1], msg, 0) == 1 && rights.fd >= 0);
        REQUIRE(msg[5] == sizeof(rights) && rights.len == 20);
        REQUIRE((SYS(25, rights.fd, 3, 0) & 0x800) == 0);
        REQUIRE(SYS(64, pair[0], "p", 1) == 1);
        REQUIRE(SYS(63, rights.fd, &data, 1) == 1 && data == 'p');
        REQUIRE(SYS(64, rights.fd, "q", 1) == 1);
        REQUIRE(SYS(63, pair[0], &data, 1) == 1 && data == 'q');
        SYS(57, pair[0], 0, 0);
        SYS(57, rights.fd, 0, 0);
    }
    SYS(57, channel[0], 0, 0);
    SYS(57, channel[1], 0, 0);
    SAY("stream handoff ok\n");
}

static volatile int signalled;
static unsigned char alternate[16384] __attribute__((aligned(16)));
static void handler(int signum, int *info, unsigned char *context)
{
    word sp;
    asm volatile("mov %0, sp" : "=r"(sp));
    if (sp < (word)alternate || sp >= (word)(alternate + sizeof alternate)) finish(2);
    if (signum == 31 && info[0] == 31 && info[1] == 7 && info[2] == 1 &&
        info[6] == 176 && (uint32_t)info[7] == 0xc00000b7U) {
        *(word *)(context + 176 + 8) = 314;
        signalled = 1;
    }
}

struct instruction { uint16_t code; uint8_t yes, no; uint32_t value; };
struct program { uint16_t length; const struct instruction *code; };

static void filters(void)
{
    word stack[] = {(word)alternate, 0, sizeof alternate};
    word action[] = {(word)handler, 0x08000004, 0, 0};
    REQUIRE(SYS(132, stack, 0, 0) == 0);
    REQUIRE(call(134, 31, (word)action, 0, 8, 0, 0) == 0);
    struct instruction policy[] = {
        {0x20,0,0,4}, {0x15,1,0,0xc00000b7U}, {6,0,0,0x80000000U},
        {0x20,0,0,0}, {0x15,0,1,174}, {6,0,0,0x5000d}, // getuid -> EACCES
        {0x15,0,1,176}, {6,0,0,0x30007}, // getgid -> SIGSYS with data 7
        {6,0,0,0x7fff0000U}
    };
    struct program program = {sizeof policy / sizeof *policy, policy};
    REQUIRE(SYS(277, 1, 0, &program) == -13);
    REQUIRE(SYS(167, 38, 1, 0) == 0);
    policy[1].yes = 32;
    REQUIRE(SYS(277, 1, 0, &program) == -22);
    policy[1].yes = 1;
    REQUIRE(SYS(277, 1, 1, &program) == 0);
    policy[5].value = 0x7fff0000U;
    REQUIRE(SYS(167, 21, 0, 0) == 2);
    REQUIRE(SYS(174, 0, 0, 0) == -13);
    REQUIRE(SYS(176, 0, 0, 0) == 314 && signalled);
    REQUIRE(SYS(277, 1, 0, &program) == 0);
    long pid = CHILD(0);
    if (!pid) finish(SYS(174, 0, 0, 0) == -13 ? 0 : 3);
    reap(pid);
    pid = CHILD(0);
    if (!pid) {
        policy[5].value = 0x80000000U; // KILL_PROCESS takes precedence over ERRNO
        REQUIRE(SYS(277, 1, 0, &program) == 0);
        SYS(174, 0, 0, 0);
        finish(4);
    }
    int status = 0;
    REQUIRE(pid > 0 && SYS(260, pid, &status, 0) == pid && (status & 127) == 31);
    SAY("seccomp inheritance, altstack and SIGSYS ok\n");
}

void _start(void)
{
    REQUIRE(SYS(9999, 0, 0, 0) == -38);
    REQUIRE(OPEN("/probe", 1) < 0);
    REQUIRE(OPEN("/dev/ready-vulkan", 1) == -2);
    descriptor();
    socket_handoff();
    namespaces();
    filters();
    finish(0);
}
