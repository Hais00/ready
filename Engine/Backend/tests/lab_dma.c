/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One simulated OpenPCI session per offscreen comparison, independent of
 * the number of callers. Only coherent backing explicitly mapped by the
 * CPU stand-in incurs a registration, never the SHM command ring itself. */
#include "lab_dma.h"
#include <assert.h>
#include <IOKit/IOKitLib.h>
/* An accidental change of transport is fatal, not a route to IOKit. */
#define IOConnectCallScalarMethod(...) (abort(), kIOReturnError)
#define IOServiceOpen(...) (abort(), kIOReturnError)
#define READY_DMA_LAB 1
#include "../src/ready_openpci.c"
#include "../src/ready_dma_leases.inc"
#include "../src/ready_dma_window.h"

typedef struct { ready_dma_ticket ticket; uint64_t client; } LabMap;
static ready_dma_owner owner;
static pthread_mutex_t serial = PTHREAD_MUTEX_INITIALIZER;
static opci_buffer *window;
static uint64_t cursor, peak_useful, peak_slots, rejected;

int lab_dma_begin(uint64_t clients)
{
    assert(!owner.device && !window && clients);
    /* Pick one built-in simulation profile for the entire session. */
    assert(!setenv("READY_OPENPCI_SIM", sim_profiles[0].name, 1));
    const opci_device_info info = sim_info(&sim_profiles[0]);
    assert(info.registry_id == SIM_REGISTRY_ID);
    owner = (ready_dma_owner){.clients = clients};
    cursor = UINT64_C(0x20000000);
    rejected = 0;
    assert(opci_open(&info, &owner.device) == OPCI_OK && opci_simulated(owner.device));
    /* The simulated transport is now bound to this device. Never pass a
     * profile selector to a child or the local ICD discovery experiment. */
    assert(!unsetenv("READY_OPENPCI_SIM"));
    assert(opci_claim(owner.device) == OPCI_OK);
    const uint64_t cap = ready_dma_limit(opci_max_dma_bytes(owner.device), 512 * READY_DMA_MIB);
    assert(opci_set_dma_budget(owner.device, cap) == OPCI_OK);
    opci_dma_coverage span = {0};
    /* This token is never dereferenced or sent to real hardware. */
    assert(ready_register_dma_window(owner.device, UINT64_C(0x10000000), (void *)UINT64_C(0x7080000000),
        READY_DMA_WINDOW, getpagesize(), &window, &span) == OPCI_OK);
    assert(opci_dma_enable_dynamic(owner.device, window) == OPCI_OK);
    peak_useful = READY_DMA_WINDOW;
    peak_slots = 1;
    return 0;
}

void *lab_dma_map(uint64_t client, void *aligned, uint64_t bytes)
{
    LabMap *map = calloc(1, sizeof(*map));
    if (!map) return NULL;
    map->client = client;
    pthread_mutex_lock(&serial);
    uint64_t key;
    if (!ready_dma_key(&cursor, bytes, &key) ||
        dma_lease_new(&owner, client, key, aligned, bytes, &map->ticket) != OPCI_OK) {
        assert(!map->ticket.serial); // no unconfirmed DEXT state in this benchmark
        ++rejected;
        free(map);
        map = NULL;
    }
    opci_dma_stats s;
    assert(!opci_dma_snapshot(owner.device, &s) && s.useful == sim_dma_bytes(owner.device->sim));
    if (s.useful > peak_useful) peak_useful = s.useful;
    if (s.slots > peak_slots) peak_slots = s.slots;
    pthread_mutex_unlock(&serial);
    return map;
}

uint64_t lab_dma_key(const void *lease)
{
    const LabMap *map = lease;
    return map ? map->ticket.key : 0;
}

void lab_dma_drop(void *lease)
{
    LabMap *map = lease;
    pthread_mutex_lock(&serial);
    assert(map && dma_change(&owner, map->ticket, map->client, DMA_CLOSE, 0, NULL));
    pthread_mutex_unlock(&serial);
    free(map);
}

void lab_dma_finish(void)
{
    opci_dma_stats s;
    assert(owner.device && !opci_dma_snapshot(owner.device, &s));
    assert(!s.uncertain && s.slots == 1 && s.useful == READY_DMA_WINDOW);
    assert(opci_warm_release_flr(owner.device, &window) == OPCI_OK);
    assert(!opci_dma_snapshot(owner.device, &s) && !s.charged && !s.slots && !s.uncertain);
    assert(!owner.device->sim->region_count && !owner.device->sim->claimed && !owner.device->sim->quarantined);
    assert(!opci_close(&owner.device));
    fprintf(stderr, "LAB_DMA limit=%llu reserve=%llu useful=%llu peak=%llu margin=%llu slots=%llu "
            "refused=%llu retired=%llu residual=%llu uncertain=%llu claims=1 releases=1\n",
            s.limit, s.reserve, peak_useful, s.peak, s.limit - s.reserve - s.peak, peak_slots,
            rejected, s.retired, s.charged, s.uncertain);
}
