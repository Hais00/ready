/* SPDX-License-Identifier: MIT
 * Direct client of the OpenPCI DEXT (VFIOUserPCIDriver user client).
 *
 * Talks to the driver with IOKit only: IOServiceOpen, scalar and async scalar
 * methods, IOConnectMapMemory64. The wire contract is extgpu_driver_abi.h,
 * shipped with the DEXT. No OpenPCI SDK code is involved.
 *
 * Only what Ready's Linux GPU subsystem needs: claim, config space, direct
 * BAR export (signed authorization/retirement), BAR mappings, DMA
 * registration, asynchronous interrupts, VM-style FLR release. Every call
 * checks the protocol generation; an unknown reply is treated as unsafe and
 * keeps ownership rather than guessing.
 */
#ifndef READY_OPENPCI_H
#define READY_OPENPCI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    OPCI_OK = 0,
    OPCI_E_ARGUMENT = -1,
    OPCI_E_MEMORY = -2,
    OPCI_E_IO = -3,
    OPCI_E_NOT_FOUND = -4,
    OPCI_E_PROTOCOL = -5,
    OPCI_E_UNSUPPORTED = -6,
    OPCI_E_BUSY = -7,
    OPCI_E_NOT_CLAIMED = -8,
    OPCI_E_STALE = -9,
    OPCI_E_BOUNDS = -10,
    OPCI_E_COVERAGE = -11,
    OPCI_E_UNSAFE = -12,
    OPCI_E_CAPACITY = -13,
} opci_status;

#define OPCI_IRQ_WORDS 4u

typedef struct opci_device opci_device;
typedef struct opci_mapping opci_mapping;
typedef struct opci_buffer opci_buffer;
typedef struct opci_irq opci_irq;

typedef struct { uint64_t registry_id, pci_registry_id; uint16_t vendor_id, device_id; } opci_device_info;
typedef struct { uint32_t index, memory_index, type; uint64_t size; } opci_bar_info;
typedef struct {
    uint64_t generation, requested_iova, requested_bytes, bus_address, covered_bytes;
    uint32_t segment_count;
    bool complete;
} opci_dma_coverage;
typedef struct { opci_status status; int32_t native_code; char operation[64]; } opci_error;
typedef enum {
    OPCI_BAR_CACHE_AUTOMATIC = 0, /* prefetchable => write-combined */
    OPCI_BAR_CACHE_DEFAULT = 1,   /* no cache request */
    OPCI_BAR_CACHE_INHIBIT = 2,
    OPCI_BAR_CACHE_WRITE_COMBINE = 3,
    /* Device memory with early write acknowledgement (posted), plus
     * reordering, plus gathering: IOKit kIOMapPosted* / kIOMapRealTimeCache. */
    OPCI_BAR_CACHE_POSTED = 6,
    OPCI_BAR_CACHE_REALTIME = 7,
    OPCI_BAR_CACHE_POSTED_REORDERED = 8,
    OPCI_BAR_CACHE_POSTED_COMBINED_REORDERED = 9,
} opci_bar_cache;
typedef void (*opci_irq_callback)(opci_irq *irq, void *context);

/* First DEXT endpoint whose PCI provider has this vendor id. */
opci_status opci_find(uint16_t vendor_id, opci_device_info *out);
/* Exact IORegistry ID of the IOPCIDevice parent. A zero vendor accepts supported GPU vendors. */
opci_status opci_find_gpu_at_pci(uint16_t vendor_id, uint64_t pci_registry_id, opci_device_info *out);
/* First endpoint of a GPU vendor Ready drives (NVIDIA 0x10de, AMD 0x1002).
 * With READY_OPENPCI_SIM=<profile> both find only the simulated device. */
opci_status opci_find_gpu(opci_device_info *out);
opci_status opci_open(const opci_device_info *info, opci_device **out);
opci_status opci_close(opci_device **device);
void opci_last_error(const opci_device *device, opci_error *out);
uint64_t opci_generation(const opci_device *device);
bool opci_quarantined(const opci_device *device);
uint64_t opci_max_dma_regions(const opci_device *device);
uint64_t opci_max_dma_bytes(const opci_device *device);
bool opci_simulated(const opci_device *device);

