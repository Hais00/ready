/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Pictures of a program that are not for the monitor but for the library, which draws
 * them into its own: a web page. The program makes up to three images of its own and
 * shows one at a time. The library names the stream by its token, which the program
 * gave to Ready, and reads the newest. Nobody waits for the other: the answer to a
 * show is which images are in use, and until the next show that can only become less.
 *
 * The files of the images stay open in the program's own Linux task. They are closed
 * there, by the program's own calls, and never while the library fetches one. */
#pragma once
#include "Scanout.h"
#include "ReadyPagePort.h"

enum { RK_PAGE_IMAGES = READY_PAGE_IMAGES, RK_PAGE_STREAMS = 16, RK_PAGE_STREAMS_EACH = 4,
       RK_PAGE_FORMAT = 0x34325241, /* AR24: BGRA8 */
       RK_PAGE_HDR = 0x30334241, /* AB30: A2B10G10R10, BT.2020 PQ */
       RK_PAGE_SDR10 = 0x53334241 /* AB3S: identical storage, BT.2020 with sRGB transfer */ };

typedef struct RKPages RKPages;

RKPages *rk_pages_create(RKScanoutForget forget, void *context);
void rk_pages_destroy(RKPages *pages); /* every session has ended */

/* `who` is the calling session: only it has its streams, and what it reads. */
int rk_page_open(RKPages *pages, const void *who, uint64_t *token);
int rk_page_open_hdr(RKPages *pages, const void *who, uint64_t *token);
int rk_page_open_sdr10(RKPages *pages, const void *who, uint64_t *token);
/* From here on the files belong to the stream, unless it fails. */
int rk_page_add(RKPages *pages, const void *who, uint64_t token, const RKScanoutImage *image, const RKScanoutFiles *files, uint32_t *buffer);
/* What was drawn is complete. `busy` has bit n - 1 for image n: the newest and the one that is read. */
int rk_page_show(RKPages *pages, const void *who, uint64_t token, uint32_t buffer, uint32_t *busy);
int rk_page_close(RKPages *pages, const void *who, uint64_t token);

/* The library only, any other rank gets -13. The first that takes from a stream is its
 * reader. -116: the stream has ended, -11: nothing was shown yet. */
int rk_page_take(RKPages *pages, const void *who, unsigned rank, uint64_t token, ReadyPagePicture *picture);
int rk_page_lend(RKPages *pages, const void *who, unsigned rank, uint64_t token, uint32_t buffer, unsigned form,
                 RKScanoutFetch fetch, void *context, RKScanoutImage *description);
int rk_page_leave(RKPages *pages, const void *who, unsigned rank, uint64_t token);

/* The session is over: its streams end, and it reads nothing any more. */
void rk_page_end(RKPages *pages, const void *who);
