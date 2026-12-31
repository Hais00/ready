// SPDX-License-Identifier: GPL-3.0-only
// Runs each original instruction of tests/native.rs and its translation with the same registers, flags and
// memory, and compares what they leave. The code is linked in, nothing is made at run time.
//   native            every case with several sets of values
//   native threads S  the same for S seconds on many threads with signals and timer interrupts
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { X18_KEY = 508, STATE_KEY = 507, ROOM = 16384, BUFFER = ROOM + 65536 + 8192, STAND_IN = 25 };

// What a register starts with: tests/native.rs, enum Kind
enum { RANDOM, POINTER, INDEX, HELPER, LEAVE, ZERO_OR_NOT };

struct Case {
    uint32_t offset;       // of the function in both images
    uint32_t compared;     // registers that must agree
    uint32_t relative;     // registers that hold an address in the image
    uint8_t kinds[31];
    uint8_t runs;          // not 0: the translation has sequences
    uint32_t word;         // the original instruction, for messages
};
extern const struct Case cases[];
extern const uint32_t case_count;
extern const char original_image[], translated_image[];

struct State {
    uint64_t x[31];        // 0
    uint64_t sp;           // 248
    uint64_t flags;        // 256
    uint64_t host;         // 264
    uint8_t v[32][16];     // 272
};

void enter(struct State *state, const void *code);
void leave(void);
void helper(void);
uint64_t keep_x18(uint64_t value, uint64_t rounds);

__asm__(
    ".text\n.p2align 4\n"
    "_enter:\n"
    "  sub sp, sp, #176\n"
    "  stp x19, x20, [sp]\n  stp x21, x22, [sp, #16]\n  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n  stp x27, x28, [sp, #64]\n  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n  str x2, [x0, #264]\n"
    "  mov x26, x1\n"
    "  ldr x2, [x0, #256]\n  msr nzcv, x2\n"
    "  add x2, x0, #272\n"
    "  ld1 {v0.16b-v3.16b}, [x2], #64\n  ld1 {v4.16b-v7.16b}, [x2], #64\n"
    "  ld1 {v8.16b-v11.16b}, [x2], #64\n  ld1 {v12.16b-v15.16b}, [x2], #64\n"
    "  ld1 {v16.16b-v19.16b}, [x2], #64\n  ld1 {v20.16b-v23.16b}, [x2], #64\n"
    "  ld1 {v24.16b-v27.16b}, [x2], #64\n  ld1 {v28.16b-v31.16b}, [x2]\n"
    "  ldr x2, [x0, #248]\n  mov sp, x2\n"
    "  ldp x2, x3, [x0, #16]\n  ldp x4, x5, [x0, #32]\n  ldp x6, x7, [x0, #48]\n  ldp x8, x9, [x0, #64]\n"
    "  ldp x10, x11, [x0, #80]\n  ldp x12, x13, [x0, #96]\n  ldp x14, x15, [x0, #112]\n  ldp x16, x17, [x0, #128]\n"
    "  ldp x19, x20, [x0, #152]\n  ldp x21, x22, [x0, #168]\n  ldp x23, x24, [x0, #184]\n  ldr x25, [x0, #200]\n"
    "  ldp x27, x28, [x0, #216]\n  ldp x29, x30, [x0, #232]\n  ldp x0, x1, [x0]\n"
    "  br x26\n"
    "_leave:\n"
    "  stp x16, x17, [sp, #-16]\n"
    "  mrs x16, TPIDRRO_EL0\n  ldr x16, [x16, #4056]\n"
    "  stp x0, x1, [x16]\n  stp x2, x3, [x16, #16]\n  stp x4, x5, [x16, #32]\n  stp x6, x7, [x16, #48]\n"
    "  stp x8, x9, [x16, #64]\n  stp x10, x11, [x16, #80]\n  stp x12, x13, [x16, #96]\n  stp x14, x15, [x16, #112]\n"
    "  stp x19, x20, [x16, #152]\n  stp x21, x22, [x16, #168]\n  stp x23, x24, [x16, #184]\n  stp x25, x26, [x16, #200]\n"
    "  stp x27, x28, [x16, #216]\n  stp x29, x30, [x16, #232]\n"
    "  ldp x0, x1, [sp, #-16]\n  stp x0, x1, [x16, #128]\n"
    "  mov x0, sp\n  str x0, [x16, #248]\n  mrs x0, nzcv\n  str x0, [x16, #256]\n"
    "  add x0, x16, #272\n"
    "  st1 {v0.16b-v3.16b}, [x0], #64\n  st1 {v4.16b-v7.16b}, [x0], #64\n"
    "  st1 {v8.16b-v11.16b}, [x0], #64\n  st1 {v12.16b-v15.16b}, [x0], #64\n"
    "  st1 {v16.16b-v19.16b}, [x0], #64\n  st1 {v20.16b-v23.16b}, [x0], #64\n"
    "  st1 {v24.16b-v27.16b}, [x0], #64\n  st1 {v28.16b-v31.16b}, [x0]\n"
    "  ldr x0, [x16, #264]\n  mov sp, x0\n"
    "  ldp x19, x20, [sp]\n  ldp x21, x22, [sp, #16]\n  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n  ldp x27, x28, [sp, #64]\n  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #176\n  ret\n"
    "_helper:\n"
    "  add x0, x0, x1\n  mov x9, #9\n  mov x15, #15\n  mov x16, #16\n  mov x17, #17\n  ret\n"
    // The register itself, for comparison: lost or not after some time
    "_keep_x18:\n"
    "  mov x18, x0\n1:  subs x1, x1, #1\n  b.ne 1b\n  mov x0, x18\n  ret\n"
    ".globl _leave, _helper, _enter, _keep_x18\n");