opci_status opci_direct_bar_challenge(opci_device *d, uint64_t challenge[3]);
opci_status opci_direct_bar_authorize(opci_device *d, const uint64_t signature[8]);
opci_status opci_direct_bar_retire(opci_device *d, const uint64_t signature[8]);

opci_status opci_claim(opci_device *d);
opci_status opci_set_dma_budget(opci_device *d, uint64_t bytes);
/* The DEXT starts every session at 512 MiB. Ask it for more, never past the
 * 2047 MiB platform limit, before any DMA. Only on the user's explicit request. */
opci_status opci_raise_dma_budget(opci_device *d, uint64_t bytes);
typedef struct {
    uint64_t generation, dext_budget, limit, reserve, useful, charged, peak;
    uint64_t slots, slot_limit, refused, uncertain, retired, fault;
} opci_dma_stats;
/* Nonblocking snapshot. OPCI_E_BUSY means no sample for this interval. */
opci_status opci_dma_snapshot(opci_device *device, opci_dma_stats *out);
/* UI-safe owner view: no guest pointer, no LKL syscall, no waiting on I/O.
 * NOT_CLAIMED means the owner no longer holds a generation. */
int ready_linux_gpu_dma_status_v1(opci_dma_stats *out, size_t size);
opci_status opci_release(opci_device *d);
opci_status opci_flr_preflight(opci_device *d);
opci_status opci_restore_bars(opci_device *d);

opci_status opci_config_read(opci_device *d, uint32_t offset, uint32_t width, uint32_t *value);
opci_status opci_config_write(opci_device *d, uint32_t offset, uint32_t width, uint32_t value);
opci_status opci_mmio_read(opci_device *d, uint32_t memory_index, uint64_t offset, uint32_t width, uint64_t *value);
opci_status opci_mmio_write(opci_device *d, uint32_t memory_index, uint64_t offset, uint32_t width, uint64_t value);

opci_status opci_bar_info_get(opci_device *d, uint32_t bar, opci_bar_info *out);
opci_status opci_bar_map(opci_device *d, uint32_t bar, opci_bar_cache cache, opci_mapping **out);
opci_status opci_bar_unmap(opci_mapping **mapping);
void *opci_mapping_address(const opci_mapping *m);
uint64_t opci_mapping_size(const opci_mapping *m);

opci_status opci_dma_register(opci_device *d, uint64_t iova, void *host, uint64_t size,
                              opci_buffer **out, opci_dma_coverage *coverage);
opci_status opci_dma_unregister(opci_buffer **buffer);
/* After the first (window) registration and before any IRQ/BAR/config change:
 * the DEXT then admits further regions dynamically (16 KiB-aligned key,
 * address, size) and retires them itself at the warm FLR release. */
opci_status opci_dma_enable_dynamic(opci_device *d, const opci_buffer *window);
bool opci_dma_dynamic_enabled(const opci_device *d);

/* Callbacks run on a private serial queue; call opci_irq_drain_and_rearm
 * from them to collect pending vectors and arm the next notification. */
opci_status opci_irq_create(opci_device *d, opci_irq_callback callback, void *context,
                            opci_irq **out, uint32_t *vectors);
opci_status opci_irq_set_mask(opci_irq *irq, const uint64_t mask[OPCI_IRQ_WORDS]);
opci_status opci_irq_drain_and_rearm(opci_irq *irq, uint64_t pending[OPCI_IRQ_WORDS]);
/* True when the driver publishes pending bits in a shared page (no call per interrupt). */
bool opci_irq_shared(const opci_irq *irq);
opci_status opci_irq_close(opci_irq **irq);

/* With every BAR unmapped, the direct export retired, the IRQ closed and only
 * @window registered: reset the function (FLR) and end ownership. */
/* For functions that do not advertise FLR (AMD GPUs): on a pristine claim,
 * pin the slot reset domain (bridge, display, HDA companion) after the
 * driver's preflight. opci_warm_release_flr then resets that whole slot. */
opci_status opci_group_preflight_pin(opci_device *d);
bool opci_group_release(const opci_device *d);
opci_status opci_warm_release_flr(opci_device *d, opci_buffer **window);

#endif
