/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "Scanout.h"
#include "ReadyPagePort.h"

/* One dedicated allocation by the calling thread. Zero for offscreen pages. */
void rk_memory_watch(uint64_t scanout_bytes);
bool rk_memory_named(uint64_t bytes, uint32_t *root, uint32_t *memory);

/* Between the two every kernel request of the calling thread is noted on the standard
 * error, also in a quiet run: its name and size, and what became of it. */
void rk_share_note(const char *step);
/* A file of the kernel side by the number this process has for it. */
uint64_t rk_file_name(int fd);
void rk_file_close(int fd);

int rk_monitor_open(ReadyScanoutMode *mode, RKScanoutPage **page);
int rk_monitor_color(ReadyScanoutMode *mode, ReadyDisplayColor *color);
int rk_monitor_hdr(ReadyScanoutMode *mode, bool enable);
int rk_monitor_add(uint32_t epoch, const RKScanoutImage *image, uint32_t *buffer);
int rk_monitor_show(uint32_t epoch, uint32_t buffer, uint64_t serial);
int rk_monitor_compose(bool on);
int rk_monitor_take(ReadyScanoutPicture *picture);
int rk_monitor_watch(ReadyScanoutShown *shown);
int rk_monitor_release(void);
/* A file with the one image in it, which only an import by this process's driver reads. */
int rk_monitor_lend(uint32_t image, unsigned form, RKScanoutImage *description, int *fd);
/* ReadyPagePort. */
int rk_stream_open(uint64_t *stream);
int rk_stream_open_hdr(uint64_t *stream);
int rk_stream_open_sdr10(uint64_t *stream);
int rk_stream_add(uint64_t stream, const RKScanoutImage *image, uint32_t *buffer);
int rk_stream_show(uint64_t stream, uint32_t buffer, uint32_t *busy);
int rk_stream_close(uint64_t stream);
int rk_stream_take(uint64_t stream, ReadyPagePicture *picture);
int rk_stream_lend(uint64_t stream, uint32_t buffer, unsigned form, RKScanoutImage *description, int *fd);
int rk_stream_leave(uint64_t stream);
int rk_monitor_configure(const char *connector, const uint32_t mode[3]);
void rk_monitor_end(RKScanoutPage *page);
