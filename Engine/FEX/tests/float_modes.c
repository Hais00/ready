// SPDX-License-Identifier: MIT
// Do floats keep the results of x86 when native code runs in between? Each operation is a function of its own, called
// right after native code (Windows: ntdll through a lock), with NaN, infinities, zeros and denormals of both signs among the
// inputs, in three modes: default, denormals off (DAZ and FTZ), rounding down. Prints one hash per operation and mode.
// The reference is the same program built for the Mac with -arch x86_64, which Rosetta runs. usage: float_modes [SECONDS]
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static SRWLOCK lock = SRWLOCK_INIT;
static void native(void) { AcquireSRWLockExclusive(&lock); ReleaseSRWLockExclusive(&lock); }
static double now(void) { LARGE_INTEGER a, b; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&b); return (double)a.QuadPart / b.QuadPart; }
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void native(void) { pthread_mutex_lock(&lock); pthread_mutex_unlock(&lock); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#endif

typedef union { __m128 f; __m128d d; __m128i i; uint64_t q[2]; } V;
#define ONE __attribute__((noinline)) static V
#define S(name, op) ONE name(V a, V b) { V r = a; __asm__ volatile(op " %1, %0" : "+x"(r.i) : "x"(b.i)); return r; }
S(addss, "addss") S(subss, "subss") S(mulss, "mulss") S(divss, "divss") S(minss, "minss") S(maxss, "maxss") S(sqrtss, "sqrtss")
S(addsd, "addsd") S(subsd, "subsd") S(mulsd, "mulsd") S(divsd, "divsd") S(minsd, "minsd") S(maxsd, "maxsd") S(sqrtsd, "sqrtsd")
S(addps, "addps") S(subps, "subps") S(mulps, "mulps") S(divps, "divps") S(minps, "minps") S(maxps, "maxps") S(sqrtps, "sqrtps")
S(addpd, "addpd") S(mulpd, "mulpd") S(minpd, "minpd") S(maxpd, "maxpd") S(haddps, "haddps") S(addsubps, "addsubps")
S(cvtss2sd, "cvtss2sd") S(cvtsd2ss, "cvtsd2ss") S(cvtps2pd, "cvtps2pd") S(cvtpd2ps, "cvtpd2ps") S(cvtps2dq, "cvtps2dq") S(cvttps2dq, "cvttps2dq")
S(cvtdq2ps, "cvtdq2ps") S(cmpltss, "cmpltss") S(cmpneqss, "cmpneqss") S(cmpleps, "cmpleps") S(cmpunordps, "cmpunordps")
S(xorps, "xorps") S(andnps, "andnps")
ONE roundss(V a, V b) { V r = a; r.f = _mm_round_ss(a.f, b.f, _MM_FROUND_CUR_DIRECTION); return r; }
ONE cvtsi2ss(V a, V b) { V r = a; r.f = _mm_cvtsi32_ss(a.f, _mm_cvtsi128_si32(b.i)); return r; }
ONE cvtsi2sd(V a, V b) { V r = a; r.d = _mm_cvtsi32_sd(a.d, _mm_cvtsi128_si32(b.i)); return r; }
ONE cvttss2si(V a, V b) { V r; r.q[0] = (uint32_t)_mm_cvttss_si32(b.f); r.q[1] = (uint32_t)_mm_cvtss_si32(a.f); return r; }
ONE comiss(V a, V b) { V r; r.q[0] = (uint64_t)_mm_comilt_ss(a.f, b.f) | (uint64_t)_mm_comieq_ss(a.f, b.f) << 1; r.q[1] = (uint64_t)_mm_ucomigt_sd(a.d, b.d); return r; }
// Several operations with native calls in between, as code of a game.
ONE mixed(V a, V b)
{
    V r = addss(a, b); native();
    r = minss(mulps(r, b), a); native();
    return addsd(r, cvtss2sd(r, a));
}
static const struct { const char *name; V (*run)(V, V); } ops[] = {
#define N(x) {#x, x},
    N(addss) N(subss) N(mulss) N(divss) N(minss) N(maxss) N(sqrtss) N(addsd) N(subsd) N(mulsd) N(divsd) N(minsd) N(maxsd) N(sqrtsd)
    N(addps) N(subps) N(mulps) N(divps) N(minps) N(maxps) N(sqrtps) N(addpd) N(mulpd) N(minpd) N(maxpd) N(haddps) N(addsubps)
    N(cvtss2sd) N(cvtsd2ss) N(cvtps2pd) N(cvtpd2ps) N(cvtps2dq) N(cvttps2dq) N(cvtdq2ps) N(cmpltss) N(cmpneqss) N(cmpleps) N(cmpunordps)
    N(xorps) N(andnps) N(roundss) N(cvtsi2ss) N(cvtsi2sd) N(cvttss2si) N(comiss) N(mixed)
};

static uint64_t seed;
static uint64_t next(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static uint32_t single(void)
{
    static const uint32_t odd[] = {0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001, 0x7fa00000, 1, 0x80000001, 0x007fffff, 0x00800000, 0x7f7fffff, 0x3f800000, 0xbf800000, 0x4f000000, 0xcf000000};
    const uint64_t r = next();
    return r & 7 ? (uint32_t)(r >> 32) : odd[r >> 60];
}
static V value(void)
{
    V v; const uint64_t r = next();
    if (r & 1) { for (int i = 0; i < 2; ++i) v.q[i] = single() | (uint64_t)single() << 32; return v; }
    static const uint64_t odd[] = {0, 1ull << 63, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0xfff8000000000001, 0x7ff4000000000000, 1, 0x000fffffffffffff, 0x3ff0000000000000, 0x36a0000000000001, 0x47efffffffffffff, 0x41dfffffffc00000, 0xc1e0000000000000, 0x3810000000000000, 0xbff0000000000000};
    for (int i = 0; i < 2; ++i) { const uint64_t q = next(); v.q[i] = q & 3 ? q : odd[q >> 60]; }
    return v;
}

__attribute__((noinline)) static void calls(void) { for (int i = 0; i < 100000; ++i) native(); }
__attribute__((noinline)) static void calls_floats(void)
{
    V a = value(); const V b = value();
    for (int i = 0; i < 100000; ++i) { native(); a = addps(a, b); }
}

int main(int argc, char **argv)
{
    static const struct { const char *name; unsigned csr; } modes[] = {{"default", 0x1f80}, {"no-denormals", 0x9fc0}, {"down", 0x3f80}};
    for (unsigned m = 0; m < 3; ++m)
        for (unsigned o = 0; o < sizeof(ops) / sizeof(*ops); ++o) {
            uint64_t hash = 14695981039346656037ull;
            seed = 0x9e3779b97f4a7c15ull + o;
            for (unsigned i = 0; i < 20000; ++i) {
                const V a = value(), b = value();
                _mm_setcsr(modes[m].csr);
                native();
                const V r = ops[o].run(a, b);
                native();
                _mm_setcsr(0x1f80);
                for (int k = 0; k < 2; ++k) hash = (hash ^ r.q[k]) * 1099511628211ull, hash ^= hash >> 29;
            }
            printf("FLOAT %s %s %016llx\n", modes[m].name, ops[o].name, (unsigned long long)hash);
        }
    // What a call of native code costs, with and without floats in between.
    if (argc > 1) {
        const double limit = atof(argv[1]);
        for (int floats = 0; floats < 2; ++floats) {
            double best = 1e9; const double end = now() + limit;
            while (now() < end) {
                const double start = now();
                floats ? calls_floats() : calls();
                const double t = (now() - start) / 200000 * 1e9;
                if (t < best) best = t;
            }
            printf("NATIVE_CALL floats=%d ns=%.2f\n", floats, best);
        }
    }
    return 0;
}
