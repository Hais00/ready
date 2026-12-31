/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#ifndef READY_SHARED_LKL_LAB
#error No physical GPU is permitted in this build
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Owner-private types. A worker is bound to the same LKL task for its
 * entire lifetime. Call open first on a freshly created Darwin thread. */
enum { RK_PAGE = 65536, RK_WAIT_MS = 5000 };
typedef struct {
    int pid, uid, render, exporter;
    unsigned ioctls, imported, releases, created, waits, timeouts;
    uint64_t copied;
} RKRender;

typedef struct {
    int storage, dma, sync, event;
    struct RKPage *backing;
    unsigned handle, writer;
    uint8_t *mapping;
    bool writable, posted, cpu_write, filled;
} RKBuffer;

int rk_open(RKRender *worker);
int rk_close(RKRender *worker);
int rk_create(RKRender *worker, RKBuffer *out);
int rk_import(RKRender *worker, const RKRender *grantor, const RKBuffer *grant, RKBuffer *out);
int rk_release(RKRender *worker, RKBuffer *b);
int rk_begin_write(RKRender *worker, RKBuffer *b);
int rk_wait_sync(RKRender *worker, const RKBuffer *b, unsigned ms);
int rk_signal(RKRender *worker, RKBuffer *b);
int rk_wait_event(RKRender *worker, const RKBuffer *b, unsigned ms);
int rk_post_event(RKBuffer *b);
int rk_copy(RKRender *worker, RKBuffer *b, size_t offset, void *local, size_t count, bool write);
int rk_check_backing(const RKBuffer *b, size_t offset, const void *local, size_t count);
struct RKPage *rk_retain_page(struct RKPage *page);
int rk_release_page(struct RKPage *page);