struct Thread {
    uint64_t random;
    struct State start, original, translated;
    uint8_t *memory[2], *pristine;    // base registers and the stack
    uint64_t compared;
};

static uint64_t next(struct Thread *t) {
    t->random ^= t->random << 13, t->random ^= t->random >> 7, t->random ^= t->random << 17;
    return t->random * 0x2545f4914f6cdd1d;
}

static uint64_t value(struct Thread *t, int kind) {
    uint64_t r = next(t);
    switch (kind) {
    case POINTER: return (uint64_t)t->memory[0] + ROOM;
    case INDEX: return (r % 16) * 16;
    case HELPER: return (uint64_t)&helper;
    case LEAVE: return (uint64_t)&leave;
    case ZERO_OR_NOT: return r & 1 ? 0 : r >> (r >> 1 & 63);
    }
    switch (r & 7) {
    case 0: return r >> 58;
    case 1: return r >> 32;
    case 2: return ~(r >> 40);
    case 3: return 1ull << (r >> 58);
    case 4: return (1ull << (r >> 58)) - 1;
    default: return r;
    }
}

static uint64_t *slot(int key) {
    uint64_t base;
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(base));
    return (uint64_t *)base + key;
}

static void run(struct Thread *t, const char *image, const struct Case *c, struct State *state) {
    memcpy(t->memory[0], t->pristine, BUFFER);
    memcpy(t->memory[1], t->pristine, BUFFER);
    *state = t->start;
    *slot(STATE_KEY) = (uint64_t)state;
    enter(state, image + c->offset);
}

static uint8_t *copies(void) { return malloc(2 * BUFFER); }

static int compare(struct Thread *t, const struct Case *c, uint8_t *kept) {
    for (int i = 0; i < 31; ++i) t->start.x[i] = value(t, c->kinds[i]);
    t->start.sp = (uint64_t)t->memory[1] + ROOM;
    t->start.flags = next(t) & 0xf0000000;
    for (int i = 0; i < 32; ++i) {
        uint64_t both[2] = { value(t, RANDOM), value(t, RANDOM) };
        memcpy(t->start.v[i], both, 16);
    }
    uint64_t x18 = t->start.x[18];
    t->start.x[STAND_IN] = x18;
    run(t, original_image, c, &t->original);
    memcpy(kept, t->memory[0], BUFFER);
    memcpy(kept + BUFFER, t->memory[1], BUFFER);
    t->start.x[STAND_IN] = next(t);
    *slot(X18_KEY) = x18;
    run(t, translated_image, c, &t->translated);
    const struct State *a = &t->original, *b = &t->translated;
    char what[64] = "";
    for (int i = 0; i < 31; ++i) {
        if (i == 18) continue;
        uint64_t left = a->x[i], right = b->x[i];
        if (c->relative >> i & 1) left -= (uint64_t)original_image, right -= (uint64_t)translated_image;
        if (c->compared >> i & 1 && left != right) snprintf(what, sizeof what, "x%d %llx %llx", i, left, right);
    }
    uint64_t left = a->x[STAND_IN], right = *slot(X18_KEY);
    if (c->relative >> 18 & 1) left -= (uint64_t)original_image, right -= (uint64_t)translated_image;
    if (c->compared >> 18 & 1 && left != right) snprintf(what, sizeof what, "x18 %llx %llx", left, right);
    if (a->sp != b->sp) strcpy(what, "sp");
    if (a->flags != b->flags) strcpy(what, "flags");
    if (memcmp(a->v, b->v, sizeof a->v)) strcpy(what, "vectors");
    if (memcmp(kept, t->memory[0], BUFFER)) strcpy(what, "memory");
    // Below the stack pointer nothing counts.
    uint64_t low = a->sp < t->start.sp ? a->sp : t->start.sp;
    size_t from = low - (uint64_t)t->memory[1];
    if (from < BUFFER && memcmp(kept + BUFFER + from, t->memory[1] + from, BUFFER - from)) strcpy(what, "stack");
    t->compared++;
    if (*what) printf("case %td (%08x): %s\n", c - cases, c->word, what);
    return *what != 0;
}

