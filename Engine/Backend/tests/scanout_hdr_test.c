/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Exercise library HDR opt-in, independent page formats and SDR restoration
 * on a synthetic KMS output. No DRM access, driver or hardware. */
#include "Pages.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

static bool can_hdr;
static uint32_t packed = READY_COLOR_XR30;
static _Atomic bool fail_next;
static _Atomic unsigned created, dropped;

static int probe(const ReadyKmsOutput *output) { return can_hdr ? 0 : -95; }
static int choose_color(const ReadyKmsOutput *output, ReadyDisplayColor *color, bool *deep, uint32_t *key)
{
    *deep = color->depth > 8;
    *key = 99;
    return 0;
}

static size_t modifiers(void *context, uint32_t format, uint64_t *out, size_t count)
{
    if (format != packed && format != RK_SCANOUT_SDR) return 0;
    if (out && count) out[0] = format == packed ? 42 : 7;
    return 1;
}
static int submit(void *ctx, uint32_t fb, int render, int *flip)
{
    if (atomic_exchange(&fail_next, false)) return -22;
    *flip = 8;
    return 0;
}
static int wait_for(int fence, uint64_t timeout) { assert(fence == 8); return 1; }
static void close_fd(int fence) { assert(fence == 8); }
static int close_framebuffer(void *ctx, uint32_t framebuffer) { ++dropped; return 0; }
static int offer(void *ctx, const ReadyKmsOutput *output, const RKScanoutImage *image, const RKScanoutFiles *from,
                 uint32_t *framebuffer, RKScanoutFiles *kept)
{
    *framebuffer = ++created;
    *kept = *from;
    return 0;
}
static void forget(void *ctx, const RKScanoutFiles *kept) { assert(kept->task == 7); }
static int fetch(void *ctx, int task, int fd) { assert(task == 7 && fd == 9); return 0; }
static const RKScanoutFiles files = {7, {9, -1}};

static void pages(void)
{
    RKPages *p = rk_pages_create(forget, NULL);
    RKScanoutImage sdr = {.width = 320, .height = 240, .fourcc = RK_PAGE_FORMAT};
    RKScanoutImage hdr = sdr;
    hdr.fourcc = RK_PAGE_HDR;
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t token = 0;
        uint32_t buffer, busy;
        RKScanoutImage lent;
        ReadyPagePicture picture;
        assert(!(i == 2 ? rk_page_open_sdr10 : i ? rk_page_open_hdr : rk_page_open)(p, &hdr, &token));
        assert(rk_page_add(p, &hdr, token, i ? &sdr : &hdr, &files, &buffer) == -22);
        assert(!rk_page_add(p, &hdr, token, i ? &hdr : &sdr, &files, &buffer));
        assert(!rk_page_show(p, &hdr, token, buffer, &busy));
        assert(!rk_page_take(p, &sdr, RK_SCANOUT_LIBRARY, token, &picture));
        assert(picture.reserved == (i == 2 ? 0x53334241u : i ? 0x30334241u : 0));
        assert(!rk_page_lend(p, &sdr, RK_SCANOUT_LIBRARY, token, buffer, 0, fetch, NULL, &lent));
        assert(lent.fourcc == (i ? RK_PAGE_HDR : RK_PAGE_FORMAT));
        assert(!rk_page_close(p, &hdr, token));
    }
    rk_pages_destroy(p);
}

