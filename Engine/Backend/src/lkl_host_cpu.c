/* SPDX-License-Identifier: MIT
 * CPU metadata for NVIDIA's AArch64 external register hooks in LKL.
 * Reading macOS sysctls is a host operation; no EL1 instruction is trapped.
 */
#include <stdint.h>
#include <stddef.h>
#include <sys/sysctl.h>

static _Thread_local uint32_t selected_cache;

static uint64_t host_cache_size(const char *name, uint64_t fallback)
{
    uint64_t value = fallback;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, NULL, 0) != 0 || !value)
        return fallback;
    return value;
}

uint32_t lkl_host_cpu_midr(void)
{
    /* Apple implementer 0x61; the part is intentionally unspecified. NVIDIA
     * selects its generic ARMv8 CPU path for this unqualified part value. */
    return UINT32_C(0x61000000);
}

void lkl_host_cpu_cache_select(uint32_t selection)
{
    selected_cache = selection;
}

uint32_t lkl_host_cpu_ccsidr(void)
{
    uint64_t line = host_cache_size("hw.cachelinesize", 128);
    uint64_t bytes = (selected_cache & 2) ?
        host_cache_size("hw.l2cachesize", 4 * 1024 * 1024) :
        host_cache_size("hw.l1dcachesize", 64 * 1024);
    const uint64_t ways = 8;
    uint64_t sets = bytes / (line * ways);
    unsigned line_log2 = 0;
    while ((UINT64_C(1) << line_log2) < line && line_log2 < 15)
        ++line_log2;
    if (sets < 1) sets = 1;
    if (sets > 32768) sets = 32768;
    if (line_log2 < 4) line_log2 = 4;
    return (uint32_t)(((sets - 1) << 13) | ((ways - 1) << 3) | (line_log2 - 4));
}
