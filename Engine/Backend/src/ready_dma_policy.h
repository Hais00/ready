/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#ifndef READY_DMA_POLICY_H
#define READY_DMA_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define READY_DMA_MIB UINT64_C(1048576)
#define READY_DMA_PROJECT (2048 * READY_DMA_MIB)
#define READY_DMA_PLATFORM (2047 * READY_DMA_MIB)
#define READY_DMA_GRANULE UINT64_C(16384)
#define READY_DMA_CHUNK (2 * READY_DMA_MIB)
#define READY_DMA_WINDOW (128 * READY_DMA_MIB)

typedef struct {
    uint64_t ram, budget, window, alignment, gtt_mib;
    bool dynamic, gtt_in_cmdline;
} ready_dma_policy;

static inline uint64_t ready_dma_limit(uint64_t dext, uint64_t local)
{
    uint64_t cap = dext < READY_DMA_PLATFORM ? dext : READY_DMA_PLATFORM;
    if (cap > READY_DMA_PROJECT) cap = READY_DMA_PROJECT;
    return local < cap ? local : cap;
}

/* Model two guard granules and both partially used ends. The session reserve
 * covers additional pressure, it is not a measurement of DART internals. */
static inline bool ready_dma_charge(uint64_t base, uint64_t bytes, uint64_t *charge)
{
    const uint64_t mask = READY_DMA_GRANULE - 1;
    if (!bytes || bytes > READY_DMA_PLATFORM || base > UINT64_MAX - bytes) return false;
    *charge = ((bytes + (base & mask) + mask) & ~mask) + 2 * READY_DMA_GRANULE;
    return true;
}

static inline uint64_t ready_dma_reserve(uint64_t limit)
{
    return limit / 32 + (limit % 32 != 0);
}

static inline bool ready_dma_fits(uint64_t limit, uint64_t charged, uint64_t extra)
{
    const uint64_t available = limit - ready_dma_reserve(limit);
    return charged <= available && extra <= available - charged;
}

/* No strtol/atoi truncation, octal escapes, signed input or trailing junk. */
static inline bool ready_dma_decimal(const char *text, size_t count, uint64_t max, uint64_t *out)
{
    if (!count || (count > 1 && text[0] == '0')) return false;
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned digit = (unsigned)(text[i] - '0');
        if (digit > 9 || digit > max || value > (max - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static inline bool ready_dma_option(const char *name, uint64_t fallback, uint64_t min,
                                    uint64_t max, uint64_t *out)
{
    const char *text = getenv(name);
    *out = fallback;
    if (text && !ready_dma_decimal(text, strlen(text), max, out)) return false;
    return *out >= min && *out <= max;
}

static inline bool ready_dma_configure(ready_dma_policy *p)
{
    uint64_t dynamic, ram, budget, window, alignment, gtt;
    /* The LKL kernel reservation has 64 GiB of extra vmalloc space.
     * Keep RAM within the range covered by Ready's existing fault handler. */
    if (!ready_dma_option("READY_DMA_DYNAMIC", 1, 0, 1, &dynamic) ||
        !ready_dma_option("READY_LINUX_GPU_MEM_MB", dynamic ? 4096 : 1024, 256, 4096, &ram) ||
        !ready_dma_option("READY_LINUX_GPU_DMA_BUDGET_MB", 2047, 1, 2047, &budget) ||
        !ready_dma_option("READY_LINUX_GPU_DMA_WINDOW_MB", dynamic ? 128 : ram, 128, ram, &window) ||
        !ready_dma_option("READY_DMA_BUS_ALIGN_KB", 64, 64, 2048, &alignment) ||
        !ready_dma_option("READY_AMD_GTT_MB", 0, 0, 2047, &gtt) ||
        (getenv("READY_AMD_GTT_MB") && gtt < 256) ||
        (alignment & (alignment - 1)) || (dynamic && (window & 1)) ||
        (!dynamic && window != ram)) return false;
    *p = (ready_dma_policy){ram * READY_DMA_MIB, budget * READY_DMA_MIB,
        window * READY_DMA_MIB, alignment * 1024, gtt, dynamic != 0, false};
    uint64_t cost;
    return ready_dma_charge(0, p->window, &cost) && ready_dma_fits(p->budget, 0, cost);
}

/* A complete legacy command may supply exactly the negotiated RAM size.
 * Extra driver parameters cannot supply a second memory source. */
static inline bool ready_dma_validate_command(ready_dma_policy *p, const char *line, bool complete)
{
    if (!line) return !complete;
    if (strlen(line) >= 512) return false;
    bool memory = false;
    const char *key = "amdgpu.gttsize=";
    const size_t key_size = strlen(key);
    while (*line) {
        if (*line == ' ') { ++line; continue; }
        size_t length = strcspn(line, " ");
        for (size_t i = 0; i < length; ++i)
            if ((unsigned char)line[i] <= 32 || strchr("\"'\\%", line[i])) return false;
        if (length == 3 && !memcmp(line, "mem", 3)) return false;
        if (!strncmp(line, "mem=", 4)) {
            uint64_t value;
            if (!complete || memory || length < 6 ||
                !ready_dma_decimal(line + 4, length - 5, 4096, &value)) return false;
            const char unit = line[length - 1];
            if (unit == 'G') value *= 1024;
            else if (unit != 'M') return false;
            if (value != p->ram / READY_DMA_MIB) return false;
            memory = true;
        }
        if (!strncmp(line, "memmap=", 7) ||
            !strncmp(line, "memblock=", 9) || !strncmp(line, "iommu=", 6) ||
            !strncmp(line, "swiotlb=", 8) || !strncmp(line, "--", 2)) return false;
        if (!strncmp(line, key, key_size - 1)) {
            uint64_t value;
            if (p->gtt_in_cmdline || length <= key_size || line[key_size - 1] != '=' ||
                !ready_dma_decimal(line + key_size, length - key_size, 2047, &value) ||
                value < 256 || (p->gtt_mib && p->gtt_mib != value)) return false;
            p->gtt_mib = value;
            p->gtt_in_cmdline = true;
        }
        line += length;
    }
    return complete == memory;
}

static inline bool ready_dma_kernel_options(ready_dma_policy *p, const char *extra)
{
    return ready_dma_validate_command(p, extra, false);
}

/* The fixed window is charged exactly once. Allow for one chunk's guards
 * per 2 MiB and keep 1/16 of the remaining space for other clients. */
static inline uint64_t ready_dma_gtt_limit(const ready_dma_policy *p, uint64_t cap)
{
    uint64_t fixed;
    if (!ready_dma_charge(0, p->window, &fixed) || !ready_dma_fits(cap, 0, fixed)) return 0;
    const uint64_t free = cap - ready_dma_reserve(cap) - fixed;
    const uint64_t chunks = (free - free / 16) / (READY_DMA_CHUNK + 2 * READY_DMA_GRANULE);
    const uint64_t ram_mib = p->ram / READY_DMA_MIB;
    return chunks * 2 < ram_mib ? chunks * 2 : ram_mib;
}

static inline bool ready_dma_key(uint64_t *cursor, uint64_t bytes, uint64_t *key)
{
    if (!bytes || *cursor > UINT64_MAX - bytes) return false;
    *key = *cursor;
    *cursor += bytes;
    return true;
}
#endif
