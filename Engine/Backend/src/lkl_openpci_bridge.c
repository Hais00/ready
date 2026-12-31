/* SPDX-License-Identifier: MIT
 * LKL 6.12 PCI host callbacks backed by the real OpenPCI DEXT.
 * BAR size probes are answered from DEXT descriptors; BAR writes never hit
 * hardware. Native mode uses OpenPCI's direct BAR views; neither mode uses a VM.
 */
#include "lkl_openpci_bridge.h"
#include "ready_driver_memory.h"
#include "ready_dma_window.h"
#include <lkl.h>
#include <lkl/linux/fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dispatch/dispatch.h>

#define FAKE_BAR_BASE UINT64_C(0x1000000000)
#define FAKE_BAR_STRIDE UINT64_C(0x100000000)

struct lkl_pci_dev { lkl_openpci_bridge *bridge; };
static lkl_openpci_bridge *active;
static struct lkl_pci_dev pci_device;
static void first_error(lkl_openpci_bridge *b, const char *operation,
                        opci_status status);

/* NVIDIA's original open RM calls the Linux memset export for both RAM and
 * device apertures.  Darwin's optimized bzero may issue unaligned wide stores
 * to Device memory, so use naturally aligned volatile stores for BAR views. */
void *lkl_host_safe_memset(void *destination, int byte, size_t count)
{
    lkl_openpci_bridge *b = active;
    uintptr_t address = (uintptr_t)destination;
    if (b && destination && count) for (unsigned i = 0; i < 6; ++i) {
        if (!b->mapped_bar[i]) continue;
        uintptr_t base = b->bar_cpu[i];
        uint64_t length = b->bar_cpu_bytes[i];
        if (address < base || address - base > length) continue;
        if (count > length - (address - base)) {
            first_error(b, "BAR.memset_bounds", OPCI_E_BOUNDS);
            return destination;
        }
        volatile uint8_t *p = (volatile uint8_t *)destination;
        const uint8_t value = (uint8_t)byte;
        const uint32_t word = UINT32_C(0x01010101) * value;
        size_t remaining = count;
        atomic_thread_fence(memory_order_seq_cst);
        while (remaining && ((uintptr_t)p & 3)) {
            *p++ = value;
            --remaining;
        }
        while (remaining >= 4) {
            *(volatile uint32_t *)p = word;
            p += 4;
            remaining -= 4;
        }
        while (remaining) {
            *p++ = value;
            --remaining;
        }
        atomic_thread_fence(memory_order_seq_cst);
        unsigned long call = atomic_fetch_add(&b->bar_memset_calls, 1) + 1;
        if (call <= 8)
            fprintf(stderr, "BRIDGE_BAR_MEMSET bar=%u offset=0x%" PRIxPTR
                    " bytes=%zu call=%lu\n", i, address - base, count, call);
        return destination;
    }
    return b && b->old_memset ? b->old_memset(destination, byte, count) :
        memset(destination, byte, count);
}

static int host_bar_range(lkl_openpci_bridge *b, const void *address, size_t count)
{
    if (!b || !address || !count) return -1;
    uintptr_t at = (uintptr_t)address;
    for (unsigned i = 0; i < 6; ++i) {
        if (!b->mapped_bar[i]) continue;
        uintptr_t base = b->bar_cpu[i];
        uint64_t length = b->bar_cpu_bytes[i];
        if (at >= base && at - base < length)
            return count <= length - (at - base) ? (int)i : -2;
    }
    return -1;
}

void *lkl_host_safe_memcpy(void *destination, const void *source, size_t count)
{
    lkl_openpci_bridge *b = active;
    int dst_bar = host_bar_range(b, destination, count);
    int src_bar = host_bar_range(b, source, count);
    if (dst_bar == -1 && src_bar == -1)
        return b && b->old_memcpy ? b->old_memcpy(destination, source, count) :
            memcpy(destination, source, count);
    if (dst_bar == -2 || src_bar == -2) {
        first_error(b, "BAR.memcpy_bounds", OPCI_E_BOUNDS);
        return destination;
    }
    volatile uint8_t *dst = (volatile uint8_t *)destination;
    const volatile uint8_t *src = (const volatile uint8_t *)source;
    size_t remaining = count;
    atomic_thread_fence(memory_order_seq_cst);
    while (remaining && (((uintptr_t)dst | (uintptr_t)src) & 3)) {
        *dst++ = *src++;
        --remaining;
    }
    while (remaining >= 4) {
        *(volatile uint32_t *)dst = *(const volatile uint32_t *)src;
        dst += 4;
        src += 4;
        remaining -= 4;
    }
    while (remaining) {
        *dst++ = *src++;
        --remaining;
    }
    atomic_thread_fence(memory_order_seq_cst);
    unsigned long call = atomic_fetch_add(&b->bar_memcpy_calls, 1) + 1;
    if (call <= 8)
        fprintf(stderr, "BRIDGE_BAR_MEMCPY dst_bar=%d src_bar=%d bytes=%zu call=%lu\n",
                dst_bar, src_bar, count, call);
    return destination;
}

