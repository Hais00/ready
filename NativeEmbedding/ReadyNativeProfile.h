// SPDX-License-Identifier: GPL-3.0-only
// Opt-in numerical tracing. Separate writers never share a mutable stream.
// Disk errors or an invalid directory disable profiling, never the game.
#ifndef READY_NATIVE_PROFILE_H
#define READY_NATIVE_PROFILE_H
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef RNP_COMPONENT
#define RNP_COMPONENT "guest"
#endif
// Rows per file, then COMPONENT-PID.1.rnp, .2.rnp and so on. Tests lower it.
#ifndef RNP_SEGMENT_ROWS
#define RNP_SEGMENT_ROWS 2097152
#endif
#define RNP_MAX_SEGMENTS 64
#define RNP_KIND_TRUNCATED 63
static pthread_once_t rnpOnce = PTHREAD_ONCE_INIT;
static FILE *rnpStream;
static int rnpDir = -1;
static _Atomic uint64_t rnpChecked;
static _Atomic int rnpPaused;
static uint64_t rnpFlushed, rnpCount;
static unsigned rnpSegment;
static int rnpDetail = 1, rnpDead;   // rnpDead and the counters need the stream lock.
static inline uint64_t RNPClock(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void RNPInit(void) {
    const char *path = getenv("READY_NATIVE_PROFILE_DIR");
    if (!path || *path != '/') return;
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return;
    struct stat s;
    if (fstat(dir, &s) || s.st_uid != geteuid() || (s.st_mode & 077)) { close(dir); return; }
    char name[96];
    snprintf(name, sizeof(name), "%s-%d.rnp", RNP_COMPONENT, getpid());
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { close(dir); return; }
    FILE *stream = fdopen(fd, "wb");
    if (!stream) { close(fd); close(dir); return; }
    setvbuf(stream, NULL, _IOFBF, 65536);
    const char *detail = getenv("READY_NATIVE_PROFILE_DETAIL");
    rnpDetail = !(detail && detail[0] == '0' && !detail[1]);
    rnpDir = dir;
    rnpStream = stream;
}
static inline uint64_t RNPNow(void) {
    pthread_once(&rnpOnce, RNPInit);
    if (!rnpStream) return 0;
    uint64_t now = RNPClock(), last = atomic_load_explicit(&rnpChecked, memory_order_relaxed);
    if (now > last + 100000000 && atomic_compare_exchange_strong(&rnpChecked, &last, now)) {
        struct stat st;
        atomic_store(&rnpPaused, fstatat(rnpDir, "pause", &st, AT_SYMLINK_NOFOLLOW) == 0);
    }
    return atomic_load_explicit(&rnpPaused, memory_order_relaxed) ? 0 : now;
}
// Caller holds the stream lock. The FILE stays, so the lock stays valid;
// only the descriptor under it is replaced.
static int RNPRotate(void) {
    if (rnpSegment + 1 >= RNP_MAX_SEGMENTS || fflush(rnpStream)) return 0;
    char name[112];
    snprintf(name, sizeof(name), "%s-%d.%u.rnp", RNP_COMPONENT, getpid(), rnpSegment + 1);
    int fd = openat(rnpDir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    int target = fileno(rnpStream), ok = dup2(fd, target) == target;
    close(fd);
    if (!ok || fcntl(target, F_SETFD, FD_CLOEXEC)) return 0;
    ++rnpSegment;
    rnpCount = 0;
    return 1;
}
static inline void RNPRecord(uint32_t kind, uint64_t startNS, uint64_t endNS, uint64_t a,
                             uint64_t b, uint64_t c, uint64_t d) {
    if (!startNS || endNS < startNS || !rnpStream) return;
    if (!rnpDetail && kind - 40u <= 5u) return;   // Per-buffer rows 40...45.
    static _Thread_local uint64_t thread;
    if (!thread) pthread_threadid_np(NULL, &thread);
    const uint64_t row[8] = {kind, startNS, endNS, a, b, c, d, thread};
    flockfile(rnpStream);
    if (!rnpDead && !ferror(rnpStream) && rnpCount >= RNP_SEGMENT_ROWS && !RNPRotate()) {
        // Out of segments, or no next file: say that rows are missing, then stop.
        const uint64_t mark[8] = {RNP_KIND_TRUNCATED, startNS, endNS, rnpSegment + 1, 0, 0, 0, thread};
        fwrite(mark, sizeof(mark), 1, rnpStream);
        fflush(rnpStream);
        rnpDead = 1;
    }
    if (!rnpDead && !ferror(rnpStream)) {
        ++rnpCount;
        fwrite(row, sizeof(row), 1, rnpStream);
        if (!rnpFlushed || endNS >= rnpFlushed + 50000000 || kind == 1) {
            fflush(rnpStream);
            rnpFlushed = endNS;
        }
    }
    funlockfile(rnpStream);
}
#endif
