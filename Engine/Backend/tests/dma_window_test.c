/* SPDX-License-Identifier: GPL-3.0-only */
#include "ready_dma_window.h"
#include <assert.h>
#include <stdio.h>

struct opci_buffer { bool live; };
struct opci_device {
    uint64_t base, pad;
    unsigned registrations;
    bool fixed, refuse;
    opci_buffer window, spacer;
};

static const uint64_t key = 0x10000000;
static const uint64_t bytes = 128u << 20;
static uint64_t page;

opci_status opci_dma_register(opci_device *d, uint64_t id, void *host, uint64_t size,
                              opci_buffer **out, opci_dma_coverage *coverage)
{
    assert(host && !*out);
    ++d->registrations;
    *coverage = (opci_dma_coverage){.covered_bytes = size, .complete = true};
    if (id == key) {
        assert(size == bytes && !d->window.live);
        *out = &d->window;
        coverage->bus_address = d->base;
        if (d->spacer.live && !d->fixed) coverage->bus_address += d->pad + page;
    } else {
        assert(id == key + bytes && !d->window.live && !d->spacer.live);
        assert(size && size % page == 0 && size <= 65536);
        if (d->refuse) return OPCI_E_CAPACITY;
        d->pad = size;
        *out = &d->spacer;
    }
    (*out)->live = true;
    return OPCI_OK;
}

opci_status opci_dma_unregister(opci_buffer **buffer)
{
    assert(*buffer && (*buffer)->live);
    (*buffer)->live = false;
    *buffer = NULL;
    return OPCI_OK;
}

static void check(opci_device d, opci_status expected)
{
    opci_buffer *window = NULL;
    opci_dma_coverage coverage = {0};
    void *ram = (void *)(uintptr_t)0x7080000000;
    assert(ready_register_dma_window(&d, key, ram, bytes, page, &window, &coverage) == expected);
    assert(!d.spacer.live && d.registrations <= 1 + 2 * (65536 / page));
    if (expected == OPCI_OK) {
        assert(window && d.window.live && !(coverage.bus_address % 65536));
        if (d.base == 0x80000000) assert(d.registrations == 1);
        if (d.base == page) assert(coverage.bus_address == 65536);
    }
    if (window) assert(opci_dma_unregister(&window) == OPCI_OK);
    assert(!d.window.live);
}

int main(void)
{
    for (page = 4096; page <= 65536; page *= 4) {
        check((opci_device){.base = 0x80000000}, OPCI_OK);
        for (unsigned n = 1; n * page < 65536; ++n)
            check((opci_device){.base = n * page}, OPCI_OK);
        if (page < 65536) {
            check((opci_device){.base = page, .fixed = true}, OPCI_E_UNSAFE);
            check((opci_device){.base = page, .refuse = true}, OPCI_E_CAPACITY);
        }
    }
    puts("Passed DMA window alignment, refusal and cleanup");
}
