/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int rk_call_order(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static inline void rk_print_calls(const char *path, uint64_t *sample, unsigned n)
{
    qsort(sample, n, sizeof(*sample), rk_call_order);
    printf("CALL_TIME path=%s n=%u p50=%llu p95=%llu p99=%llu\n", path, n, sample[n / 2], sample[n * 95 / 100], sample[n * 99 / 100]);
}