static void wide_sdr(unsigned depth, unsigned space)
{
    static RKScanoutPage pages[3];
    RKScanout *s = rk_scanout_create(offer, forget, NULL);
    const ReadyKmsOutput output = {.version = 1, .size = sizeof(output), .width = 640, .height = 480,
        .modifiers = modifiers, .close_framebuffer = close_framebuffer, .submit = submit,
        .wait_fence = wait_for, .close_fd = close_fd};
    rk_scanout_output(s, &output, 60000);
    rk_scanout_color_probe(s, choose_color);
    RKScanoutLease *library = rk_scanout_join(s, RK_SCANOUT_LIBRARY, &pages[0]);
    RKScanoutLease *game = rk_scanout_join(s, RK_SCANOUT_GAME, &pages[1]);
    RKScanoutLease *recorder = rk_scanout_join(s, RK_SCANOUT_RECORDER, &pages[2]);
    assert(library && game && recorder);
    struct RKColorReply reply = {.color = {READY_DISPLAY_COLOR_VERSION, sizeof(ReadyDisplayColor), depth, READY_HDR_OFF, space, 0}};
    assert(!rk_scanout_mode(library, &reply.mode));
    const uint32_t epoch = reply.mode.epoch;
    assert(rk_scanout_color(game, epoch, &reply) == -13);
    assert(rk_scanout_color(recorder, epoch, &reply) == -13);
    assert(rk_scanout_color(library, epoch + 1, &reply) == -116);
    assert(!rk_scanout_color(library, epoch, &reply));
    assert(reply.mode.fourcc == (depth == 8 ? READY_COLOR_XR24 : packed));
    assert(!rk_scanout_hdr_ready(s) && !rk_scanout_sdr10_ready(s));
    RKScanoutImage image = {.width = 640, .height = 480, .pitch = 2560, .fourcc = reply.mode.fourcc};
    uint32_t slot;
    if (depth > 8) {
        RKScanoutImage wrong = image;
        wrong.fourcc = packed == READY_COLOR_XB30 ? READY_COLOR_AR30 : READY_COLOR_XB30;
        assert(rk_scanout_add(library, epoch, &wrong, &files, &slot) == -22);
        assert(rk_scanout_add(game, epoch, &image, &files, &slot) == -22);
    }
    image.spare = 1;
    assert(rk_scanout_add(library, epoch, &image, &files, &slot) == -22);
    image.spare = 0;
    assert(!rk_scanout_add(library, epoch, &image, &files, &slot));
    assert(rk_scanout_color(library, epoch, &reply) == -16);
    const bool wide = space > READY_SPACE_SRGB || depth > 8;
    assert(rk_scanout_hdr_ready(s) == (depth > 8) && rk_scanout_sdr10_ready(s) == wide);
    assert(!rk_scanout_show(library, epoch, slot, 1));
    for (unsigned i = 0; i < 1000 && !pages[0].serial; ++i) usleep(1000);
    assert(pages[0].serial == 1);
    ReadyScanoutShown shown;
    assert(rk_scanout_watch(recorder, &shown) == (wide ? -95 : 0));
    if (!wide) assert(!rk_scanout_release(recorder));
    rk_scanout_leave(recorder);
    rk_scanout_leave(game);
    rk_scanout_leave(library);
    assert(!rk_scanout_hdr_ready(s) && !rk_scanout_sdr10_ready(s));
    rk_scanout_destroy(s);
    assert(created == dropped);
}

