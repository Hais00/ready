// SPDX-License-Identifier: GPL-3.0-only
#include <metal_stdlib>
using namespace metal;

// Exactly one group per 4 KiB page. All comparisons are bitwise, including
// NaN payloads. The mirror is already initialized by the first full read.
// Marked pages are written to host-visible staging at their own offsets.
kernel void ready_dirty_pages(device const uchar *source [[buffer(0)]],
                              device uchar *mirror [[buffer(1)]],
                              device uchar *stage [[buffer(2)]],
                              device uint *flags [[buffer(3)]],
                              constant uint &length [[buffer(4)]],
                              uint page [[threadgroup_position_in_grid]],
                              uint lane [[thread_index_in_threadgroup]]) {
    threadgroup atomic_uint changed;
    if (lane == 0) atomic_store_explicit(&changed, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint start = page * 4096u + lane * 16u;
    const uint n = start < length ? min(length - start, 16u) : 0u;
    uint4 current = 0u;
    bool different = false;
    if (n == 16u) {
        current = *reinterpret_cast<device const uint4 *>(source + start);
        uint4 before = *reinterpret_cast<device const uint4 *>(mirror + start);
        different = any(current != before);
    } else {
        for (uint i = 0; i < n; ++i)
            different |= source[start + i] != mirror[start + i];
    }
    const bool anyChange = simd_any(different);
    if (simd_is_first() && anyChange)
        atomic_store_explicit(&changed, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint dirty = atomic_load_explicit(&changed, memory_order_relaxed);
    if (lane == 0) flags[page] = dirty;
    // If all complete pages changed, a tiny unchanged tail may be no
    // longer than the bitmap. Stage it too so that a full reply is safe.
    const uint header = (length + 32767u) / 32768u;
    if (dirty != 0u || length - page * 4096u <= header) {
        if (n == 16u) {
            *reinterpret_cast<device uint4 *>(mirror + start) = current;
            *reinterpret_cast<device uint4 *>(stage + start) = current;
        } else {
            for (uint i = 0; i < n; ++i) {
                uchar value = source[start + i];
                mirror[start + i] = value;
                stage[start + i] = value;
            }
        }
    }
}
