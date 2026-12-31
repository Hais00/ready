/* SPDX-License-Identifier: GPL-3.0-only
 * Exercise the real transport state machine with Ready's built-in simulation.
 * The only identifier passed to opci_open is the reserved simulator ID.
 * No IOKit discovery, hardware configuration or actual memory allocation. */
#define READY_DMA_LAB 1
#include "../src/ready_openpci.c"
#include "../src/ready_dma_leases.inc"
#include "../src/ready_dma_window.h"
#include <assert.h>

int main(int argc, char **argv)
{
    assert(argc == 2 && !setenv("READY_OPENPCI_SIM", argv[1], 1));
    const struct sim_profile *profile = sim_profile_selected();
    assert(profile);
    opci_device_info info = sim_info(profile);
    opci_device *d = NULL;
    assert(info.registry_id == SIM_REGISTRY_ID);
    assert(opci_open(&info, &d) == OPCI_OK && opci_simulated(d));
    const uint64_t generation = opci_generation(d);
    assert(opci_claim(d) == OPCI_OK && opci_claim(d) == OPCI_E_BUSY);
    /* A distinct client object must fail locally before another Claim. */
    opci_device *other = NULL;
    assert(opci_open(&info, &other) == OPCI_OK && opci_simulated(other));
    assert(opci_claim(other) == OPCI_E_BUSY);
    opci_error why;
    opci_last_error(other, &why);
    assert(!strcmp(why.operation, "Claim.state") && !why.native_code);
    assert(opci_close(&other) == OPCI_OK);
    ready_dma_policy policy;
    assert(ready_dma_configure(&policy));
    const uint64_t cap = ready_dma_limit(opci_max_dma_bytes(d), policy.budget);
    assert(opci_set_dma_budget(d, cap) == OPCI_OK);
    opci_buffer *window = NULL;
    opci_dma_coverage coverage;
    assert(ready_register_dma_window(d, 0x10000000, (void *)UINT64_C(0x7080000000),
        policy.window, getpagesize(), &window, &coverage) == OPCI_OK);
    assert(opci_dma_enable_dynamic(d, window) == OPCI_OK);
    const uint64_t bytes = 2 * READY_DMA_MIB;
    ready_dma_owner owner = {.device=d, .clients=8};
    ready_dma_ticket tickets[8];
    uint64_t fences[8];
    for (unsigned i = 0; i < 8; ++i) {
        assert(dma_lease_new(&owner, i + 1, 0x20000000 + i * bytes,
               (void *)(UINT64_C(0x7090000000) + i * bytes), bytes, tickets + i) == OPCI_OK);
        assert(dma_change(&owner, tickets[i], i + 1, DMA_SUBMIT, 0, fences + i));
        assert(dma_change(&owner, tickets[i], i + 1, DMA_DISCONNECT, 0, NULL));
    }
    opci_dma_stats stats;
    assert(opci_dma_snapshot(d, &stats) == OPCI_OK && stats.slots == 9 &&
           sim_dma_bytes(d->sim) == stats.useful && d->sim->region_count == stats.slots);
    assert(!pthread_mutex_lock(&d->lock));
    assert(ready_linux_gpu_dma_status_v1(&stats, sizeof(stats)) == OPCI_E_BUSY);
    assert(!pthread_mutex_unlock(&d->lock));
    assert(ready_linux_gpu_dma_status_v1(&stats, sizeof(stats)) == OPCI_OK && !stats.fault && stats.slots == 9);
    assert(opci_release(d) == OPCI_E_BUSY && d->sim->claimed);
    assert(opci_warm_release_flr(d, &window) == OPCI_E_BUSY && window && d->sim->claimed);
    for (unsigned i = 0; i < 8; ++i)
        assert(dma_change(&owner, tickets[i], i + 1, DMA_COMPLETE, fences[i], NULL));
    assert(opci_dma_snapshot(d, &stats) == OPCI_OK && stats.slots == 1 && !stats.uncertain);
    uint32_t command = 0;
    assert(opci_config_read(d, 4, 2, &command) == OPCI_OK && !(command & 4));
    assert(opci_warm_release_flr(d, &window) == OPCI_OK && !window);
    assert(!d->sim->claimed && !d->sim->quarantined && !d->sim->region_count && d->sim->generation > generation);
    assert(opci_dma_snapshot(d, &stats) == OPCI_OK && !stats.slots && !stats.charged && !stats.uncertain);
    printf("SESSION vendor=%u device=%u claims=1 releases=1 peak=%llu limit=%llu reserve=%llu margin=%llu "
           "regions_retired=%llu residual=%llu uncertain=%llu\n", profile->vendor, profile->device, stats.peak,
           stats.limit, stats.reserve, stats.limit - stats.reserve - stats.peak, stats.retired, stats.charged,
           stats.uncertain);
    assert(opci_close(&d) == OPCI_OK && !d);
    assert(ready_linux_gpu_dma_status_v1(&stats, sizeof(stats)) == OPCI_E_NOT_CLAIMED);
}