int main(void)
{
    pages();
    wide_sdr(8, READY_SPACE_SRGB);
    wide_sdr(8, READY_SPACE_P3);
    wide_sdr(8, READY_SPACE_BT2020);
    const uint32_t formats[] = {READY_COLOR_AB30, READY_COLOR_AR30, READY_COLOR_XB30, READY_COLOR_XR30};
    for (unsigned i = 0; i < 4; ++i) {
        packed = formats[i];
        wide_sdr(10, READY_SPACE_SRGB);
        wide_sdr(12, READY_SPACE_BT2020);
    }
    static RKScanoutPage page[3];
    RKScanout *s = rk_scanout_create(offer, forget, NULL);
    const ReadyKmsOutput output = {.version = 1, .size = sizeof(output), .width = 640, .height = 480,
        .modifiers = modifiers, .close_framebuffer = close_framebuffer, .submit = submit,
        .wait_fence = wait_for, .close_fd = close_fd};
    rk_scanout_output(s, &output, 60000);
    RKScanoutLease *library = rk_scanout_join(s, RK_SCANOUT_LIBRARY, &page[0]);
    RKScanoutLease *game = rk_scanout_join(s, RK_SCANOUT_GAME, &page[1]);
    RKScanoutLease *recorder = rk_scanout_join(s, RK_SCANOUT_RECORDER, &page[2]);
    assert(library && game && recorder);
    ReadyScanoutMode mode;
    assert(!rk_scanout_mode(library, &mode) && mode.fourcc == RK_SCANOUT_SDR && mode.modifiers[0] == 7);
    const uint32_t epoch = mode.epoch;
    assert(rk_scanout_hdr(library, epoch, true, &mode) == -95);
    rk_scanout_hdr_probe(s, probe);
    assert(rk_scanout_hdr(library, epoch, true, &mode) == -95);
    assert(!rk_scanout_hdr_ready(s));
    can_hdr = true;
    assert(rk_scanout_hdr(game, epoch, true, &mode) == -13);
    assert(rk_scanout_hdr(recorder, epoch, true, &mode) == -13);
    assert(rk_scanout_hdr(library, epoch + 1, true, &mode) == -116);
    assert(!rk_scanout_hdr(library, epoch, true, &mode) && mode.fourcc == RK_SCANOUT_HDR && mode.modifiers[0] == 42);
    assert(!rk_scanout_hdr_ready(s));
    assert(!rk_scanout_hdr(library, epoch, false, &mode) && mode.fourcc == RK_SCANOUT_SDR);
    assert(!rk_scanout_hdr(library, epoch, true, &mode));
    assert(!rk_scanout_mode(game, &mode) && mode.fourcc == RK_SCANOUT_SDR);
    RKScanoutImage image = {.width = 640, .height = 480, .pitch = 2560, .fourcc = RK_SCANOUT_HDR};
    uint32_t slot, next;
    assert(rk_scanout_add(game, epoch, &image, &files, &slot) == -22);
    assert(!rk_scanout_add(library, epoch, &image, &files, &slot) && rk_scanout_hdr_ready(s));
    assert(!rk_scanout_add(library, epoch, &image, &files, &next));
    assert(rk_scanout_hdr(library, epoch, false, &mode) == -16);
    assert(!rk_scanout_show(library, epoch, slot, 1));
    for (unsigned i = 0; i < 1000 && !page[0].serial; ++i) usleep(1000);
    assert(page[0].serial == 1);
    ReadyScanoutShown shown;
    assert(rk_scanout_watch(recorder, &shown) == -95);
    fail_next = true;
    assert(!rk_scanout_show(library, epoch, next, 2));
    for (unsigned i = 0; i < 1000 && !rk_scanout_lost(s); ++i) usleep(1000);
    assert(rk_scanout_lost(s) && !rk_scanout_hdr_ready(s));
    rk_scanout_output(s, &output, 60000);
    assert(!rk_scanout_mode(library, &mode) && mode.epoch != epoch && mode.fourcc == RK_SCANOUT_SDR);
    assert(rk_scanout_hdr(library, mode.epoch, true, &mode) == -95);
    image.fourcc = RK_SCANOUT_SDR;
    assert(!rk_scanout_add(game, mode.epoch, &image, &files, &slot));
    assert(!rk_scanout_show(game, mode.epoch, slot, 1));
    for (unsigned i = 0; i < 1000 && !page[1].serial; ++i) usleep(1000);
    assert(page[1].serial == 1);
    assert(!rk_scanout_watch(recorder, &shown) && shown.game);
    assert(!rk_scanout_release(recorder));
    rk_scanout_leave(recorder);
    rk_scanout_leave(game);
    rk_scanout_leave(library);
    rk_scanout_destroy(s);
    assert(created == dropped);
    puts("Passed color negotiation, AB30 and AB3S pages, refused flip, SDR game and recorder");
}
