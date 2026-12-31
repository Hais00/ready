/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#ifndef LKL_OPENPCI_BRIDGE_H
#define LKL_OPENPCI_BRIDGE_H

#include "ready_openpci.h"
#include "ready_dma_policy.h"
#include <lkl_host.h>
#include <pthread.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

typedef struct lkl_openpci_dma_region {
    opci_buffer *buffer;
    uintptr_t host_base;
    uint64_t bytes;
    uint64_t bus_base;
    unsigned references;
    bool lazy;          /* Linux RAM chunk: stays mapped at refcount 0 */
    bool retire_pending;
    uint64_t idle_since_ns;
} lkl_openpci_dma_region;

typedef struct {
    lkl_openpci_dma_region *recent;
    size_t overlaps;
} lkl_openpci_dma_bucket;

typedef struct lkl_openpci_bridge {
    opci_device *device;
    ready_dma_policy dma_policy;
    opci_bar_info bars[6];
    uint32_t raw_bar[6];
    uint32_t assigned_bar[6];
    uint32_t mask_bar[6];
    uint32_t raw_rom;
    bool present[6];
    bool probe_bar[6];
    bool probe_rom;
    bool first_error_recorded;
    bool first_probe_error_recorded;
    bool direct_bar;
    bool bar_export_attempted;
    opci_mapping *mapped_bar[6];
    /* CPU address Linux sees for each BAR: an alias of the OpenPCI view at the
     * BAR's natural alignment, as for a physical BAR. */
    uintptr_t bar_cpu[6];
    /* The MSI capability as Linux sees it: OpenPCI owns the physical one. */
    int msi_cap;
    uint8_t msi_shadow[24];
    uint64_t bar_cpu_bytes[6];
    opci_buffer *dma_window;
    uintptr_t dma_window_host;
    uint64_t dma_window_bytes;
    uint64_t dma_window_bus;
    int linux_irq;
    opci_irq *irq;
    uint32_t irq_vectors;
    lkl_openpci_dma_region *dma_regions;
    size_t dma_capacity;
    /* A bucket is empty only when no live interval intersects it. */
    lkl_openpci_dma_bucket *dma_index;
    size_t dma_index_count, dma_free_hint;
    bool dma_pressure;
    atomic_bool dma_frozen;
    uint64_t dma_hits, dma_misses, dma_scanned, dma_negative, dma_narrow;
    bool manage_memory;
    uint64_t trimmed_bytes, trim_count;
    size_t host_page;
    uint64_t next_iova;
    uint64_t dma_maps;
    /* Dynamic DMA (OpenPCI VM dynamic mode): Linux RAM outside the fixed
     * window is mapped on demand in DMA_CHUNK-aligned chunks kept until
     * DART space or region slots run out. */
    bool dynamic_dma;
    bool amd_gtt;
    uintptr_t ram_host;
    uint64_t ram_bytes;
    uint64_t dma_chunk_maps, dma_chunk_hits, dma_lazy_kept, dma_evictions, dma_refusals, dma_realigns, dma_huge_maps;
    atomic_ulong bar_memset_calls;
    atomic_ulong bar_memcpy_calls;
    atomic_bool probe_started;
    atomic_bool irq_forwarding;
    /* Deferred attach: Linux boots without the device; the host adds it
     * later (lkl_openpci_bridge_attach), with interrupts armed at once. */
    bool defer_add, add_allowed, arm_on_irq_init;
    /* Extended capabilities hidden from Linux (OpenPCI owns BAR placement,
     * so a Resizable BAR must not be offered): header offsets and the next
     * visible capability each one skips to. */
    uint16_t hidden_ext_cap[8], hidden_ext_next[8];
    unsigned hidden_ext_count;
    uint16_t ext_cap_header[16], ext_cap_next_visible[16];
    unsigned ext_cap_count;
    pthread_mutex_t lock;
    void *(*old_ioremap)(long, int);
    int (*old_iomem_access)(const volatile void *, void *, int, int);
    void *(*old_memset)(void *, int, size_t);
    void *(*old_memcpy)(void *, const void *, size_t);
    void *(*old_memmove)(void *, const void *, size_t);
} lkl_openpci_bridge;

int lkl_openpci_bridge_install(lkl_openpci_bridge *bridge, opci_device *device, const ready_dma_policy *policy);
bool lkl_openpci_bridge_trim(lkl_openpci_bridge *bridge, uint64_t now_ns, bool pressure);
int lkl_openpci_bridge_release_ram(lkl_openpci_bridge *bridge, uint64_t start, uint64_t bytes);
int lkl_openpci_bridge_start_probe(lkl_openpci_bridge *bridge);
/* Stops interrupt forwarding and waits (up to timeout_ms) until no interrupt
 * delivery is still running Linux's handler: the device's BARs may then be
 * unmapped. Returns the number still running at the deadline (0 = drained). */
unsigned lkl_openpci_bridge_quiesce_irq(lkl_openpci_bridge *bridge, unsigned timeout_ms);
/* Interrupt counters since start: host callbacks, deliveries to Linux, callbacks while disarmed, polls. */
void lkl_openpci_bridge_irq_counters(unsigned long counters[4]);
unsigned lkl_openpci_bridge_irq_trace(uint64_t (*out)[2], unsigned capacity);
/* With bridge->defer_add set before lkl_start_kernel: let Linux add the
 * device now (platform re-probe through sysfs). Drivers built into the kernel
 * bind during this call. Needs sysfs mounted at /sys. */
int lkl_openpci_bridge_attach(lkl_openpci_bridge *bridge);
int lkl_openpci_bridge_uninstall(lkl_openpci_bridge *bridge);
/* Only after release of the initial window has been attested. */
void lkl_openpci_bridge_dispose_records(lkl_openpci_bridge *bridge);
void *lkl_host_safe_memset(void *destination, int byte, size_t count);
void *lkl_host_safe_memcpy(void *destination, const void *source, size_t count);
void *lkl_host_safe_memmove(void *destination, const void *source, size_t count);

#endif