void *lkl_host_safe_memmove(void *destination, const void *source, size_t count)
{
    lkl_openpci_bridge *b = active;
    int dst_bar = host_bar_range(b, destination, count);
    int src_bar = host_bar_range(b, source, count);
    if (dst_bar == -1 && src_bar == -1)
        return b && b->old_memmove ? b->old_memmove(destination, source, count) :
            memmove(destination, source, count);
    if (dst_bar == -2 || src_bar == -2) {
        first_error(b, "BAR.memmove_bounds", OPCI_E_BOUNDS);
        return destination;
    }
    if ((uintptr_t)destination <= (uintptr_t)source ||
        (uintptr_t)destination - (uintptr_t)source >= count)
        return lkl_host_safe_memcpy(destination, source, count);
    volatile uint8_t *dst = (volatile uint8_t *)destination + count;
    const volatile uint8_t *src = (const volatile uint8_t *)source + count;
    size_t remaining = count;
    atomic_thread_fence(memory_order_seq_cst);
    while (remaining && (((uintptr_t)dst | (uintptr_t)src) & 3)) {
        *--dst = *--src;
        --remaining;
    }
    while (remaining >= 4) {
        dst -= 4;
        src -= 4;
        *(volatile uint32_t *)dst = *(const volatile uint32_t *)src;
        remaining -= 4;
    }
    while (remaining) {
        *--dst = *--src;
        --remaining;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return destination;
}

static void first_error(lkl_openpci_bridge *b, const char *operation, opci_status status)
{
    if (!b) return;
    pthread_mutex_lock(&b->lock);
    opci_error error = {0};
    opci_last_error(b->device, &error);
    fprintf(stderr, "BRIDGE_ERROR operation=%s status=%" PRId32
            " native=%" PRId32 " sdk_operation=%s\n",
            operation, status, error.native_code, error.operation);
    if (!b->first_error_recorded) {
        fprintf(stderr, "BRIDGE_FIRST_FAILURE operation=%s status=%" PRId32
                " native=%" PRId32 " sdk_operation=%s\n",
                operation, status, error.native_code, error.operation);
        b->first_error_recorded = true;
    }
    if (atomic_load(&b->probe_started) && !b->first_probe_error_recorded) {
        fprintf(stderr, "BRIDGE_FIRST_PROBE_FAILURE operation=%s status=%" PRId32
                " native=%" PRId32 " sdk_operation=%s\n",
                operation, status, error.native_code, error.operation);
        b->first_probe_error_recorded = true;
    }
    pthread_mutex_unlock(&b->lock);
}

#define DMA_CHUNK READY_DMA_CHUNK
#define DMA_LINUX_PAGE 65536
/* How long a chunk rests before it goes back, and how much may rest anyway. */
#define DMA_IDLE_NS UINT64_C(20000000000)
#define DMA_IDLE_KEEP (64 * READY_DMA_MIB)

/* BARs that decode only 32 bits get addresses below 4 GiB (BAR0 keeps the
 * historical 0x80000000; the others take 128 MiB slots from 0xa0000000, e.g.
 * AMD's register BAR5); 64-bit BARs get 4 GiB slots from FAKE_BAR_BASE. */
static bool fake_bar_32[6];
static uint64_t fake_base(unsigned bar)
{
    if (bar == 0) return UINT64_C(0x80000000);
    if (bar < 6 && fake_bar_32[bar]) return UINT64_C(0xa0000000) + (uint64_t)bar * UINT64_C(0x08000000);
    return FAKE_BAR_BASE + (uint64_t)bar * FAKE_BAR_STRIDE;
}

static struct lkl_pci_dev *pci_add(const char *name, void *ram, unsigned long ram_size)
{
    if (!active || strcmp(name, "openpci") != 0) return NULL;
    if (active->defer_add && !active->add_allowed) {
        puts("bridge_pci_add=deferred");
        return NULL;
    }
    if (active->direct_bar) {
        lkl_openpci_bridge *b = active;
        uintptr_t start = (uintptr_t)ram;
        uint64_t bytes = (uint64_t)ram_size;
        if (!start || !bytes || (start & (b->host_page - 1)) ||
            (bytes & (b->host_page - 1))) {
            first_error(b, "DMA.window_alignment", OPCI_E_ARGUMENT);
            return NULL;
        }
        /* Both former capacity/timing probes now live exclusively in CPU tests. */
        if (bytes != b->dma_policy.ram || start > UINTPTR_MAX - bytes ||
            b->dma_policy.window > bytes || b->next_iova > UINT64_MAX - b->dma_policy.window) {
            first_error(b, "DMA.window_bounds", OPCI_E_BOUNDS);
            return NULL;
        }
        b->ram_host = start;
        b->ram_bytes = bytes;
        const bool want_dynamic = b->dma_policy.dynamic;
        bytes = b->dma_policy.window;
        opci_dma_coverage coverage = {0};
        opci_status status = ready_register_dma_window(b->device, b->next_iova, ram, bytes,
                                                       b->host_page, &b->dma_window, &coverage);
        if (status != OPCI_OK || !b->dma_window || !coverage.complete || coverage.covered_bytes < bytes) {
            first_error(b, "DMA.window_register",
                        status == OPCI_OK ? OPCI_E_COVERAGE : status);
            if (b->dma_window && opci_dma_unregister(&b->dma_window) != OPCI_OK) b->dma_frozen = true;
            opci_dma_stats stats;
            if (opci_dma_snapshot(b->device, &stats) != OPCI_OK || stats.uncertain) b->dma_frozen = true;
            return NULL;
        }
        b->dma_window_host = start;
        b->dma_window_bytes = bytes;
        b->dma_window_bus = coverage.bus_address;
        b->next_iova += bytes;
        printf("bridge_dma_window host=%p bytes=%" PRIu64 " bus=0x%" PRIx64 "\n",
               ram, bytes, b->dma_window_bus);
        if (want_dynamic) {
            opci_status dyn = opci_dma_enable_dynamic(b->device, b->dma_window);
            b->dynamic_dma = dyn == OPCI_OK;
            if (dyn != OPCI_OK) {
                if (dyn == OPCI_E_UNSAFE) { b->dma_frozen = true; return NULL; }
                opci_error err = {0};
                opci_last_error(b->device, &err);
                fprintf(stderr, "BRIDGE_DMA_DYNAMIC unavailable status=%d native=0x%x op=%s\n", dyn,
                        (unsigned)err.native_code, err.operation);
            }
            if (!b->dynamic_dma && bytes < b->ram_bytes) {
                /* Linux RAM outside the window would need dynamic regions. */
                fprintf(stderr, "BRIDGE_DMA_DYNAMIC required: window %" PRIu64 " MiB < RAM %" PRIu64
                        " MiB; static mode requires room for all RAM\n", bytes >> 20, b->ram_bytes >> 20);
                first_error(b, "DMA.dynamic_required", OPCI_E_UNSUPPORTED);
                return NULL;
            }
        }
        printf("bridge_dma_dynamic=%d ram_mib=%" PRIu64 " window_mib=%" PRIu64 " chunk_mib=%" PRIu64 "\n",
               b->dynamic_dma, b->ram_bytes >> 20, bytes >> 20, DMA_CHUNK >> 20);
    }
    pci_device.bridge = active;
    puts("bridge_pci_add=ok");
    return &pci_device;
}

static void pci_remove(struct lkl_pci_dev *dev)
{
    if (dev == &pci_device) {
        atomic_store(&dev->bridge->irq_forwarding, false);
        if (dev->bridge->irq) {
            const uint64_t zero[OPCI_IRQ_WORDS] = {0};
            opci_status status = opci_irq_set_mask(dev->bridge->irq, zero);
            if (status != OPCI_OK) first_error(dev->bridge, "IRQ.mask_shutdown", status);
        }
        puts("bridge_pci_remove=ok");
    }
}

static atomic_ulong irq_callbacks, irq_triggers, irq_while_disarmed, irq_polls;
/* Optional polled interrupt: raises the device's line every
 * OPENPCI_IRQ_POLL_US microseconds so the driver services pending work even
 * when a message-signaled interrupt is lost (drivers return IRQ_NONE when
 * nothing is pending; boot with noirqdebug). */
static dispatch_source_t irq_poll_timer;
/* Deliveries currently inside Linux's interrupt handler (which touches the
 * BARs): release waits for zero before unmapping them. */
static atomic_uint irq_inflight;
/* READY_IRQ_TRACE=1: host time of every interrupt callback and of the end of
 * its delivery to Linux, drained by lkl_openpci_bridge_irq_trace. */
#define IRQ_TRACE_SLOTS 16384u
static struct { uint64_t callback_ns, done_ns; } irq_trace[IRQ_TRACE_SLOTS];
static atomic_ulong irq_trace_next;
static atomic_bool irq_trace_on;
/* READY_IRQ_KICK=1 (diagnostic): after an interrupt is delivered, enter Linux
 * once more from this thread so that its scheduler runs before the next tick. */
static atomic_bool irq_kick_on;
static void host_irq_callback(opci_irq *irq, void *context)
{
    const bool traced = atomic_load(&irq_trace_on);
    const uint64_t callback_ns = traced ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    atomic_fetch_add(&irq_callbacks, 1);
    lkl_openpci_bridge *b = context;
    uint64_t pending[OPCI_IRQ_WORDS] = {0};
    opci_status status = opci_irq_drain_and_rearm(irq, pending);
    if (status != OPCI_OK) { first_error(b, "IRQ.drain_rearm", status); return; }
    atomic_fetch_add(&irq_inflight, 1);
    if (!atomic_load(&b->irq_forwarding)) {
        atomic_fetch_add(&irq_while_disarmed, 1);
        atomic_fetch_sub(&irq_inflight, 1);
        return;
    }
    for (unsigned i = 0; i < OPCI_IRQ_WORDS; ++i)
        if (pending[i]) {
            atomic_fetch_add(&irq_triggers, 1);
            int result = lkl_trigger_irq(b->linux_irq);
            if (result != 0) first_error(b, "IRQ.lkl_trigger", OPCI_E_IO);
            else if (atomic_load(&irq_kick_on)) (void)lkl_sys_getpid();
            break;
        }
    atomic_fetch_sub(&irq_inflight, 1);
    if (traced) {
        const unsigned long slot = atomic_fetch_add(&irq_trace_next, 1) % IRQ_TRACE_SLOTS;
        irq_trace[slot].callback_ns = callback_ns;
        irq_trace[slot].done_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
}

/* Entries recorded since the last call (oldest first; at most capacity, the
 * rest is dropped). The first call turns the trace on when READY_IRQ_TRACE=1. */
unsigned lkl_openpci_bridge_irq_trace(uint64_t (*out)[2], unsigned capacity)
{
    static unsigned long drained;
    static int checked;
    if (!checked) {
        checked = 1;
        const char *setting = getenv("READY_IRQ_TRACE");
        if (setting && setting[0] == '1') atomic_store(&irq_trace_on, true);
    }
    const unsigned long next = atomic_load(&irq_trace_next);
    if (next - drained > IRQ_TRACE_SLOTS) drained = next - IRQ_TRACE_SLOTS;
    unsigned count = 0;
    for (; drained < next && count < capacity; ++drained, ++count) {
        out[count][0] = irq_trace[drained % IRQ_TRACE_SLOTS].callback_ns;
        out[count][1] = irq_trace[drained % IRQ_TRACE_SLOTS].done_ns;
    }
    drained = next;
    return count;
}

void lkl_openpci_bridge_irq_counters(unsigned long counters[4])
{
    counters[0] = atomic_load(&irq_callbacks);
    counters[1] = atomic_load(&irq_triggers);
    counters[2] = atomic_load(&irq_while_disarmed);
    counters[3] = atomic_load(&irq_polls);
}

unsigned lkl_openpci_bridge_quiesce_irq(lkl_openpci_bridge *bridge, unsigned timeout_ms)
{
    if (bridge) atomic_store(&bridge->irq_forwarding, false);
    for (unsigned waited = 0; waited < timeout_ms * 10; ++waited) {
        if (!atomic_load(&irq_inflight)) return 0;
        usleep(100);
    }
    return atomic_load(&irq_inflight);
}

static int pci_irq_init(struct lkl_pci_dev *dev, int irq)
{
    if (dev != &pci_device || irq <= 0) return -1;
    lkl_openpci_bridge *b = dev->bridge;
    b->linux_irq = irq;
    {
        const char *kick = getenv("READY_IRQ_KICK");
        atomic_store(&irq_kick_on, kick && kick[0] == '1');
        if (atomic_load(&irq_kick_on)) puts("bridge_irq_kick=1");
    }
    opci_status status = opci_irq_create(b->device, host_irq_callback,
                                              b, &b->irq, &b->irq_vectors);
    if (status != OPCI_OK) { first_error(b, "IRQ.create_async", status); return -1; }
    ready_driver_pin_control(b->irq);
    ready_driver_pin_static(&irq_callbacks, sizeof(irq_callbacks));
    ready_driver_pin_static(&irq_inflight, sizeof(irq_inflight));
    ready_driver_pin_static(&active, sizeof(active));
    const uint64_t zero[OPCI_IRQ_WORDS] = {0};
    status = opci_irq_set_mask(b->irq, zero);
    if (status != OPCI_OK) { first_error(b, "IRQ.mask_initial", status); return -1; }
    printf("bridge_linux_irq=%d physical_irq_vectors=%u armed=0 delivery=%s\n", irq, b->irq_vectors,
           opci_irq_shared(b->irq) ? "shared_page" : "rearm_call");
    /* Attached after boot: drivers probe right after this returns, so the
     * interrupt must already reach Linux. */
    if (b->arm_on_irq_init && lkl_openpci_bridge_start_probe(b) != 0) return -1;
    return 0;
}

static bool in_msi(const lkl_openpci_bridge *b, int where, int size)
{
    return b->msi_cap && where >= b->msi_cap && where + size <= b->msi_cap + (int)sizeof(b->msi_shadow);
}

/* Find the MSI capability and give Linux a disabled copy to program. */
static void msi_shadow_init(lkl_openpci_bridge *b)
{
    uint32_t pointer = 0, header = 0;
    if (opci_config_read(b->device, 0x34, 1, &pointer) != OPCI_OK) return;
    for (unsigned hops = 0; pointer >= 0x40 && pointer < 0x100 && hops < 48; ++hops) {
        if (opci_config_read(b->device, pointer, 2, &header) != OPCI_OK) return;
        if ((header & 0xff) == 0x05) {
            for (unsigned i = 0; i < sizeof(b->msi_shadow); i += 4) {
                uint32_t word = 0;
                (void)opci_config_read(b->device, pointer + i, 4, &word);
                memcpy(&b->msi_shadow[i], &word, 4);
            }
            b->msi_shadow[2] &= (uint8_t)~0x71; /* MSI disabled, one vector enabled */
            b->msi_cap = (int)pointer;
            printf("bridge_msi_cap=0x%x control=0x%02x%02x virtual=1\n", pointer, b->msi_shadow[3],
                   b->msi_shadow[2]);
            return;
        }
        pointer = (header >> 8) & 0xfc;
    }
}

/* Walk the extended capability list once; hide Resizable BAR (0x15) and VF
 * Resizable BAR (0x24): resizing would move a BAR OpenPCI placed. */
static void ext_caps_init(lkl_openpci_bridge *b)
{
    uint16_t at = 0x100;
    uint16_t offsets[16];
    bool hide[16];
    unsigned count = 0;
    while (at >= 0x100 && at < 0x1000 && count < 16) {
        uint32_t header = 0;
        if (opci_config_read(b->device, at, 4, &header) != OPCI_OK || header == 0 || header == UINT32_MAX) break;
        const uint16_t id = (uint16_t)(header & 0xffff);
        offsets[count] = at;
        hide[count] = id == 0x15 || id == 0x24;
        if (hide[count]) printf("bridge_ext_cap_hidden id=0x%x offset=0x%x\n", id, at);
        ++count;
        const uint16_t next = (uint16_t)(header >> 20) & 0xffc;
        if (next <= at) break;
        at = next;
    }
    b->ext_cap_count = 0;
    b->hidden_ext_count = 0;
    bool any_hidden = false;
    for (unsigned i = 0; i < count; ++i) any_hidden |= hide[i];
    if (!any_hidden) return;
    for (unsigned i = 0; i < count; ++i) {
        uint16_t next = 0;
        for (unsigned j = i + 1; j < count; ++j) if (!hide[j]) { next = offsets[j]; break; }
        b->ext_cap_header[b->ext_cap_count] = offsets[i];
        b->ext_cap_next_visible[b->ext_cap_count++] = next;
        if (hide[i] && b->hidden_ext_count < 8) b->hidden_ext_cap[b->hidden_ext_count++] = offsets[i];
    }
}

static int pci_read(struct lkl_pci_dev *dev, int where, int size, void *val)
{
    if (dev != &pci_device || !val || where < 0 || size < 1 || size > 4) return -1;
    lkl_openpci_bridge *b = dev->bridge;
    uint32_t value = 0;
    if (in_msi(b, where, size)) {
        memcpy(val, &b->msi_shadow[where - b->msi_cap], (size_t)size);
        return size;
    }
    if (size == 4 && where >= 0x10 && where <= 0x24 && (where & 3) == 0) {
        unsigned bar = (unsigned)(where - 0x10) / 4;
        value = b->probe_bar[bar] ? b->mask_bar[bar] : b->assigned_bar[bar];
        memcpy(val, &value, 4);
        return 4;
    }
    if (size == 4 && where == 0x30 && b->probe_rom) {
        memcpy(val, &value, 4);
        return 4;
    }
    if (where >= 0x100 && (where & 3) == 0 && size == 4)
        for (unsigned i = 0; i < b->ext_cap_count; ++i) {
            if (b->ext_cap_header[i] != where) continue;
            uint32_t header = 0;
            opci_status status = opci_config_read(b->device, (uint32_t)where, 4, &header);
            if (status != OPCI_OK) { first_error(b, "PCI.ext_cap_read", status); return -1; }
            bool hidden = false;
            for (unsigned h = 0; h < b->hidden_ext_count; ++h) hidden |= b->hidden_ext_cap[h] == where;
            /* Skip hidden capabilities; a hidden one Linux must still pass
             * through (the chain head at 0x100) reads as ID 0. */
            header = (header & 0x000fffffu) | ((uint32_t)b->ext_cap_next_visible[i] << 20);
            if (hidden) header &= 0xfff00000u;
            memcpy(val, &header, 4);
            return 4;
        }
    opci_status status = opci_config_read(b->device, (uint32_t)where, (uint32_t)size, &value);
    if (status != OPCI_OK) {
        first_error(b, "PCI.config_read", status);
        return -1;
    }
    memcpy(val, &value, (size_t)size);
    return size;
}

static int pci_write(struct lkl_pci_dev *dev, int where, int size, void *val)
{
    if (dev != &pci_device || !val || where < 0 || size < 1 || size > 4) return -1;
    const int request_size = size;
    lkl_openpci_bridge *b = dev->bridge;
    uint32_t value = 0;
    memcpy(&value, val, (size_t)size);
    if (in_msi(b, where, size)) {
        /* Address, data and enable stay virtual; the header is read-only. */
        if (where >= b->msi_cap + 2) memcpy(&b->msi_shadow[where - b->msi_cap], &value, (size_t)size);
        return size;
    }
    if (size == 4 && where >= 0x10 && where <= 0x24 && (where & 3) == 0) {
        unsigned bar = (unsigned)(where - 0x10) / 4;
        if (value == UINT32_MAX) b->probe_bar[bar] = true;
        else if (value == b->assigned_bar[bar] || value == b->raw_bar[bar]) b->probe_bar[bar] = false;
        else { first_error(b, "PCI.BAR_relocation_denied", OPCI_E_UNSUPPORTED); return -1; }
        return 4;
    }
    if (size == 4 && where == 0x30) {
        if (value == UINT32_MAX || value == UINT32_MAX - 1) b->probe_rom = true;
        else if (value == b->raw_rom) b->probe_rom = false;
        else { first_error(b, "PCI.ROM_relocation_denied", OPCI_E_UNSUPPORTED); return -1; }
        return 4;
    }
    /* PCI_COMMAND contains host-owned bits (notably INTx disable). Linux's
     * write image may omit them; the DEXT only delegates MSE/BME. */
    if (where == 4 && (size == 1 || size == 2)) {
        uint32_t current = 0;
        opci_status read_status = opci_config_read(b->device, 4, 2, &current);
        if (read_status != OPCI_OK) {
            first_error(b, "PCI.command_read_before_write", read_status);
            return -1;
        }
        value = (current & ~UINT32_C(0x0006)) | (value & UINT32_C(0x0006));
        size = 2;
    } else if (where == 5 && size == 1) {
        /* There are no client-owned bits in the high command byte. */
        return 1;
    }
    opci_status status = opci_config_write(b->device, (uint32_t)where, (uint32_t)size, value);
    if (status != OPCI_OK) {
        char operation[96];
        snprintf(operation, sizeof(operation), "PCI.config_write@0x%x/%d=0x%x", where, size, value);
        first_error(b, operation, status);
        return -1;
    }
    return request_size;
}

/* Physical BARs are naturally aligned and Linux relies on it (drivers align
 * register addresses down to PAGE_SIZE before ioremap). The OpenPCI view is
 * only host-page aligned, so share it again at a naturally aligned address. */
static int bar_alias(lkl_openpci_bridge *b, unsigned index)
{
    uintptr_t view = (uintptr_t)opci_mapping_address(b->mapped_bar[index]);
    uint64_t bytes = opci_mapping_size(b->mapped_bar[index]);
    if (!view || !bytes) return -1;
    uint64_t alignment = 1;
    while (alignment < bytes && alignment < (UINT64_C(1) << 30)) alignment <<= 1;
    if (view % alignment == 0) {
        b->bar_cpu[index] = view;
        b->bar_cpu_bytes[index] = bytes;
        return 0;
    }
    mach_vm_address_t reserve = 0;
    mach_vm_size_t span = bytes + alignment;
    if (mach_vm_allocate(mach_task_self(), &reserve, span, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return -1;
    mach_vm_address_t target = (reserve + alignment - 1) & ~(mach_vm_address_t)(alignment - 1);
    vm_prot_t current = VM_PROT_NONE, maximum = VM_PROT_NONE;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &target, bytes, 0,
                                     VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                     view, FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (target > reserve) (void)mach_vm_deallocate(mach_task_self(), reserve, target - reserve);
    if (reserve + span > target + bytes)
        (void)mach_vm_deallocate(mach_task_self(), target + bytes, reserve + span - (target + bytes));
    if (kr != KERN_SUCCESS) {
        (void)mach_vm_deallocate(mach_task_self(), target, bytes);
        fprintf(stderr, "bridge_bar_alias=%u kr=0x%x\n", index, kr);
        return -1;
    }
    b->bar_cpu[index] = (uintptr_t)target;
    b->bar_cpu_bytes[index] = bytes;
    printf("bridge_bar_alias=%u view=0x%" PRIxPTR " aligned=0x%" PRIx64 " alignment=0x%" PRIx64 "\n",
           index, view, (uint64_t)target, alignment);
    return 0;
}

static void *pci_resource_alloc(struct lkl_pci_dev *dev, unsigned long size, int index)
{
    if (dev != &pci_device || index < 0 || index >= 6) return NULL;
    lkl_openpci_bridge *b = dev->bridge;
    if (!b->present[index] || !size || size > b->bars[index].size) {
        first_error(b, "PCI.BAR_resource", OPCI_E_BOUNDS);
        return NULL;
    }
    if (b->direct_bar) {
        if (!b->mapped_bar[index]) {
            opci_bar_cache cache = index == 0 ? OPCI_BAR_CACHE_INHIBIT : OPCI_BAR_CACHE_AUTOMATIC;
            /* READY_BAR<n>_CACHE: how BAR n is mapped for the CPU (wc, inhibit,
             * posted, ...). */
            char variable[32];
            snprintf(variable, sizeof(variable), "READY_BAR%d_CACHE", index);
            const char *bar1 = getenv(variable);
            if (bar1) {
                static const struct { const char *name; opci_bar_cache cache; } modes[] = {
                    {"wc", OPCI_BAR_CACHE_WRITE_COMBINE}, {"inhibit", OPCI_BAR_CACHE_INHIBIT},
                    {"default", OPCI_BAR_CACHE_DEFAULT}, {"posted", OPCI_BAR_CACHE_POSTED},
                    {"realtime", OPCI_BAR_CACHE_REALTIME}, {"posted_reordered", OPCI_BAR_CACHE_POSTED_REORDERED},
                    {"posted_combined_reordered", OPCI_BAR_CACHE_POSTED_COMBINED_REORDERED}};
                for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); ++m)
                    if (!strcmp(bar1, modes[m].name)) cache = modes[m].cache;
                fprintf(stderr, "bridge_bar%d_cache=%s (%d)\n", index, bar1, cache);
            }
            opci_status status = opci_bar_map(b->device, (uint32_t)index, cache, &b->mapped_bar[index]);
            b->bar_export_attempted = true;
            if (status != OPCI_OK) {
                first_error(b, "BAR.direct_map", status);
                return NULL;
            }
        }
        if (!b->bar_cpu[index] && bar_alias(b, (unsigned)index) != 0) {
            first_error(b, "BAR.aligned_alias", OPCI_E_MEMORY);
            return NULL;
        }
        void *address = (void *)b->bar_cpu[index];
        if (!address || b->bar_cpu_bytes[index] < size) {
            first_error(b, "BAR.direct_map_size", OPCI_E_BOUNDS);
            return NULL;
        }
        printf("bridge_bar=%d size=%lu memory_index=%u direct_cpu_base=%p\n",
               index, size, b->bars[index].memory_index, address);
        return address;
    }
    printf("bridge_bar=%d size=%lu memory_index=%u fake_cpu_base=0x%" PRIx64 "\n",
           index, size, b->bars[index].memory_index, fake_base((unsigned)index));
    return (void *)(uintptr_t)fake_base((unsigned)index);
}

/* Only the LKL CPU changes these hints. Index every covered bucket,
 * including the leading padding of an enlarged mapping. The count is
 * not a second byte ledger. Multiple bus mappings may overlap in RAM. */
static void index_region(lkl_openpci_bridge *b, lkl_openpci_dma_region *r, bool add)
{
    if (!r->lazy) return;
    const uint64_t offset = r->host_base - b->ram_host;
    size_t last = (offset + r->bytes - 1) / DMA_CHUNK;
    for (size_t i = offset / DMA_CHUNK; i <= last && i < b->dma_index_count; ++i) {
        lkl_openpci_dma_bucket *bucket = &b->dma_index[i];
        if (add) {
            ++bucket->overlaps;
            bucket->recent = r;
        } else {
            if (bucket->overlaps) --bucket->overlaps;
            if (bucket->recent == r) bucket->recent = NULL;
        }
    }
}

static void clear_region(lkl_openpci_bridge *b, lkl_openpci_dma_region *r)
{
    index_region(b, r, false);
    if ((size_t)(r - b->dma_regions) < b->dma_free_hint)
        b->dma_free_hint = (size_t)(r - b->dma_regions);
    *r = (lkl_openpci_dma_region){0};
}

/* LKL's DMA unmap is the driver's completion boundary. Only RAM chunks
 * without a live mapping are reclaimable, the longest unused first: what a
 * driver maps again every frame stays mapped. */
static lkl_openpci_dma_region *oldest_idle(lkl_openpci_bridge *b, uint64_t *idle_bytes)
{
    lkl_openpci_dma_region *oldest = NULL;
    uint64_t total = 0;
    for (size_t i = 0; i < b->dma_capacity; ++i) {
        lkl_openpci_dma_region *region = &b->dma_regions[i];
        if (!region->buffer || !region->lazy || region->references || region->retire_pending) continue;
        total += region->bytes;
        if (!oldest || region->idle_since_ns < oldest->idle_since_ns) oldest = region;
    }
    if (idle_bytes) *idle_bytes = total;
    return oldest;
}

/* Never retry a slow or unanswered retirement: the memory stays where it is. */
static bool retire_idle(lkl_openpci_bridge *b, lkl_openpci_dma_region *region)
{
    opci_status status = opci_dma_unregister(&region->buffer);
    if (status != OPCI_OK) {
        region->retire_pending = true;
        b->dma_frozen = true;
        first_error(b, "DMA.retire", status);
        return false;
    }
    clear_region(b, region);
    return true;
}

static unsigned evict_unreferenced(lkl_openpci_bridge *b, uint64_t need)
{
    unsigned evicted = 0;
    while (need && !b->dma_frozen) {
        lkl_openpci_dma_region *region = oldest_idle(b, NULL);
        const uint64_t bytes = region ? region->bytes : 0;
        if (!region || !retire_idle(b, region)) break;
        need -= bytes < need ? bytes : need;
        ++evicted;
    }
    b->dma_evictions += evicted;
    return evicted;
}

/* Every idle registration that touches this RAM goes away, so the owner can
 * put other memory there. A fixed window or a live mapping refuses. */
int lkl_openpci_bridge_release_ram(lkl_openpci_bridge *b, uint64_t start, uint64_t bytes)
{
    const uint64_t end = start + bytes;
    if (b->dma_frozen || !b->dynamic_dma || start < b->ram_host || end > b->ram_host + b->ram_bytes ||
        (b->dma_window && start < b->dma_window_host + b->dma_window_bytes && end > b->dma_window_host)) return -1;
    for (size_t i = 0; i < b->dma_capacity; ++i) {
        lkl_openpci_dma_region *region = &b->dma_regions[i];
        if ((!region->buffer && !region->retire_pending) || region->host_base >= end ||
            region->host_base + region->bytes <= start) continue;
        if (!region->lazy || region->references || region->retire_pending) return -1;
        if (opci_dma_unregister(&region->buffer) != OPCI_OK) {
            region->retire_pending = true;
            b->dma_frozen = true;
            return -1;
        }
        clear_region(b, region);
    }
    return 0;
}

/* A mapped chunk is wired: the Mac cannot use it for anything else. Give back
 * what Linux no longer uses, sooner when the Mac or this session is short of
 * memory. Called with the LKL CPU held, like map/unmap, so one chunk at a time.
 * True when the next one is due already. */
bool lkl_openpci_bridge_trim(lkl_openpci_bridge *b, uint64_t now_ns, bool pressure)
{
    if (!b->dynamic_dma || b->dma_frozen) return false;
    uint64_t idle, grace = DMA_IDLE_NS;
    lkl_openpci_dma_region *region = oldest_idle(b, &idle);
    if (!region) return false;
    opci_dma_stats stats;
    const bool full = opci_dma_snapshot(b->device, &stats) == OPCI_OK &&
        stats.charged > (stats.limit - stats.reserve) / 4 * 3;
    if (pressure) grace /= 10;
    else if (full) grace /= 4;
    else if (idle <= DMA_IDLE_KEEP) return false;
    const uint64_t bytes = region->bytes;
    if (now_ns < region->idle_since_ns || now_ns - region->idle_since_ns < grace || !retire_idle(b, region)) return false;
    b->trimmed_bytes += bytes;
    ++b->trim_count;
    return true;
}

static bool compatible_region(const lkl_openpci_dma_region *r, uintptr_t start,
                              uintptr_t end, uint64_t alignment)
{
    return r && r->buffer && !r->retire_pending && r->references != UINT_MAX &&
           start >= r->host_base && end - r->host_base <= r->bytes &&
           !((r->bus_base ^ r->host_base) & (alignment - 1));
}

/* LKL has no failure return from unmap. An unacknowledged host import
 * cannot be handed back to its external allocator. Keep the affected
 * call parked as in the original safety path, without an OpenPCI lock.
 * The owner retains all of RAM for lazy chunks and never remaps them.
 * Status can still be sampled with opci_dma_snapshot outside LKL. */
static _Noreturn void retain_import(lkl_openpci_bridge *b)
{
    b->dma_frozen = true;
    fprintf(stderr, "BRIDGE_DMA_UNCERTAIN import_held=1 admissions=closed\n");
    for (;;) pause();
}

/* Out of DART space or budget, idle chunks give way. The bytes can be there
 * and still be in pieces, so go on as long as an idle chunk is left. */
static opci_status register_range(lkl_openpci_bridge *b, uintptr_t start, uint64_t bytes,
                                  opci_buffer **buffer, opci_dma_coverage *coverage)
{
    for (;;) {
        uint64_t key;
        if (!ready_dma_key(&b->next_iova, bytes, &key)) return OPCI_E_BOUNDS;
        opci_status status = opci_dma_register(b->device, key, (void *)start, bytes, buffer, coverage);
        if (status == OPCI_OK || *buffer || status != OPCI_E_CAPACITY) return status;
        ++b->dma_refusals;
        if (!evict_unreferenced(b, bytes) || b->dma_frozen) return status;
    }
}

static unsigned long long pci_map_page(struct lkl_pci_dev *dev, void *vaddr, unsigned long size)
{
    if (dev != &pci_device || !vaddr || !size) return 0;
    lkl_openpci_bridge *b = dev->bridge;
    const uintptr_t address = (uintptr_t)vaddr;
    if (b->dma_frozen || size > UINTPTR_MAX - address) return 0;
    const uintptr_t ram_end = b->ram_host + b->ram_bytes;
    const bool ram = b->dynamic_dma && address >= b->ram_host && address + size <= ram_end;
    /* NVIDIA UVM needs 2 MiB bus alignment for huge GPU pages. amdgpu maps
     * GTT through page entries even when TTM supplies a 2 MiB RAM block.
     * Forcing huge alignment there can wire nearly a second block as padding. */
    const bool huge = !(ram && b->amd_gtt) && !(address & (DMA_CHUNK - 1)) && size >= DMA_CHUNK;
    const uint64_t bus_align = huge ? DMA_CHUNK : b->dma_policy.alignment;
    if (b->dma_window && address >= b->dma_window_host &&
        address - b->dma_window_host <= b->dma_window_bytes &&
        size <= b->dma_window_bytes - (address - b->dma_window_host) &&
        !((b->dma_window_bus ^ b->dma_window_host) & (bus_align - 1)))
        return b->dma_window_bus + (address - b->dma_window_host);

    uintptr_t start = address, end = address + size;
    const uintptr_t granule = b->dynamic_dma && b->host_page < READY_DMA_GRANULE ?
                              READY_DMA_GRANULE : b->host_page;
    /* Imports authorize exactly the supplied span. Never widen into a
     * neighbouring allocation. An existing registration can serve a slice. */
    lkl_openpci_dma_region *free_region = NULL, *found = NULL;
    const size_t bucket = ram ? (address - b->ram_host) / DMA_CHUNK : SIZE_MAX;
    lkl_openpci_dma_bucket *hint = bucket < b->dma_index_count ? &b->dma_index[bucket] : NULL;
    if (hint && compatible_region(hint->recent, start, end, bus_align)) found = hint->recent;
    const bool empty = hint && !hint->overlaps;
    if (empty) ++b->dma_negative;
    for (size_t i = empty ? b->dma_free_hint : 0; !found && i < b->dma_capacity; ++i) {
        lkl_openpci_dma_region *region = &b->dma_regions[i];
        ++b->dma_scanned;
        if (!region->buffer) {
            if (!free_region) free_region = region;
            if (empty) break;
            continue;
        }
        if (empty) continue;
        if (compatible_region(region, start, end, bus_align)) found = region;
    }
    if (found) {
        if (hint) hint->recent = found;
        ++found->references;
        found->idle_since_ns = 0;
        ++b->dma_hits;
        if (found->lazy) ++b->dma_chunk_hits;
        return found->bus_base + (address - found->host_base);
    }
    ++b->dma_misses;
    if (ram) {
        start &= ~(uintptr_t)(DMA_CHUNK - 1);
        if (start < b->ram_host) start = b->ram_host;
        const uintptr_t padding = (0 - end) & (DMA_CHUNK - 1);
        end += padding < ram_end - end ? padding : ram_end - end;
    } else if (((address | size) & (granule - 1)) ||
               (address < ram_end && end > b->ram_host)) {
        first_error(b, "DMA.import_bounds", OPCI_E_BOUNDS);
        return 0;
    }
    uint64_t bytes = end - start;
    opci_dma_stats stats;
    if (opci_dma_snapshot(b->device, &stats) == OPCI_OK) {
        const uint64_t available = stats.limit - stats.reserve;
        const uint64_t slack = available - stats.charged;
        if (slack < available / 16) b->dma_pressure = true;
        else if (slack > available / 8) b->dma_pressure = false;
        if (b->dma_pressure && free_region) evict_unreferenced(b, bytes);
    }
    if (!free_region && evict_unreferenced(b, bytes))
        for (size_t i = 0; i < b->dma_capacity && !free_region; ++i)
            if (!b->dma_regions[i].buffer) free_region = &b->dma_regions[i];
    if (b->dma_frozen) return 0;
    if (!free_region) {
        first_error(b, "DMA.region_capacity", OPCI_E_CAPACITY);
        return 0;
    }
    opci_dma_coverage coverage = {0};
    opci_buffer *buffer = NULL;
    opci_status status = register_range(b, start, bytes, &buffer, &coverage);
    if (status == OPCI_E_CAPACITY && !buffer && !b->dma_frozen && ram && !huge) {
        /* Everything else is in use. Ask for these pages without their chunk. */
        const uintptr_t first = address & ~(uintptr_t)(DMA_LINUX_PAGE - 1);
        const uintptr_t last = (address + size + DMA_LINUX_PAGE - 1) & ~(uintptr_t)(DMA_LINUX_PAGE - 1);
        if (last - first < bytes) {
            start = first;
            bytes = last - first;
            ++b->dma_narrow;
            status = register_range(b, start, bytes, &buffer, &coverage);
        }
    }
    end = start + bytes;
    /* Preserve the original offset by growing the backed range, never
     * by rounding the bus address returned by the DEXT. */
    for (unsigned attempt = 0; ram && status == OPCI_OK && buffer && coverage.complete &&
            attempt < 4 && ((coverage.bus_address ^ start) & (bus_align - 1)); ++attempt) {
        const uintptr_t pad = (start - coverage.bus_address) & (bus_align - 1);
        if (pad > start - b->ram_host || pad % granule) break;
        status = opci_dma_unregister(&buffer);
        if (status != OPCI_OK) break;
        ++b->dma_realigns;
        start -= pad;
        bytes = end - start;
        status = register_range(b, start, bytes, &buffer, &coverage);
    }
    if (status == OPCI_OK && (!buffer || !coverage.complete || coverage.covered_bytes != bytes ||
        ((coverage.bus_address ^ start) & (bus_align - 1)))) status = OPCI_E_COVERAGE;
    if (status != OPCI_OK) {
        first_error(b, "DMA.register", status);
        if (buffer && (status == OPCI_E_UNSAFE || opci_dma_unregister(&buffer) != OPCI_OK)) {
            *free_region = (lkl_openpci_dma_region){
                .buffer = buffer, .host_base = start, .bytes = bytes, .retire_pending = true,
            };
            if (!ram) retain_import(b);
            b->dma_frozen = true;
        }
        return 0;
    }
    *free_region = (lkl_openpci_dma_region){
        .buffer = buffer, .host_base = start, .bytes = bytes, .bus_base = coverage.bus_address,
        .references = 1, .lazy = ram,
    };
    if (ram) ++b->dma_chunk_maps;
    index_region(b, free_region, true);
    if (free_region == b->dma_regions + b->dma_free_hint)
        ++b->dma_free_hint;
    if (ram && bus_align > b->dma_policy.alignment && ++b->dma_huge_maps <= 8)
        fprintf(stderr, "BRIDGE_DMA_MAP_2M host=%p bytes=%" PRIu64 " bus=0x%" PRIx64 " request=%p+%lu\n",
                (void *)start, bytes, coverage.bus_address, vaddr, size);
    if (++b->dma_maps <= 12)
        fprintf(stderr, "BRIDGE_DMA_MAP host=%p bytes=%" PRIu64 " bus=0x%" PRIx64 " ram_chunk=%d\n",
                (void *)start, bytes, coverage.bus_address, ram);
    return coverage.bus_address + (address - start);
}

static void pci_unmap_page(struct lkl_pci_dev *dev, unsigned long long bus, unsigned long size)
{
    if (dev != &pci_device || !size || !bus) return;
    lkl_openpci_bridge *b = dev->bridge;
    if (b->dma_window && bus >= b->dma_window_bus &&
        bus - b->dma_window_bus <= b->dma_window_bytes &&
        size <= b->dma_window_bytes - (bus - b->dma_window_bus)) return;
    for (size_t i = 0; i < b->dma_capacity; ++i) {
        lkl_openpci_dma_region *region = &b->dma_regions[i];
        if (!region->buffer || region->retire_pending || bus < region->bus_base ||
            bus - region->bus_base > region->bytes ||
            size > region->bytes - (bus - region->bus_base)) continue;
        if (!region->references) { first_error(b, "DMA.unmap_refcount", OPCI_E_PROTOCOL); return; }
        if (--region->references) return;
        if (region->lazy) {
            ++b->dma_lazy_kept;
            region->idle_since_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            return;
        }
        opci_status status = opci_dma_unregister(&region->buffer);
        if (status != OPCI_OK) {
            region->retire_pending = true;
            b->dma_frozen = true;
            first_error(b, "DMA.unregister", status);
            retain_import(b);
        }
        clear_region(b, region);
        return;
    }
    first_error(b, "DMA.unmap_unknown", OPCI_E_NOT_FOUND);
}

static void *bridge_ioremap(long address, int size)
{
    lkl_openpci_bridge *b = active;
    if (b && size > 0) for (unsigned i = 0; i < 6; ++i) {
        uint64_t base = fake_base(i), at = (uint64_t)address;
        if (b->mapped_bar[i]) {
            uintptr_t mapped = b->bar_cpu[i];
            uint64_t length = b->bar_cpu_bytes[i];
            if (at >= mapped && at - mapped <= length &&
                (uint64_t)size <= length - (at - mapped))
                return (void *)(uintptr_t)at;
            if (at >= base && at - base <= length &&
                (uint64_t)size <= length - (at - base))
                return (void *)(mapped + (uintptr_t)(at - base));
        }
        if (b->present[i] && at >= base && at - base <= b->bars[i].size &&
            (uint64_t)size <= b->bars[i].size - (at - base))
            return (void *)(uintptr_t)at;
    }
    return b && b->old_ioremap ? b->old_ioremap(address, size) : NULL;
}

static int bridge_iomem_access(const volatile void *address, void *val, int size, int write)
{
    lkl_openpci_bridge *b = active;
    uint64_t at = (uint64_t)(uintptr_t)address;
    if (b && val && (size == 1 || size == 2 || size == 4 || size == 8))
        for (unsigned i = 0; i < 6; ++i) {
            uint64_t base = fake_base(i);
            uint64_t offset = at >= base ? at - base : UINT64_MAX;
            if (b->mapped_bar[i]) {
                uintptr_t mapped = b->bar_cpu[i];
                uint64_t length = b->bar_cpu_bytes[i];
                if (at >= mapped && at - mapped <= length) offset = at - mapped;
                if (offset <= length && (uint64_t)size <= length - offset) {
                    volatile uint8_t *p = (volatile uint8_t *)(mapped + (uintptr_t)offset);
                    uint64_t word = 0;
                    if (write) memcpy(&word, val, (size_t)size);
                    if (size > 1 && ((uintptr_t)p & (uintptr_t)(size - 1))) return -1;
                    atomic_thread_fence(memory_order_seq_cst);
                    if (write) {
                        switch (size) {
                        case 1: *(volatile uint8_t *)p = (uint8_t)word; break;
                        case 2: *(volatile uint16_t *)p = (uint16_t)word; break;
                        case 4: *(volatile uint32_t *)p = (uint32_t)word; break;
                        case 8: *(volatile uint64_t *)p = word; break;
                        }
                    } else {
                        switch (size) {
                        case 1: word = *(volatile uint8_t *)p; break;
                        case 2: word = *(volatile uint16_t *)p; break;
                        case 4: word = *(volatile uint32_t *)p; break;
                        case 8: word = *(volatile uint64_t *)p; break;
                        }
                        memcpy(val, &word, (size_t)size);
                    }
                    atomic_thread_fence(memory_order_seq_cst);
                    return 0;
                }
            }
            if (!b->present[i] || offset > b->bars[i].size ||
                (uint64_t)size > b->bars[i].size - offset) continue;
            uint64_t word = 0;
            if (write) memcpy(&word, val, (size_t)size);
            opci_status status = write ?
                opci_mmio_write(b->device, b->bars[i].memory_index, offset, (uint32_t)size, word) :
                opci_mmio_read(b->device, b->bars[i].memory_index, offset, (uint32_t)size, &word);
            if (status != OPCI_OK) { first_error(b, write ? "BAR.mmio_write" : "BAR.mmio_read", status); return -1; }
            if (!write) memcpy(val, &word, (size_t)size);
            return 0;
        }
    /* LKL's own iomem cookies (register_iomem) live below 4 GiB. */
    if (at < (UINT64_C(1) << 32))
        return b && b->old_iomem_access ? b->old_iomem_access(address, val, size, write) : -1;
    /* Linux's I/O accessors used on ordinary kernel memory: amdgpu writes
     * GART PTEs with writeq into a job's IB (system RAM) when it maps a GTT
     * transfer window. On real hardware that is a plain store; LKL routes
     * every accessor here, so perform it as one instead of dropping it. */
    if (!val || (size != 1 && size != 2 && size != 4 && size != 8)) return -1;
    {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)at;
        uint64_t word = 0;
        if (write) memcpy(&word, val, (size_t)size);
        atomic_thread_fence(memory_order_seq_cst);
        if ((uintptr_t)p & (uintptr_t)(size - 1)) {
            if (write) memcpy((void *)(uintptr_t)p, &word, (size_t)size);
            else memcpy(&word, (const void *)(uintptr_t)p, (size_t)size);
        } else if (write) {
            switch (size) {
            case 1: *(volatile uint8_t *)p = (uint8_t)word; break;
            case 2: *(volatile uint16_t *)p = (uint16_t)word; break;
            case 4: *(volatile uint32_t *)p = (uint32_t)word; break;
            case 8: *(volatile uint64_t *)p = word; break;
            }
        } else {
            switch (size) {
            case 1: word = *(volatile uint8_t *)p; break;
            case 2: word = *(volatile uint16_t *)p; break;
            case 4: word = *(volatile uint32_t *)p; break;
            case 8: word = *(volatile uint64_t *)p; break;
            }
        }
        atomic_thread_fence(memory_order_seq_cst);
        if (!write) memcpy(val, &word, (size_t)size);
    }
    return 0;
}

static struct lkl_dev_pci_ops pci_ops = {
    .add = pci_add,
    .remove = pci_remove,
    .irq_init = pci_irq_init,
    .read = pci_read,
    .write = pci_write,
    .resource_alloc = pci_resource_alloc,
    .map_page = pci_map_page,
    .unmap_page = pci_unmap_page,
};

int lkl_openpci_bridge_install(lkl_openpci_bridge *b, opci_device *device, const ready_dma_policy *policy)
{
    if (!b || !device || !policy || active) return -1;
    memset(b, 0, sizeof(*b));
    if (pthread_mutex_init(&b->lock, NULL) != 0) return -1;
    b->device = device;
    b->dma_policy = *policy;
    atomic_init(&b->dma_frozen, false);
    msi_shadow_init(b);
    ext_caps_init(b);
    b->direct_bar = getenv("OPENPCI_NATIVE_BAR") &&
        strcmp(getenv("OPENPCI_NATIVE_BAR"), "1") == 0;
    for (unsigned i = 0; i < 6; ++i) {
        opci_status status = opci_config_read(device, 0x10 + i * 4, 4, &b->raw_bar[i]);
        if (status != OPCI_OK) { first_error(b, "PCI.raw_BAR_read", status); return -1; }
        status = opci_bar_info_get(device, i, &b->bars[i]);
        if (status == OPCI_E_NOT_FOUND) continue;
        if (status != OPCI_OK) { first_error(b, "PCI.BAR_info", status); return -1; }
        if ((b->bars[i].type & 1u) || (b->raw_bar[i] & 1u)) {
            /* I/O port BAR: there is no port I/O here (LKL, and no I/O space
             * on Apple silicon's PCIe). Linux sees an unimplemented BAR, as
             * on hosts without I/O space; drivers use MMIO. */
            b->raw_bar[i] = 0;
            printf("bridge_raw_bar=%u io_port_hidden size=%" PRIu64 "\n", i, b->bars[i].size);
            continue;
        }
        b->present[i] = true;
        fake_bar_32[i] = (b->raw_bar[i] & 0x6) != 0x4;
        uint64_t mask = ~(b->bars[i].size - 1);
        b->mask_bar[i] = (uint32_t)(mask & ~UINT64_C(0xf)) | (b->raw_bar[i] & 0xf);
        b->assigned_bar[i] = (uint32_t)fake_base(i) | (b->raw_bar[i] & 0xf);
        if ((b->raw_bar[i] & 0x6) == 0x4 && i + 1 < 6) {
            b->mask_bar[i + 1] = (uint32_t)(mask >> 32);
            b->assigned_bar[i + 1] = (uint32_t)(fake_base(i) >> 32);
        }
        printf("bridge_raw_bar=%u raw=0x%08x size=%" PRIu64 " type=%u\n",
               i, b->raw_bar[i], b->bars[i].size, b->bars[i].type);
    }
    opci_status status = opci_config_read(device, 0x30, 4, &b->raw_rom);
    if (status != OPCI_OK) { first_error(b, "PCI.raw_ROM_read", status); return -1; }
    const uint64_t regions = opci_max_dma_regions(device);
    b->dma_capacity = regions < 4096 ? (size_t)regions : 4096;
    b->host_page = (size_t)sysconf(_SC_PAGESIZE);
    if (!b->dma_capacity || !b->host_page ||
        (b->host_page & (b->host_page - 1))) return -1;
    b->dma_regions = calloc(b->dma_capacity, sizeof(*b->dma_regions));
    if (!b->dma_regions) return -1;
    b->dma_index_count = (policy->ram + DMA_CHUNK - 1) / DMA_CHUNK;
    b->dma_index = calloc(b->dma_index_count, sizeof(*b->dma_index));
    if (!b->dma_index) { free(b->dma_regions); b->dma_regions = NULL; return -1; }
    b->next_iova = UINT64_C(0x10000000);
    atomic_init(&b->probe_started, false);
    atomic_init(&b->irq_forwarding, false);
    atomic_init(&b->bar_memset_calls, 0);
    atomic_init(&b->bar_memcpy_calls, 0);
    printf("bridge_dma_regions=%zu budget=%" PRIu64 " host_page=%zu\n",
           b->dma_capacity, opci_max_dma_bytes(device), b->host_page);
    b->old_ioremap = lkl_host_ops.ioremap;
    b->old_iomem_access = lkl_host_ops.iomem_access;
    b->old_memset = lkl_host_ops.memset;
    b->old_memcpy = lkl_host_ops.memcpy;
    b->old_memmove = lkl_host_ops.memmove;
    active = b;
    lkl_host_ops.pci_ops = &pci_ops;
    lkl_host_ops.ioremap = bridge_ioremap;
    lkl_host_ops.iomem_access = bridge_iomem_access;
    lkl_host_ops.memset = lkl_host_safe_memset;
    lkl_host_ops.memcpy = lkl_host_safe_memcpy;
    lkl_host_ops.memmove = lkl_host_safe_memmove;
    return 0;
}

int lkl_openpci_bridge_start_probe(lkl_openpci_bridge *b)
{
    if (!b || active != b || !b->irq || b->irq_vectors == 0) return -1;
    if (atomic_load(&b->irq_forwarding)) return 0; /* armed at attach */
    atomic_store(&b->probe_started, true);
    atomic_store(&b->irq_forwarding, true);
    uint64_t mask[OPCI_IRQ_WORDS] = {1, 0, 0, 0};
    opci_status status = opci_irq_set_mask(b->irq, mask);
    if (status != OPCI_OK) {
        atomic_store(&b->irq_forwarding, false);
        first_error(b, "IRQ.mask_probe", status);
        return -1;
    }
    printf("bridge_probe_irq_armed=1 vector_count=%u\n", b->irq_vectors);
    const char *poll = getenv("OPENPCI_IRQ_POLL_US");
    const long interval = poll ? strtol(poll, NULL, 10) : 0;
    if (interval > 0 && !irq_poll_timer) {
        irq_poll_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_source_set_timer(irq_poll_timer, dispatch_time(DISPATCH_TIME_NOW, interval * 1000),
                                  (uint64_t)interval * 1000, (uint64_t)interval * 100);
        dispatch_source_set_event_handler(irq_poll_timer, ^{
            lkl_openpci_bridge *current = active;
            atomic_fetch_add(&irq_inflight, 1);
            if (current && atomic_load(&current->irq_forwarding)) {
                atomic_fetch_add(&irq_polls, 1);
                (void)lkl_trigger_irq(current->linux_irq);
            }
            atomic_fetch_sub(&irq_inflight, 1);
        });
        dispatch_resume(irq_poll_timer);
        printf("bridge_irq_poll_us=%ld\n", interval);
    }
    return 0;
}

int lkl_openpci_bridge_attach(lkl_openpci_bridge *b)
{
    if (!b || active != b || !b->defer_add) return -1;
    b->add_allowed = true;
    b->arm_on_irq_init = true;
    long fd = lkl_sys_open("/sys/bus/platform/drivers_probe", LKL_O_WRONLY, 0);
    if (fd < 0) { fprintf(stderr, "bridge_attach drivers_probe open=%ld\n", fd); return -1; }
    long written = lkl_sys_write((unsigned)fd, "lkl_pci", 7);
    (void)lkl_sys_close((unsigned)fd);
    printf("bridge_attach drivers_probe=%ld irq_armed=%d\n", written, atomic_load(&b->irq_forwarding));
    /* The platform probe failing leaves no device; report it as such. */
    long dir = lkl_sys_open("/sys/bus/pci/devices/0000:00:00.0", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (dir < 0) return -1;
    (void)lkl_sys_close((unsigned)dir);
    return 0;
}

int lkl_openpci_bridge_uninstall(lkl_openpci_bridge *b)
{
    if (!b || active != b) return -1;
    atomic_store(&b->irq_forwarding, false);
    if (b->irq) {
        ready_driver_unpin(b->irq);
        opci_status status = OPCI_E_UNSAFE;
        for (int attempt = 0; attempt < 5 && b->irq; ++attempt) {
            status = opci_irq_close(&b->irq);
            if (status != OPCI_OK) sleep(1);
        }
        if (b->irq) { first_error(b, "IRQ.close", status); return -1; }
    }
    fprintf(stderr, "BRIDGE_DMA_DYNAMIC_STATS dynamic=%d chunk_maps=%" PRIu64 " chunk_hits=%" PRIu64
            " lazy_kept=%" PRIu64 " evictions=%" PRIu64 " refusals=%" PRIu64 " realigns=%" PRIu64 " huge_maps=%" PRIu64 " maps_total=%" PRIu64
            " narrow=%" PRIu64 " returned=%" PRIu64 " returned_bytes=%" PRIu64 "\n",
            b->dynamic_dma, b->dma_chunk_maps, b->dma_chunk_hits, b->dma_lazy_kept, b->dma_evictions,
            b->dma_refusals, b->dma_realigns, b->dma_huge_maps, b->dma_maps, b->dma_narrow, b->trim_count,
            b->trimmed_bytes);
    for (size_t i = 0; i < b->dma_capacity; ++i) {
        lkl_openpci_dma_region *region = &b->dma_regions[i];
        if (!region->buffer) continue;
        if (region->references && b->dynamic_dma) {
            /* The warm FLR release retires dynamic regions with the window. */
            fprintf(stderr, "BRIDGE_DMA_LEFT_TO_RELEASE bus=0x%" PRIx64 " refs=%u\n",
                    region->bus_base, region->references);
            continue;
        }
        if (region->references) {
            fprintf(stderr, "BRIDGE_DMA_STILL_REFERENCED bus=0x%" PRIx64
                    " refs=%u\n", region->bus_base, region->references);
            return -1;
        }
        if (region->retire_pending || b->dma_frozen) return -1;
        opci_status status = opci_dma_unregister(&region->buffer);
        if (status != OPCI_OK) {
            b->dma_frozen = true;
            region->retire_pending = true;
            first_error(b, "DMA.cleanup", status);
            return -1;
        }
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (!b->mapped_bar[i]) continue;
        /* Drop the aligned alias first: retirement requires no extra views. */
        if (b->bar_cpu[i] && b->bar_cpu[i] != (uintptr_t)opci_mapping_address(b->mapped_bar[i]))
            (void)mach_vm_deallocate(mach_task_self(), b->bar_cpu[i], b->bar_cpu_bytes[i]);
        b->bar_cpu[i] = 0;
        b->bar_cpu_bytes[i] = 0;
        opci_status status = opci_bar_unmap(&b->mapped_bar[i]);
        if (status != OPCI_OK) { first_error(b, "BAR.direct_unmap", status); return -1; }
    }
    if (irq_poll_timer) {
        dispatch_source_cancel(irq_poll_timer);
        dispatch_release(irq_poll_timer);
        irq_poll_timer = NULL;
    }
    printf("bridge_irq callbacks=%lu triggers=%lu while_disarmed=%lu polls=%lu\n", atomic_load(&irq_callbacks),
           atomic_load(&irq_triggers), atomic_load(&irq_while_disarmed), atomic_load(&irq_polls));
    printf("bridge_bar_memset_calls=%lu bar_memcpy_calls=%lu\n",
           atomic_load(&b->bar_memset_calls), atomic_load(&b->bar_memcpy_calls));
    lkl_host_ops.pci_ops = NULL;
    lkl_host_ops.ioremap = b->old_ioremap;
    lkl_host_ops.iomem_access = b->old_iomem_access;
    lkl_host_ops.memset = b->old_memset;
    lkl_host_ops.memcpy = b->old_memcpy;
    lkl_host_ops.memmove = b->old_memmove;
    active = NULL;
    pthread_mutex_destroy(&b->lock);
    return 0;
}

void lkl_openpci_bridge_dispose_records(lkl_openpci_bridge *b)
{
    if (b->dma_window || b->dma_frozen || !b->dma_regions) return;
    /* Successful group release detaches live records. Unregister now
     * only drops their owner-side wrappers, without a second DEXT call. */
    for (size_t i = 0; i < b->dma_capacity; ++i)
        if (b->dma_regions[i].buffer &&
            opci_dma_unregister(&b->dma_regions[i].buffer) != OPCI_OK) return;
    ready_driver_unpin(b->dma_regions);
    free(b->dma_index);
    b->dma_index = NULL;
    free(b->dma_regions);
    b->dma_regions = NULL;
    b->dma_capacity = 0;
}
