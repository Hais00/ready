/* SPDX-License-Identifier: MIT */
#ifndef READY_DMA_WINDOW_H
#define READY_DMA_WINDOW_H

#include "ready_openpci.h"
#include <sys/mman.h>
#include <unistd.h>

/* LKL uses 64 KiB pages. A DART with a zero-based aperture can put the
 * first region at +16 KiB. The fixed window, just like a dynamic chunk,
 * must preserve every page offset, not just the macOS host page offset.
 * Before enabling DMA, try a short temporary registration to move the
 * allocator past that gap. Only use actual bus addresses returned by the
 * DEXT. Never round a DMA address or expose memory outside the allocation. */
static opci_status ready_register_dma_window(opci_device *device, uint64_t key, void *ram,
    uint64_t bytes, uint64_t page, opci_buffer **window, opci_dma_coverage *coverage)
{
    const uint64_t alignment = 65536;
    if (!device || !ram || !window || *window || !coverage || !bytes ||
        key > UINT64_MAX - bytes || (uintptr_t)ram > UINTPTR_MAX - bytes ||
        page < 4096 || page > alignment || (page & (page - 1))) return OPCI_E_ARGUMENT;
    opci_status status = opci_dma_register(device, key, ram, bytes, window, coverage);
    if (status != OPCI_OK) return status;
    if (!coverage->complete || !*window || coverage->covered_bytes != bytes) return OPCI_E_COVERAGE;
    if (!((coverage->bus_address - (uintptr_t)ram) & (alignment - 1))) return OPCI_OK;
    if (key + bytes > UINT64_MAX - alignment) return OPCI_E_BOUNDS;

    for (uint64_t pad = page; pad <= alignment; pad += page) {
        status = opci_dma_unregister(window);
        if (status != OPCI_OK) return status;
        void *storage = mmap(NULL, pad, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (storage == MAP_FAILED) return OPCI_E_MEMORY;
        opci_buffer *temporary = NULL;
        opci_dma_coverage scratch = {0};
        status = opci_dma_register(device, key + bytes, storage, pad, &temporary, &scratch);
        if (status == OPCI_OK && scratch.complete && scratch.covered_bytes == pad && temporary)
            status = opci_dma_register(device, key, ram, bytes, window, coverage);
        else if (status == OPCI_OK) status = OPCI_E_COVERAGE;

        /* The dynamic protocol accepts exactly one live registration.
         * Keep uncertain backing mapped, even on an aborted acquisition. */
        if (temporary && opci_dma_unregister(&temporary) != OPCI_OK) return OPCI_E_UNSAFE;
        munmap(storage, pad);
        if (status != OPCI_OK) return status;
        if (!coverage->complete || !*window || coverage->covered_bytes != bytes) return OPCI_E_COVERAGE;
        if (!((coverage->bus_address - (uintptr_t)ram) & (alignment - 1))) return OPCI_OK;
    }
    return OPCI_E_UNSAFE;
}
#endif
