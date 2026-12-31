// SPDX-License-Identifier: GPL-3.0-only
// An x86-64 Linux program: does the translator keep the order of memory that x86 promises? One thread writes the data,
// then the number of the round; the other reads the number, then the data. On x86 it never finds old data.
// The data is written with plain moves, with vector moves and with rep movsb. Built for the Mac itself, it finds old
// data: that is the check of the test.
#if defined(__x86_64__)
#include <emmintrin.h>
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { SLOTS = 4096, ROUNDS = 400, KINDS = 3 };
typedef struct { _Alignas(256) volatile uint64_t data[8]; _Alignas(128) volatile uint64_t round; } Slot;
static Slot slots[SLOTS];
static volatile unsigned ready_writer, ready_reader;

#if defined(__x86_64__)
static void copy(void *to, const void *from, size_t bytes)
{
    __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(bytes) :: "memory");
}
static void vector(void *to, const void *from) { _mm_storeu_si128(to, _mm_loadu_si128(from)); }
#else
#define copy memcpy
static void vector(void *to, const void *from) { memcpy(to, from, 16); }
#endif

static void put(int kind, volatile uint64_t *to, uint64_t value)
{
    const uint64_t from[2] = {value, value};
    if (kind == 0) to[0] = to[1] = value;
    else if (kind == 1) vector((void *)to, from);
    else copy((void *)to, from, sizeof(from));
}

static uint64_t get(int kind, volatile uint64_t *from)
{
    if (kind == 0) return from[1];
    uint64_t value[2];
    if (kind == 1) vector(value, (const void *)from);
    else copy(value, (const void *)from, sizeof(value));
    return value[1];
}

static void *writer(void *kind)
{
    for (uint64_t r = 1; r <= ROUNDS; ++r) {
        ready_writer = r; while (ready_reader != r) __asm__ volatile("" ::: "memory");
        for (unsigned i = 0; i < SLOTS; ++i) {
            Slot *s = &slots[(i * 1657) % SLOTS];
            put((int)(intptr_t)kind, s->data, r);
            s->round = r;
        }
    }
    return NULL;
}

static uint64_t old, seen;
static void *reader(void *kind)
{
    old = seen = 0;
    for (uint64_t r = 1; r <= ROUNDS; ++r) {
        while (ready_writer != r) __asm__ volatile("" ::: "memory");
        ready_reader = r;
        for (unsigned i = 0; i < SLOTS; ++i) {
            Slot *s = &slots[(i * 1657) % SLOTS];
            uint64_t round, data;
            do {
                round = s->round;
                data = get((int)(intptr_t)kind, s->data);
                if (round == r) { ++seen; if (data < r) ++old; }
            } while (round != r);
        }
    }
    return NULL;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e9 + t.tv_nsec; }

static int check(const char *who)
{
    static const char *names[KINDS] = {"plain", "vector", "string"};
    uint64_t wrong = 0;
    for (int kind = 0; kind < KINDS; ++kind) {
        pthread_t a, b;
        memset(slots, 0, sizeof(slots)); ready_writer = ready_reader = 0;
        if (pthread_create(&a, NULL, writer, (void *)(intptr_t)kind) || pthread_create(&b, NULL, reader, (void *)(intptr_t)kind)) return 2;
        pthread_join(a, NULL); pthread_join(b, NULL);
        printf("MEMORY_ORDER %s %s met=%llu old=%llu\n", who, names[kind], (unsigned long long)seen, (unsigned long long)old);
        wrong += old;
    }
    // What the order costs one thread: read two fields through a pointer, write one.
    static struct { uint64_t a, b, c, d, pad[4]; } objects[1000];
    static void *list[1000];
    for (unsigned i = 0; i < 1000; ++i) list[i] = &objects[(i * 7919) % 1000];
    double best = 1e18;
    for (unsigned turn = 0; turn < 60; ++turn) {
        const double start = now();
        for (unsigned r = 0; r < 200; ++r)
            for (unsigned i = 0; i < 1000; ++i) {
                volatile uint64_t *o = ((void *volatile *)list)[i];
                o[1] = o[1] + o[3] + 1;
            }
        const double t = (now() - start) / 200000;
        if (t < best) best = t;
    }
    printf("MEMORY_ORDER %s object_update_ns=%.3f wrong=%llu\n", who, best, (unsigned long long)wrong);
    return wrong != 0;
}

int main(void)
{
    int wrong = check("first"), status = 0;
    fflush(stdout);
    const pid_t child = fork(); // a copy of the host, with one thread
    if (!child) { const int code = check("child"); fflush(stdout); _exit(code); }
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 3;
    wrong |= WEXITSTATUS(status) | check("again");
    return wrong;
}