static struct Thread *thread(uint64_t seed) {
    struct Thread *t = calloc(1, sizeof *t);
    t->random = seed * 0x9e3779b97f4a7c15 | 1;
    for (int i = 0; i < 2; ++i) if (posix_memalign((void **)&t->memory[i], 16384, BUFFER)) abort();
    t->pristine = malloc(BUFFER);
    for (size_t i = 0; i < BUFFER; ++i) t->pristine[i] = next(t);
    return t;
}

static atomic_ulong signals, wrong, compared, lost, kept_rounds;
static atomic_bool done;

static void interrupt(int number) {
    (void)number;
    atomic_fetch_add(&signals, 1);
    __asm__ volatile("mov x18, #0x5218\n  movi v0.16b, #0x18\n  movi v31.16b, #0x18" ::: "v0", "v31");
}

static void *work(void *seed) {
    struct Thread *t = thread((uint64_t)seed + 1);
    uint8_t *kept = copies();
    while (!atomic_load(&done)) {
        for (uint32_t i = 0; i < case_count && !atomic_load(&done); ++i) {
            const struct Case *c = &cases[next(t) % case_count];
            if (compare(t, c, kept)) atomic_fetch_add(&wrong, 1);
        }
        atomic_fetch_add(&lost, keep_x18(0x18181818, 200000) != 0x18181818);
        atomic_fetch_add(&kept_rounds, 1);
    }
    atomic_fetch_add(&compared, t->compared);
    return NULL;
}

static void claim(int wanted) {
    pthread_key_t keys[512], key;
    int count = 0, found = 0;
    while (!found && count < 512 && !pthread_key_create(&key, NULL)) {
        if (key == (pthread_key_t)wanted) found = 1;
        else keys[count++] = key;
    }
    while (count) pthread_key_delete(keys[--count]);
    if (!found) { printf("key %d is taken\n", wanted); exit(1); }
    pthread_setspecific(wanted, (void *)0x5218);
    if (*slot(wanted) != 0x5218) { printf("key %d is elsewhere\n", wanted); exit(1); }
}

int main(int argc, char **argv) {
    claim(X18_KEY), claim(STATE_KEY);
    if (argc < 2) {
        struct Thread *t = thread(1);
        uint8_t *kept = copies();
        unsigned bad = 0, moved = 0;
        for (uint32_t i = 0; i < case_count; ++i) {
            moved += cases[i].runs != 0;
            for (int round = 0; round < 24; ++round) if (compare(t, &cases[i], kept)) { bad++; break; }
        }
        printf("cases=%u moved=%u comparisons=%llu different=%u\n", case_count, moved, t->compared, bad);
        return bad != 0;
    }
    double seconds = argc > 2 ? atof(argv[2]) : 10;
    enum { THREADS = 24 };
    pthread_t threads[THREADS];
    struct sigaction action = { .sa_handler = interrupt, .sa_flags = SA_RESTART };
    sigaction(SIGALRM, &action, NULL), sigaction(SIGUSR1, &action, NULL);
    for (uint64_t i = 0; i < THREADS; ++i) pthread_create(&threads[i], NULL, work, (void *)i);
    struct itimerval timer = { { 0, 500 }, { 0, 500 } };
    setitimer(ITIMER_REAL, &timer, NULL);
    struct timespec now, start, pause = { 0, 100000 };
    clock_gettime(CLOCK_MONOTONIC, &start);
    unsigned turn = 0;
    do {
        nanosleep(&pause, NULL);
        for (int i = 0; i < 4; ++i) pthread_kill(threads[turn++ % THREADS], SIGUSR1);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec + (now.tv_nsec - start.tv_nsec) * 1e-9 < seconds);
    atomic_store(&done, true);
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    memset(&timer, 0, sizeof timer), setitimer(ITIMER_REAL, &timer, NULL);
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    printf("threads=%d comparisons=%lu different=%lu signals=%lu switches=%ld physical_x18_lost=%lu/%lu\n", THREADS,
           (unsigned long)compared, (unsigned long)wrong, (unsigned long)signals, usage.ru_nivcsw + usage.ru_nvcsw,
           (unsigned long)lost, (unsigned long)kept_rounds);
    return wrong != 0;
}
