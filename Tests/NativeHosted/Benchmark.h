// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#ifdef __METAL_VERSION__
#define BENCH_FLOOR metal::floor
#define BENCH_ABS metal::abs
#else
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define BENCH_FLOOR floorf
#define BENCH_ABS fabsf

enum { BenchWarmup = 16, BenchCount = 96, BenchTotal = BenchWarmup + BenchCount, BenchFD = 4 };
typedef struct {
  uint64_t request, draw;
} BenchTimes;

// The owner supplies a decimal PCI registry ID alongside the admitted
// display socket. The all-ones value and the mock endpoint are reserved.
static inline uint64_t benchDisplayRegistry(void) {
  const char *value = getenv("READY_NATIVE_BENCH_REGISTRY");
  if (!value || !*value || strspn(value, "0123456789") != strlen(value)) return 0;
  uint64_t registry = strtoull(value, NULL, 10);
  return registry < UINT64_MAX - 1 ? registry : 0;
}

typedef struct {
  uint64_t registry, first, last, acknowledgements;
} DisplayTiming;

static inline uint64_t benchNow(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
#endif

// The same reference function runs for the host's sparse pixel checks.
// Sliding triangular waves form a soft checkerboard with opposing gradients.
// Values use binary fractions to keep quantization stable across renderers.
static inline float benchWave(float position) {
  float cycle = position * (1.f / 128.f);
  return 1.f - 2.f * BENCH_ABS(cycle - BENCH_FLOOR(cycle) - 0.5f);
}

static inline float benchChecker(float x, float y, float frame) {
  float horizontal = benchWave(x + 5.f * frame);
  float vertical = benchWave(y - 3.f * frame);
  return 64.f * (horizontal - 0.5f) * (vertical - 0.5f);
}

static inline float benchRed(float x, float checker, float phase) {
  return BENCH_FLOOR(32.f + x / 16.f + checker + 48.f * phase);
}
static inline float benchGreen(float y, float checker, float phase) {
  return BENCH_FLOOR(58.f + y / 8.f - checker - 20.f * phase);
}
static inline float benchBlue(float x, float y, float checker) {
  return BENCH_FLOOR(184.f - (x + y) / 32.f + checker);
}
