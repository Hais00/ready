/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The scanout broker's rules, with a monitor that only counts. No kernel. The
 * second half runs two games, a library, a recorder and a display engine at once and
 * reads the pictures without locks: whoever draws into a buffer that another one still
 * reads is found by the thread sanitizer, or by the picture itself. */
#include "Pages.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "SCANOUT_TEST line=%d %s\n", __LINE__, #x); exit(1); } } while (0)
enum { WIDTH = 640, HEIGHT = 480, XRGB = 0x34325258, PATIENCE = 2000000000 };

static _Atomic uint32_t names, open_framebuffers, plane, flips;
static _Atomic int broken;

static size_t modifiers(void *context, uint32_t format, uint64_t *out, size_t room)
{
    if (format != XRGB) return 0;
    if (out && room) *out = 0;
    return 1;
}
static int import_none(void *context, const ReadyKmsImage *image, uint32_t *framebuffer) { return -22; }
/* A kernel that takes its time, until told otherwise. */
static _Atomic bool closing_waits, closing, fetch_waits, fetching;
static void hold(_Atomic bool *waits, _Atomic bool *inside)
{
    if (!*waits) return;
    *inside = true;
    for (int i = 0; *waits; ++i) { CHECK(i < 5000); usleep(1000); }
    *inside = false;
}
static int close_framebuffer(void *context, uint32_t framebuffer) { hold(&closing_waits, &closing); --open_framebuffers; return 0; }
static int submit(void *context, uint32_t framebuffer, int fence, int *flip)
{
    CHECK(framebuffer && fence == -1);
    if (broken) return -19;
    usleep(500);
    plane = framebuffer;
    ++flips;
    *flip = 7;
    return 0;
}
static int wait_fence(int fence, uint64_t ns) { CHECK(fence == 7); usleep(500); return 1; }
static void close_fd(int fd) { CHECK(fd == 7); }
static _Atomic uint32_t files;
static int import(void *context, const ReadyKmsOutput *output, const RKScanoutImage *image, const RKScanoutFiles *from,
                  uint32_t *framebuffer, RKScanoutFiles *kept)
{
    if (from->file[RK_SCANOUT_MEMORY] < 0) return from->file[RK_SCANOUT_MEMORY];
    ++open_framebuffers;
    *framebuffer = ++names;
    if (kept) { *kept = *from; ++files; }
    return 0;
}
static void forget(void *context, const RKScanoutFiles *kept) { CHECK(files); --files; }
static const RKScanoutFiles from = {7, {-1, 0}};

static const ReadyKmsOutput output = {.version = READY_KMS_OUTPUT_VERSION, .size = sizeof(output), .width = WIDTH, .height = HEIGHT,
    .modifiers = modifiers, .import_image = import_none, .close_framebuffer = close_framebuffer, .submit = submit,
    .wait_fence = wait_fence, .close_fd = close_fd};
static const RKScanoutImage image = {.width = WIDTH, .height = HEIGHT, .fourcc = XRGB, .pitch = WIDTH * 4};

static ReadyScanoutState until(RKScanoutPage *page, uint64_t serial)
{
    ReadyScanoutState s;
    for (rk_scanout_read(page, &s); s.serial < serial || s.queued; rk_scanout_read(page, &s)) rk_scanout_sleep(page, s.sequence, PATIENCE);
    return s;
}

static void bounds(void)
{
    const uint64_t linear = (uint64_t)WIDTH * 4 * HEIGHT, tiled = UINT64_C(0x0300000000606014); /* 16 rows of 8, generic kind */
    RKScanoutImage i = image;
    CHECK(rk_scanout_fits(&i, linear) && !rk_scanout_fits(&i, linear - 1));
    i.offset = 64;
    CHECK(!rk_scanout_fits(&i, linear) && rk_scanout_fits(&i, linear + 64));
    i = image;
    i.modifier = tiled;
    const uint64_t rows = (HEIGHT + 127) / 128 * 128; /* the whole last block */
    CHECK(rk_scanout_fits(&i, rows * i.pitch) && !rk_scanout_fits(&i, rows * i.pitch - 1));
    i.modifier = tiled | 1u << 23; /* compressed */
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
    i.modifier = UINT64_C(0x0100000000000001); /* another vendor */
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
    i.modifier = UINT64_C(0x0200000000000001); /* AMD's, without DCC */
    CHECK(rk_scanout_fits(&i, UINT64_MAX));
    i.modifier = UINT64_C(0x0200000000000001) | 1u << 13; /* AMD's, compressed */
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
    i = image;
    i.pitch = WIDTH * 4 - 64;
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
    i.pitch = UINT32_MAX & ~63u;
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
    i = image;
    i.height = UINT32_MAX;
    CHECK(!rk_scanout_fits(&i, UINT64_MAX));
}

static void native_mode(void)
{
    const uint32_t offered[][3] = {{3840, 2160, 60000}, {3840, 2160, 119880}, {1920, 1080, 240000}, {4096, 2160, 60000},
                                   {3840, 2160, 143982}, {3840, 2160, 23976}};
    CHECK(rk_scanout_native_mode(offered, 6) == 4 && rk_scanout_native_mode(offered, 1) == 0);
    CHECK(rk_scanout_native_mode(offered + 2, 4) == 0); /* never another resolution */
}

typedef struct { RKScanoutLease *lease; RKScanoutPage *page; uint32_t epoch, buffers[3]; uint64_t frames; } Program;
static void *busy_program(void *context)
{
    Program *p = context;
    for (uint64_t n = 1; n <= p->frames; ++n) {
        ReadyScanoutState s;
        uint32_t b;
        for (;;) {
            rk_scanout_read(p->page, &s);
            for (b = 0; b < 3 && s.busy & 1u << p->buffers[b]; ++b) {}
            if (b < 3) break;
            rk_scanout_sleep(p->page, s.sequence, PATIENCE);
        }
        CHECK(!rk_scanout_show(p->lease, p->epoch, p->buffers[b], n));
    }
    return NULL;
}

/* The menu over a game, one step at a time. The refresh is 10 ms. */
static int fetched(void *context, int task, int file)
{
    CHECK(files && task == 7);
    *(int *)context = file;
    return 0;
}
static int refuse_mode(void *context, const char *connector, const uint32_t mode[3])
{
    ++*(int *)context;
    return mode[0] == WIDTH ? 0 : -22;
}

static void menu(void)
{
    static _Alignas(16384) unsigned char memory[3][16384];
    RKScanoutPage *shelf = (RKScanoutPage *)memory[0], *page = (RKScanoutPage *)memory[1], *second = (RKScanoutPage *)memory[2];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    rk_scanout_output(broker, &output, 100000);
    RKScanoutLease *library = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, shelf), *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    ReadyScanoutMode mode;
    ReadyScanoutPicture picture;
    ReadyScanoutState s, l;
    RKScanoutImage lent;
    uint32_t b[3], g[3];
    int file = -1, asked = 0;
    CHECK(!rk_scanout_mode(library, &mode) && mode.compositor);
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[i]));
    CHECK(files == 3); /* a recorder may read them, whenever it comes */
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 1));
    until(shelf, 1);
    CHECK(!rk_scanout_mode(game, &mode) && !mode.compositor);
    RKScanoutImage named = image;
    named.root = 5; named.memory = 6; named.file = 9; named.usage = 4; named.bytes = 1 << 20;
    const RKScanoutFiles own = {7, {31, 32}};
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &named, i ? &from : &own, &g[i]));
    CHECK(files == 6);

    /* None of it is for a game. */
    CHECK(rk_scanout_compose(game, true) == -13 && rk_scanout_take(game, &picture) == -13 && !picture.image);
    CHECK(rk_scanout_lend(game, 1, 0, fetched, &file, &lent) == -13 && rk_scanout_configure(game, NULL, mode.modifiers[0] ? NULL : (uint32_t[3]){WIDTH}) == -13);
    CHECK(rk_scanout_take(library, &picture) == -22); /* only while it composes */

    /* Without a picture of the game there is nothing to lend or take. */
    rk_scanout_read(shelf, &l);
    CHECK(!l.game && !l.images[0] && !l.direct && !l.hidden);
    CHECK(!rk_scanout_show(game, mode.epoch, g[0], 101));
    s = until(page, 101);
    rk_scanout_read(shelf, &l);
    CHECK(s.direct && !s.game && !s.images[0] && l.direct && l.game && l.images[0] && l.images[2] && !l.images[3] && l.hidden);

    /* Frames of the game do not wake the library. */
    const uint32_t quiet = l.sequence;
    for (unsigned i = 1; i <= 20; ++i) { CHECK(!rk_scanout_show(game, mode.epoch, g[i % 3], 101 + i)); s = until(page, 101 + i); }
    rk_scanout_read(shelf, &l);
    CHECK(l.sequence == quiet);

    /* Lending: the description without the game's names, both forms, nothing else. */
    CHECK(!rk_scanout_lend(library, l.images[0], RK_SCANOUT_OFFER, fetched, &file, &lent) && file == 31);
    CHECK(!rk_scanout_lend(library, l.images[0], RK_SCANOUT_MEMORY, fetched, &file, &lent) && file == 32);
    CHECK(!lent.root && !lent.memory && !lent.file && lent.usage == 4 && lent.bytes == 1 << 20 && lent.width == WIDTH);
    CHECK(rk_scanout_lend(library, l.images[1], RK_SCANOUT_OFFER, fetched, &file, &lent) == -95);
    CHECK(rk_scanout_lend(library, l.images[2] + 1000, 0, fetched, &file, &lent) == -116 && rk_scanout_lend(library, 0, 0, fetched, &file, &lent) == -22);

    /* Opening. Until the library has a picture of its own the game stays on the plane. */
    CHECK(!rk_scanout_compose(library, true) && !rk_scanout_take(library, &picture));
    CHECK(picture.serial == 121 && picture.image == l.images[g[20 % 3]]);
    rk_scanout_read(page, &s);
    CHECK(s.direct && !s.hidden);
    const uint32_t direct = flips;
    CHECK(!rk_scanout_show(game, mode.epoch, g[0], 122));
    s = until(page, 122);
    CHECK(flips == direct + 1 && s.direct && s.busy & 1u << g[20 % 3]); /* the taken one stays untouched */
    CHECK(rk_scanout_show(game, mode.epoch, g[20 % 3], 123) == -16);
    CHECK(!rk_scanout_show(library, mode.epoch, b[1], 2));
    l = until(shelf, 2);
    rk_scanout_read(page, &s);
    CHECK(!l.direct && !l.hidden && !s.direct && !s.hidden && flips == direct + 2);

    /* Behind it the game keeps one picture per refresh, also when the library stands still. */
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t serial = 122;
    unsigned unthrottled = 0;
    for (unsigned i = 0; i < 20; ++i) {
        uint32_t slot = 0;
        rk_scanout_read(page, &s);
        while (slot < 3 && s.busy & 1u << g[slot]) ++slot;
        CHECK(slot < 3 && !s.queued);
        CHECK(!rk_scanout_show(game, mode.epoch, g[slot], ++serial));
        rk_scanout_read(page, &s);
        unthrottled += !s.queued;
        until(page, serial);
    }
    const double spent = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6;
    CHECK(spent > 170 && unthrottled < 3 && flips == direct + 2);
    rk_scanout_read(shelf, &l);
    const uint32_t seen = l.picture;
    CHECK(!rk_scanout_show(game, mode.epoch, g[0], ++serial) || !rk_scanout_show(game, mode.epoch, g[1], serial) ||
          !rk_scanout_show(game, mode.epoch, g[2], serial));
    until(page, serial);
    rk_scanout_read(shelf, &l);
    CHECK(l.picture != seen); /* this is what wakes it */
    CHECK(!rk_scanout_take(library, &picture) && picture.serial == serial);

    /* A second game comes in front, then goes. A hidden one waits for nothing. */
    RKScanoutLease *other = rk_scanout_join(broker, RK_SCANOUT_GAME, second);
    uint32_t o;
    CHECK(!rk_scanout_add(other, mode.epoch, &image, &from, &o) && !rk_scanout_show(other, mode.epoch, o, 1));
    rk_scanout_read(page, &s);
    CHECK(s.hidden && !s.queued);
    CHECK(!rk_scanout_take(library, &picture) && picture.serial == 1);
    CHECK(rk_scanout_lend(library, l.images[0], 0, fetched, &file, &lent) == -116);
    rk_scanout_leave(other);
    rk_scanout_read(page, &s);
    CHECK(!s.hidden && !rk_scanout_take(library, &picture) && picture.serial == serial);

    /* Closing: the game's newest picture comes back with one flip. */
    const uint32_t closing = flips;
    CHECK(!rk_scanout_compose(library, false));
    do { rk_scanout_read(shelf, &l); usleep(200); } while (!l.direct);
    rk_scanout_read(page, &s);
    CHECK(flips == closing + 1 && s.direct && s.serial == serial && l.hidden && __builtin_popcount(s.busy & 7) == 1);
    CHECK(!(l.busy & 1u << b[0] || l.busy & 1u << b[1] || l.busy & 1u << b[2])); /* no composed picture is kept */

    /* The library dies with the menu open: the plane goes to the game by itself. */
    CHECK(!rk_scanout_compose(library, true) && !rk_scanout_take(library, &picture) && !rk_scanout_show(library, mode.epoch, b[0], 3));
    until(shelf, 3);
    RKScanoutLease *late = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, second);
    CHECK(rk_scanout_compose(late, true) == -16); /* one at a time */
    rk_scanout_leave(library);
    do { rk_scanout_read(page, &s); usleep(200); } while (!s.direct);
    CHECK(__builtin_popcount(s.busy & 7) == 1 && s.serial == serial);

    /* The next library, and a game that dies while its picture is taken. */
    memset(second, 0, 16384);
    library = late;
    CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[0]) && !rk_scanout_add(library, mode.epoch, &image, &from, &b[1]));
    CHECK(!rk_scanout_compose(library, true) && !rk_scanout_take(library, &picture) && !rk_scanout_show(library, mode.epoch, b[0], 1));
    until(second, 1);
    rk_scanout_read(second, &l);
    const uint32_t gone = l.images[0], on_plane = plane;
    rk_scanout_leave(game);
    rk_scanout_read(second, &l);
    CHECK(!l.game && !l.images[0] && files == 2 && plane == on_plane);
    CHECK(rk_scanout_take(library, &picture) == -11 && rk_scanout_lend(library, gone, 1, fetched, &file, &lent) == -116);
    CHECK(!rk_scanout_show(library, mode.epoch, b[1], 2)); /* its own page, no change of plane between */
    until(second, 2);

    /* A new mode with the menu open: the wish stays, the pictures go. */
    game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[0]) && !rk_scanout_show(game, mode.epoch, g[0], 1));
    CHECK(!rk_scanout_take(library, &picture) && picture.serial == 1);
    rk_scanout_read(page, &s);
    CHECK(!s.hidden && !s.direct); /* the library's picture was there first */
    rk_scanout_output(broker, &output, 100000);
    CHECK(!files && rk_scanout_take(library, &picture) == -11);
    CHECK(!rk_scanout_mode(game, &mode) && !rk_scanout_add(game, mode.epoch, &image, &from, &g[0]) && !rk_scanout_show(game, mode.epoch, g[0], 2));
    until(page, 2);
    rk_scanout_read(page, &s);
    CHECK(s.direct && !rk_scanout_take(library, &picture) && picture.serial == 2);

    CHECK(rk_scanout_configure(library, NULL, (uint32_t[3]){WIDTH, HEIGHT, 100000}) == -95);
    rk_scanout_configurable(broker, refuse_mode, &asked);
    CHECK(rk_scanout_configure(library, NULL, (uint32_t[3]){WIDTH, HEIGHT, 100000}) == 0 &&
          rk_scanout_configure(library, "DP-9", (uint32_t[3]){1, 1, 1}) == -22 && asked == 2);
    rk_scanout_leave(game);
    rk_scanout_leave(library);
    CHECK(!open_framebuffers && !files);
    rk_scanout_destroy(broker);
    printf("SCANOUT_MENU paced_ms=%.1f for=20x10\n", spent);
    flips = 0;
}

/* The recorder, one step at a time: what it may ask for, what it is told, and when its
 * picture goes back to the program. */
static void recorder(void)
{
    static _Alignas(16384) unsigned char memory[4][16384];
    RKScanoutPage *shelf = (RKScanoutPage *)memory[0], *page = (RKScanoutPage *)memory[1], *tape = (RKScanoutPage *)memory[2];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    RKScanoutLease *tapes = rk_scanout_join(broker, RK_SCANOUT_RECORDER, tape);
    ReadyScanoutMode mode;
    ReadyScanoutPicture picture;
    ReadyScanoutShown shown;
    ReadyScanoutState s, r;
    RKScanoutImage lent;
    uint32_t b[3], g[4];
    int file = -1;
    CHECK(tapes && !rk_scanout_join(broker, RK_SCANOUT_RECORDER, (RKScanoutPage *)memory[3])); /* one at a time */
    CHECK(rk_scanout_mode(tapes, &mode) == -19 && rk_scanout_watch(tapes, &shown) == -11 && rk_scanout_release(tapes) == -116);
    rk_scanout_output(broker, &output, 100000);
    RKScanoutLease *library = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, shelf);
    CHECK(!rk_scanout_mode(tapes, &mode) && !mode.compositor && mode.width == WIDTH);
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[i]));
    const uint32_t first = flips;

    /* It draws nothing and changes nothing. Nobody else watches. */
    CHECK(rk_scanout_add(tapes, mode.epoch, &image, &from, &g[0]) == -13 && rk_scanout_compose(tapes, true) == -13 &&
          rk_scanout_take(tapes, &picture) == -13 && rk_scanout_configure(tapes, NULL, (uint32_t[3]){0}) == -13);
    CHECK(rk_scanout_show(tapes, mode.epoch, 0, 1) == -16);
    CHECK(rk_scanout_watch(library, &shown) == -13 && rk_scanout_release(library) == -13);
    CHECK(rk_scanout_watch(tapes, &shown) == -11);

    /* The library's own picture, by its number, with the time of its flip. */
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 41));
    until(shelf, 41);
    CHECK(!rk_scanout_watch(tapes, &shown) && shown.image && shown.width == WIDTH && shown.height == HEIGHT && !shown.game);
    rk_scanout_read(tape, &r);
    rk_scanout_read(shelf, &s);
    CHECK(shown.serial == 1 && r.serial == 1 && r.flip_ns == shown.flip_ns && s.flip_ns == shown.flip_ns && !r.busy && !r.game);
    CHECK(!rk_scanout_lend(tapes, shown.image, RK_SCANOUT_MEMORY, fetched, &file, &lent) && !file && lent.width == WIDTH && !lent.root);
    CHECK(rk_scanout_lend(library, shown.image, RK_SCANOUT_MEMORY, fetched, &file, &lent) == -116); /* no game's */
    CHECK((s.busy & 7) == 1u << b[0] && !s.taken); /* it is on the plane anyway */
    CHECK(!rk_scanout_release(tapes) && rk_scanout_release(tapes) == -116);

    /* Off the plane it stays with the recorder while the library has another buffer. */
    CHECK(!rk_scanout_watch(tapes, &shown) && !rk_scanout_show(library, mode.epoch, b[1], 42));
    s = until(shelf, 42);
    CHECK((s.busy & 7) == (1u << b[0] | 1u << b[1]) && s.taken == 1u << b[0]);
    CHECK(!rk_scanout_release(tapes));
    rk_scanout_read(shelf, &s);
    CHECK((s.busy & 7) == 1u << b[1] && !s.taken);

    /* Its last one: back at once, and the recorder hears of it. */
    CHECK(!rk_scanout_watch(tapes, &shown) && !rk_scanout_show(library, mode.epoch, b[2], 43));
    s = until(shelf, 43);
    CHECK((s.busy & 7) == (1u << b[1] | 1u << b[2]));
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 44)); /* the plane has b2, b0 waits: b1 is all that is left */
    rk_scanout_read(shelf, &s);
    CHECK(!(s.busy & 1u << b[1]) && !s.taken && rk_scanout_release(tapes) == -116);
    until(shelf, 44);

    /* A game: another program for the recorder, which goes on without asking for it. */
    RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    const uint32_t was = shown.program;
    for (unsigned i = 0; i < 4; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[i]));
    CHECK(!rk_scanout_show(game, mode.epoch, g[0], 1));
    until(page, 1);
    CHECK(!rk_scanout_watch(tapes, &shown) && shown.game && shown.program != was && shown.serial == flips - first);
    const uint32_t image_zero = shown.image;
    CHECK(rk_scanout_lend(tapes, image_zero + 1, 1, fetched, &file, &lent) == -116); /* it was not on the plane yet */
    /* With buffers to spare it goes back when its time is over. */
    CHECK(!rk_scanout_show(game, mode.epoch, g[1], 2));
    s = until(page, 2);
    CHECK(s.busy & 1u << g[0] && s.taken == 1u << g[0]);
    usleep(12000);
    CHECK(!rk_scanout_show(game, mode.epoch, g[2], 3));
    rk_scanout_read(page, &s);
    CHECK(!(s.busy & 1u << g[0]) && rk_scanout_release(tapes) == -116);
    until(page, 3);

    /* The menu over the game: the library's picture is what is watched, the game's goes on. */
    CHECK(!rk_scanout_watch(tapes, &shown) && shown.game);
    CHECK(!rk_scanout_compose(library, true) && !rk_scanout_take(library, &picture) && !rk_scanout_show(library, mode.epoch, b[1], 45));
    until(shelf, 45);
    CHECK(!rk_scanout_watch(tapes, &shown) && !shown.game && shown.program == was);
    CHECK(!rk_scanout_lend(tapes, image_zero, 1, fetched, &file, &lent)); /* still the game's, seen before */
    CHECK(!rk_scanout_compose(library, false));

    /* A game that dies with its picture held, then another mode, then the recorder itself. */
    do rk_scanout_read(page, &s); while (!s.direct || s.queued);
    CHECK(!rk_scanout_watch(tapes, &shown) && shown.game);
    rk_scanout_leave(game);
    CHECK(rk_scanout_release(tapes) == -116 && rk_scanout_lend(tapes, shown.image, 1, fetched, &file, &lent) == -116);
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 46));
    until(shelf, 46);
    CHECK(!rk_scanout_watch(tapes, &shown));
    rk_scanout_output(broker, &output, 100000);
    rk_scanout_read(tape, &r);
    CHECK(r.epoch == mode.epoch + 1 && r.serial == flips - first && rk_scanout_release(tapes) == -116 && rk_scanout_watch(tapes, &shown) == -11);
    CHECK(!rk_scanout_mode(library, &mode));
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[i]));
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 47));
    until(shelf, 47);
    CHECK(!rk_scanout_watch(tapes, &shown) && !rk_scanout_show(library, mode.epoch, b[1], 48));
    s = until(shelf, 48);
    CHECK(s.taken == 1u << b[0]);
    rk_scanout_leave(tapes);
    rk_scanout_read(shelf, &s);
    CHECK((s.busy & 7) == 1u << b[1] && !s.taken);
    CHECK((tapes = rk_scanout_join(broker, RK_SCANOUT_RECORDER, tape)) && !rk_scanout_watch(tapes, &shown) && shown.serial == flips - first);
    rk_scanout_leave(tapes);
    rk_scanout_leave(library);
    CHECK(!open_framebuffers && !files);
    rk_scanout_destroy(broker);
    flips = 0;
}

/* A program with three buffers at full speed. A recorder that never gives anything back
 * by itself must not leave it without a buffer that it would have had. */
static _Atomic bool greedy_over;
static _Atomic uint32_t greedy_watches;
static void *greedy_recorder(void *context)
{
    RKScanoutLease *l = context;
    ReadyScanoutShown shown;
    while (!greedy_over) if (!rk_scanout_watch(l, &shown)) { ++greedy_watches; usleep(200); }
    return NULL;
}
static void greedy(void)
{
    static _Alignas(16384) unsigned char memory[2][16384];
    RKScanoutPage *page = (RKScanoutPage *)memory[0];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    rk_scanout_output(broker, &output, 2000000);
    RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page), *tapes = rk_scanout_join(broker, RK_SCANOUT_RECORDER, (RKScanoutPage *)memory[1]);
    ReadyScanoutMode mode;
    uint32_t g[3];
    pthread_t thread;
    CHECK(!rk_scanout_mode(game, &mode));
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[i]));
    CHECK(!pthread_create(&thread, NULL, greedy_recorder, tapes));
    unsigned full = 0;
    for (uint64_t n = 1; n <= 1500; ++n) {
        ReadyScanoutState s;
        unsigned b;
        for (;;) {
            rk_scanout_read(page, &s);
            for (b = 0; b < 3 && s.busy & 1u << g[b]; ++b) {}
            if (b < 3) break;
            CHECK(!s.taken); /* every one of them is the monitor's */
            ++full;
            rk_scanout_sleep(page, s.sequence, PATIENCE);
        }
        CHECK(!rk_scanout_show(game, mode.epoch, g[b], n));
    }
    greedy_over = true;
    pthread_join(thread, NULL);
    CHECK(greedy_watches > 100);
    printf("SCANOUT_GREEDY watches=%u full=%u\n", greedy_watches, full);
    rk_scanout_leave(tapes);
    rk_scanout_leave(game);
    rk_scanout_destroy(broker);
    flips = 0;
}

/* Games that end in the middle of a flip. Each waits for its end with the lock open. A recorder that
 * asks for the picture on the plane just then gets the one of a program that is leaving, and must
 * not keep it: `last` counts how often it came in time. */
typedef struct { RKScanoutLease *lease; uint32_t image; unsigned last; } Eager;
static void *eager_recorder(void *context)
{
    Eager *e = context;
    ReadyScanoutShown shown;
    int rc;
    while (!(rc = rk_scanout_watch(e->lease, &shown)) && shown.image == e->image) {}
    CHECK(!rc || rc == -11);
    e->last += !rc;
    return NULL;
}
static void leaving(void)
{
    static _Alignas(16384) unsigned char memory[2][16384];
    RKScanoutPage *page = (RKScanoutPage *)memory[0];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    rk_scanout_output(broker, &output, 1000000);
    Eager e = {.lease = rk_scanout_join(broker, RK_SCANOUT_RECORDER, (RKScanoutPage *)memory[1])};
    for (int round = 0; round < 300; ++round) {
        memset(page, 0, 16384);
        RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
        ReadyScanoutMode mode;
        ReadyScanoutShown shown;
        uint32_t b[2];
        CHECK(game && !rk_scanout_mode(game, &mode));
        for (int i = 0; i < 2; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &b[i]));
        CHECK(!rk_scanout_show(game, mode.epoch, b[0], 1));
        until(page, 1);
        CHECK(!rk_scanout_watch(e.lease, &shown));
        e.image = shown.image;
        pthread_t thread;
        CHECK(!pthread_create(&thread, NULL, eager_recorder, &e));
        CHECK(!rk_scanout_show(game, mode.epoch, b[1], 2));
        ReadyScanoutState s;
        do rk_scanout_read(page, &s); while (s.serial < 2 && !(s.queued & 1u << b[1])); /* under way */
        usleep(300);
        rk_scanout_leave(game);
        pthread_join(thread, NULL);
        CHECK(rk_scanout_release(e.lease) == -116); /* it has gone, and its picture with it */
    }
    printf("SCANOUT_LEAVING games=300 watched_last=%u\n", e.last);
    CHECK(e.last);
    rk_scanout_leave(e.lease);
    rk_scanout_destroy(broker);
    CHECK(!open_framebuffers && !files);
    flips = 0;
}

/* Pictures with a content: a whole one has the same number everywhere. Memory has an
 * owner count, as on the card: it lives as long as its program, a framebuffer, the
 * plane or an import of the library needs it. */
enum { WORDS = 512, VOLUMES = 1 << 16 };
typedef struct { _Atomic int users; uint64_t words[WORDS]; } Surface;
static Surface *volumes[VOLUMES];
static struct { _Atomic uint32_t volume; uintptr_t output; } behind[VOLUMES]; /* a framebuffer */
static _Atomic uint32_t made, alive;
static pthread_mutex_t screen = PTHREAD_MUTEX_INITIALIZER;
static Surface *lit, *coming;
static _Atomic bool over;
static _Atomic uint64_t looks, composed_frames, closings, deaths, epochs, revoked, recorded, spoilt;

static uint32_t next_random(uint32_t *state) { *state ^= *state << 13; *state ^= *state >> 17; *state ^= *state << 5; return *state; }
static uint32_t new_surface(void)
{
    const uint32_t id = ++made;
    CHECK(id < VOLUMES && (volumes[id] = calloc(1, sizeof(Surface))));
    volumes[id]->users = 1;
    ++alive;
    return id;
}
static void drop_surface(Surface *p) { if (p && --p->users == 0) { --alive; free(p); } }
static uint64_t look(const Surface *p)
{
    const uint64_t first = p->words[0];
    for (unsigned i = 1; i < WORDS; ++i) CHECK(p->words[i] == first);
    return first;
}
static void draw(Surface *p, uint64_t value) { for (unsigned i = 0; i < WORDS; ++i) p->words[i] = value; }

static int import_surface(void *context, const ReadyKmsOutput *o, const RKScanoutImage *i, const RKScanoutFiles *f,
                          uint32_t *framebuffer, RKScanoutFiles *kept)
{
    const int id = f->file[RK_SCANOUT_MEMORY];
    *framebuffer = ++names;
    CHECK(names < VOLUMES);
    behind[names].output = (uintptr_t)o->context;
    behind[names].volume = (uint32_t)id;
    ++volumes[id]->users;
    ++open_framebuffers;
    if (kept) { *kept = *f; ++files; ++volumes[id]->users; }
    return 0;
}
static void forget_surface(void *context, const RKScanoutFiles *kept) { --files; drop_surface(volumes[kept->file[RK_SCANOUT_MEMORY]]); }
static int close_surface(void *context, uint32_t framebuffer)
{
    CHECK(behind[framebuffer].volume && behind[framebuffer].output == (uintptr_t)context);
    --open_framebuffers;
    drop_surface(volumes[behind[framebuffer].volume]);
    behind[framebuffer].volume = 0;
    return 0;
}
/* Another output. Closing the former one closes what it still had. */
static void replace(RKScanout *broker, ReadyKmsOutput *next, bool on)
{
    const uintptr_t former = (uintptr_t)next->context;
    next->context = (void *)(former + 1);
    rk_scanout_output(broker, on ? next : NULL, 2000000); /* half a millisecond */
    for (uint32_t i = 1; i <= names; ++i) if (behind[i].volume && behind[i].output <= former) (void)close_surface((void *)behind[i].output, i);
}
static int submit_surface(void *context, uint32_t framebuffer, int fence, int *flip)
{
    pthread_mutex_lock(&screen);
    CHECK(framebuffer && !coming);
    coming = volumes[behind[framebuffer].volume];
    ++coming->users;
    pthread_mutex_unlock(&screen);
    *flip = 7;
    return 0;
}
static int wait_surface(int fence, uint64_t ns)
{
    usleep(300);
    pthread_mutex_lock(&screen);
    Surface *former = lit;
    lit = coming;
    coming = NULL;
    (void)look(lit);
    pthread_mutex_unlock(&screen);
    drop_surface(former);
    return 1;
}
static void *display_engine(void *context)
{
    while (!over) {
        pthread_mutex_lock(&screen);
        if (lit) (void)look(lit);
        if (coming) (void)look(coming);
        pthread_mutex_unlock(&screen);
        ++looks;
        usleep(60);
    }
    return NULL;
}

typedef struct {
    RKScanout *broker;
    RKScanoutPage *page;
    unsigned buffers;
    uint32_t seed;
    uint64_t longest; /* that a drawing program waited for a buffer */
    RKScanoutLease *lease;
    ReadyScanoutMode mode;
    uint32_t volume[4], buffer[4];
} Player;

static void put_down(Player *p)
{
    for (unsigned i = 0; i < p->buffers; ++i) if (p->volume[i]) drop_surface(volumes[p->volume[i]]);
    memset(p->volume, 0, sizeof(p->volume));
}
static bool pick_up(Player *p)
{
    put_down(p);
    if (rk_scanout_mode(p->lease, &p->mode)) { usleep(200); return false; }
    for (unsigned i = 0; i < p->buffers; ++i) {
        p->volume[i] = new_surface();
        const RKScanoutFiles memory = {7, {-1, (int)p->volume[i]}};
        const int rc = rk_scanout_add(p->lease, p->mode.epoch, &image, &memory, &p->buffer[i]);
        CHECK(!rc || rc == -116 || rc == -19);
        if (rc) { usleep(200); return false; }
    }
    return true;
}
static int free_buffer(const Player *p, const ReadyScanoutState *s)
{
    for (unsigned i = 0; i < p->buffers; ++i) if (!(s->busy & 1u << p->buffer[i])) return (int)i;
    return -1;
}

/* A game draws as fast as it may, and leaves or dies at any moment. */
static void *play(void *context)
{
    Player *p = context;
    uint64_t value = 0;
    while (!over) {
        CHECK((p->lease = rk_scanout_join(p->broker, RK_SCANOUT_GAME, p->page)));
        for (uint32_t frames = 1 + next_random(&p->seed) % 400; frames && !over;) {
            if (!pick_up(p)) continue;
            for (; frames && !over; --frames) {
                ReadyScanoutState s;
                const uint64_t asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                int i;
                for (rk_scanout_read(p->page, &s); (i = free_buffer(p, &s)) < 0 && s.epoch == p->mode.epoch && !over; rk_scanout_read(p->page, &s))
                    rk_scanout_sleep(p->page, s.sequence, 100000000);
                const uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - asked;
                if (took > p->longest) p->longest = took;
                if (s.epoch != p->mode.epoch || over) { ++epochs; break; }
                draw(volumes[p->volume[i]], ++value);
                const int rc = rk_scanout_show(p->lease, p->mode.epoch, p->buffer[i], value);
                CHECK(!rc || rc == -116);
                if (next_random(&p->seed) % 8 == 0) usleep(next_random(&p->seed) % 500);
            }
        }
        rk_scanout_leave(p->lease);
        put_down(p);
        ++deaths;
        usleep(next_random(&p->seed) % 2000);
    }
    return NULL;
}

/* The import: a reference of its own, taken while the broker holds the file. */
static int fetch_surface(void *context, int task, int file)
{
    ++volumes[file]->users;
    *(Surface **)context = volumes[file];
    return 0;
}

/* The library opens and closes its menu, reads what it took for as long as it has it,
 * and sometimes stands still or dies in the middle. */
static void *shelve(void *context)
{
    Player *p = context;
    uint64_t value = 1u << 30;
    while (!over) {
        CHECK((p->lease = rk_scanout_join(p->broker, RK_SCANOUT_LIBRARY, p->page)));
        while (!over && next_random(&p->seed) % 60) {
            ReadyScanoutState s;
            rk_scanout_read(p->page, &s);
            if ((!p->volume[0] || s.epoch != p->mode.epoch) && !pick_up(p)) continue;
            const bool open = next_random(&p->seed) % 2;
            Surface *taken = NULL;
            CHECK(!rk_scanout_compose(p->lease, open));
            for (unsigned frames = next_random(&p->seed) % 12; frames && !over; --frames) {
                rk_scanout_read(p->page, &s);
                if (s.epoch != p->mode.epoch || s.hidden) break;
                const int i = free_buffer(p, &s);
                if (s.queued || i < 0) { rk_scanout_sleep(p->page, s.sequence, 5000000); continue; }
                ReadyScanoutPicture got;
                drop_surface(taken);
                taken = NULL;
                if (open && !rk_scanout_take(p->lease, &got)) {
                    RKScanoutImage lent;
                    const int rc = rk_scanout_lend(p->lease, got.image, RK_SCANOUT_MEMORY, fetch_surface, &taken, &lent);
                    CHECK(!rc || rc == -116);
                    if (rc) ++revoked;
                    if (next_random(&p->seed) % 40 == 0) usleep(4000); /* stands still */
                }
                draw(volumes[p->volume[i]], ++value);
                for (unsigned again = 0; taken && again < 8; ++again) CHECK(look(taken) == got.serial);
                const int rc = rk_scanout_show(p->lease, p->mode.epoch, p->buffer[i], value);
                CHECK(!rc || rc == -116);
                composed_frames += taken != NULL;
            }
            if (open && next_random(&p->seed) % 3) { CHECK(!rk_scanout_compose(p->lease, false)); ++closings; }
            drop_surface(taken);
            if (s.hidden) usleep(next_random(&p->seed) % 800);
        }
        rk_scanout_leave(p->lease);
        put_down(p);
    }
    return NULL;
}

/* The recorder reads while the program may already draw again: that is what release()
 * is for, so the thread sanitizer must not look at these reads. */
__attribute__((no_sanitize("thread"))) static bool steady(const Surface *p)
{
    const uint64_t first = p->words[0];
    for (unsigned again = 0; again < 8; ++again)
        for (unsigned i = 0; i < WORDS; ++i) if (((const volatile uint64_t *)p->words)[i] != first) return false;
    return first != 0;
}
static void *tape(void *context)
{
    Player *p = context;
    uint64_t last = 0;
    while (!over) {
        CHECK((p->lease = rk_scanout_join(p->broker, RK_SCANOUT_RECORDER, p->page)));
        while (!over && next_random(&p->seed) % 200) {
            ReadyScanoutShown shown;
            ReadyScanoutState s;
            rk_scanout_read(p->page, &s);
            const int rc = rk_scanout_watch(p->lease, &shown);
            CHECK(!rc || rc == -11);
            if (rc) { usleep(300); continue; }
            CHECK(shown.serial >= last && shown.serial >= s.serial && shown.flip_ns);
            last = shown.serial;
            Surface *read = NULL;
            RKScanoutImage lent;
            const int got = rk_scanout_lend(p->lease, shown.image, RK_SCANOUT_MEMORY, fetch_surface, &read, &lent);
            CHECK(!got || got == -116);
            const bool whole = read && steady(read);
            if (next_random(&p->seed) % 20 == 0) usleep(next_random(&p->seed) % 15000); /* a slow copy */
            const bool still = whole && steady(read);
            const int kept = rk_scanout_release(p->lease);
            CHECK(!kept || kept == -116);
            if (!kept && read) { CHECK(still); ++recorded; }
            spoilt += kept != 0;
            drop_surface(read);
            if (next_random(&p->seed) % 3) rk_scanout_sleep(p->page, s.sequence, 5000000);
        }
        rk_scanout_leave(p->lease);
    }
    return NULL;
}

static void mixture(void)
{
    static _Alignas(16384) unsigned char memory[4][16384];
    ReadyKmsOutput fast = output;
    fast.submit = submit_surface;
    fast.wait_fence = wait_surface;
    fast.close_framebuffer = close_surface;
    RKScanout *broker = rk_scanout_create(import_surface, forget_surface, NULL);
    replace(broker, &fast, true);
    Player players[] = {{.broker = broker, .page = (RKScanoutPage *)memory[0], .buffers = 3, .seed = 11},
                        {.broker = broker, .page = (RKScanoutPage *)memory[1], .buffers = 4, .seed = 23},
                        {.broker = broker, .page = (RKScanoutPage *)memory[2], .buffers = 3, .seed = 37},
                        {.broker = broker, .page = (RKScanoutPage *)memory[3], .seed = 53}};
    pthread_t threads[5];
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_create(&threads[i], NULL, i == 3 ? tape : i == 2 ? shelve : play, &players[i]));
    CHECK(!pthread_create(&threads[4], NULL, display_engine, NULL));
    for (unsigned i = 0; i < 12; ++i) {
        usleep(200000);
        if (i % 4 == 3) replace(broker, &fast, true);
        if (i == 5) { replace(broker, &fast, false); usleep(3000); replace(broker, &fast, true); }
    }
    over = true;
    for (unsigned i = 0; i < 5; ++i) pthread_join(threads[i], NULL);
    replace(broker, &fast, false);
    CHECK(!open_framebuffers && !files && alive == (lit != NULL));
    rk_scanout_destroy(broker);
    drop_surface(lit);
    printf("SCANOUT_MIXTURE looks=%llu composed=%llu closings=%llu deaths=%llu epochs=%llu revoked=%llu longest_wait_ms=%.1f/%.1f\n",
           looks, composed_frames, closings, deaths, epochs, revoked, (double)players[0].longest / 1e6, (double)players[1].longest / 1e6);
    printf("SCANOUT_RECORDER recorded=%llu taken_back=%llu\n", recorded, spoilt);
    CHECK(composed_frames > 100 && closings > 20 && recorded > 100);
    names = 0;
}

/* A monitor with real refreshes every 10 ms. A commit needs 0.2 ms before one to
 * catch it, otherwise it ends at the next. */
enum { VB_PERIOD = 10000000, VB_HW = 200000 };
static uint64_t vb_start;
static _Atomic uint64_t vb_landing;
static _Atomic uint32_t vb_commits, vb_late_commits, vb_torn;
static uint64_t vb_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int vb_submit(void *context, uint32_t framebuffer, int fence, int *flip)
{
    const uint64_t t = vb_now(), phase = (t - vb_start) % VB_PERIOD;
    uint64_t v = vb_start + ((t - vb_start) / VB_PERIOD + 1) * VB_PERIOD;
    if (v - t < VB_HW) v += VB_PERIOD;
    vb_landing = v;
    ++vb_commits;
    if (phase >= VB_PERIOD - 4000000) ++vb_late_commits; /* within 4 ms of the refresh */
    *flip = 8;
    return 0;
}
static int vb_wait(int fence, uint64_t ns)
{
    const uint64_t v = vb_landing, t = vb_now();
    if (v > t) usleep((useconds_t)((v - t) / 1000));
    return 1;
}
static void vb_close(int fd) {}
static int vb_immediate(const ReadyKmsOutput *o, uint32_t framebuffer, int fence)
{
    if (framebuffer) ++vb_torn;
    return 0;
}
static const ReadyKmsOutput refreshing = {.version = READY_KMS_OUTPUT_VERSION, .size = sizeof(refreshing), .width = WIDTH,
    .height = HEIGHT, .modifiers = modifiers, .import_image = import_none, .close_framebuffer = close_framebuffer,
    .submit = vb_submit, .wait_fence = vb_wait, .close_fd = vb_close};

/* A KMS flip in the middle of a refresh mixes the old and new pictures.
 * The monitor may do that only between two Immediate frames of one game.
 * Match the actual submit callback, not just the capability probe. */
static void handoffs(void)
{
    static _Alignas(16384) unsigned char memory[3][16384];
    RKScanoutPage *library_page = (RKScanoutPage *)memory[0], *game_page = (RKScanoutPage *)memory[1];
    RKScanoutPage *other_page = (RKScanoutPage *)memory[2];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    rk_scanout_tearing(broker, vb_immediate);
    vb_start = vb_now();
    vb_torn = vb_commits = 0;
    rk_scanout_output(broker, &refreshing, 100000);
    RKScanoutLease *library = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, library_page);
    RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, game_page);
    ReadyScanoutMode mode;
    CHECK(library && game && !rk_scanout_mode(library, &mode));
    uint32_t b[2], g[2], extra;
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[i]));
        CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[i]));
    }
    const uint32_t tear = READY_SCANOUT_SHOW_TEAR;
    CHECK(!rk_scanout_show(library, mode.epoch, b[0] | tear, 1));
    until(library_page, 1);
    CHECK(vb_torn == 0 && vb_commits == 1);
    CHECK(!rk_scanout_show(game, mode.epoch, g[0] | tear, 1));
    CHECK(until(game_page, 1).direct);
    CHECK(vb_torn == 0 && vb_commits == 2); /* library -> game */
    CHECK(!rk_scanout_show(game, mode.epoch, g[1] | tear, 2));
    until(game_page, 2);
    CHECK(vb_torn == 1 && vb_commits == 2); /* consecutive Immediate */
    CHECK(!rk_scanout_compose(library, true));
    CHECK(!rk_scanout_show(library, mode.epoch, b[1], 2));
    CHECK(!until(library_page, 2).direct);
    CHECK(vb_torn == 1 && vb_commits == 3); /* game -> menu */
    CHECK(!rk_scanout_compose(library, false));
    /* The game resumes with its previous picture, already acknowledged. */
    ReadyScanoutState state;
    for (unsigned i = 0;; ++i) {
        rk_scanout_read(game_page, &state);
        if (state.direct) break;
        CHECK(i < 1000);
        rk_scanout_sleep(game_page, state.sequence, 2000000);
    }
    CHECK(vb_torn == 1 && vb_commits == 4); /* menu -> same game */
    CHECK(!rk_scanout_show(game, mode.epoch, g[0] | tear, 3));
    until(game_page, 3);
    CHECK(vb_torn == 2 && vb_commits == 4);

    /* A FIFO or Mailbox frame must reach a full refresh before a new
     * request for tearing takes effect. */
    CHECK(!rk_scanout_show(game, mode.epoch, g[1], 4));
    until(game_page, 4);
    CHECK(!rk_scanout_show(game, mode.epoch, g[0] | tear, 5));
    until(game_page, 5);
    CHECK(vb_torn == 2 && vb_commits == 6);

    RKScanoutLease *other = rk_scanout_join(broker, RK_SCANOUT_GAME, other_page);
    CHECK(other && !rk_scanout_add(other, mode.epoch, &image, &from, &extra));
    CHECK(!rk_scanout_show(other, mode.epoch, extra | tear, 1));
    CHECK(until(other_page, 1).direct);
    CHECK(vb_torn == 2 && vb_commits == 7); /* same rank, different program */
    CHECK(!rk_scanout_show(game, mode.epoch, g[1] | tear, 6));
    rk_scanout_leave(other);
    CHECK(until(game_page, 6).direct);
    CHECK(vb_torn == 2 && vb_commits == 8);
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 3));
    rk_scanout_leave(game);
    CHECK(!until(library_page, 3).direct);
    CHECK(vb_torn == 2 && vb_commits == 9); /* return after exit */
    rk_scanout_leave(library);
    rk_scanout_output(broker, NULL, 0);
    rk_scanout_destroy(broker);
    CHECK(!open_framebuffers && !files);
    printf("SCANOUT_HANDOFF synchronized=%u immediate=%u\n", vb_commits, vb_torn);
}

/* A game four times faster than the monitor, for `ms`. Returns its last serial. */
static uint64_t fast_game(RKScanoutLease *game, RKScanoutPage *page, uint32_t epoch, const uint32_t *g, unsigned ms, uint32_t flag)
{
    uint64_t serial = 0;
    for (const uint64_t end = vb_now() + (uint64_t)ms * 1000000; vb_now() < end;) {
        ReadyScanoutState s;
        rk_scanout_read(page, &s);
        unsigned b = 0;
        while (b < 3 && s.busy & 1u << g[b]) ++b;
        if (b < 3) CHECK(!rk_scanout_show(game, epoch, g[b] | flag, ++serial));
        usleep(2500);
    }
    return serial;
}

static void latching(bool on)
{
    static _Alignas(16384) unsigned char memory[16384];
    RKScanoutPage *page = (RKScanoutPage *)memory;
    memset(memory, 0, sizeof(memory));
    if (!on) setenv("READY_SCANOUT_LATCH", "0", 1);
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    unsetenv("READY_SCANOUT_LATCH");
    vb_start = vb_now();
    rk_scanout_output(broker, &refreshing, 100000);
    RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    ReadyScanoutMode mode;
    uint32_t g[3];
    CHECK(!rk_scanout_mode(game, &mode));
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[i]));
    vb_commits = vb_late_commits = 0;
    const uint64_t last = fast_game(game, page, mode.epoch, g, 600, 0);
    until(page, last);
    const uint32_t commits = vb_commits, late = vb_late_commits;
    printf("SCANOUT_TEST latch=%d commits=%u near_refresh=%u\n", on, commits, late);
    /* The thread sanitizer slows every step by too much for times to mean anything. */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define SLOWED 1
#endif
#endif
#ifndef SLOWED
    CHECK(commits >= 40 && commits <= 70); /* about one per refresh */
    /* Latched, nearly every commit comes close to its refresh; at once, nearly none. */
    if (on) CHECK(late * 10 >= commits * 8);
    else CHECK(late * 10 <= commits * 3);
#else
    CHECK(commits && late <= commits);
#endif

    /* Tearing: each picture at once, without waiting for a refresh. */
    if (on) {
        rk_scanout_tearing(broker, vb_immediate);
        vb_torn = 0;
        const uint32_t before = vb_commits;
        const uint64_t more = fast_game(game, page, mode.epoch, g, 200, READY_SCANOUT_SHOW_TEAR);
        until(page, more);
        printf("SCANOUT_TEST torn=%u commits=%u shows=%llu\n", vb_torn, vb_commits - before, (unsigned long long)more);
#ifndef SLOWED
        CHECK(vb_torn >= more * 8 / 10 && vb_commits - before <= 2);
#else
        CHECK(vb_torn && vb_commits - before <= 2);
#endif
    }
    rk_scanout_leave(game);
    rk_scanout_output(broker, NULL, 0);
    rk_scanout_destroy(broker);
}

/* The library opens its menu over a game, and a program ends, while the kernel is busy
 * with something else: the game goes on, and no file is closed while it is copied. */
static int slow_fetch(void *context, int task, int file)
{
    const uint32_t before = files;
    hold(&fetch_waits, &fetching);
    CHECK(files == before);
    return fetched(context, task, file);
}
typedef struct { RKScanoutLease *lease; uint32_t image; int file, rc; _Atomic bool done; } Reader;
static void *lend_one(void *context)
{
    Reader *r = context;
    RKScanoutImage lent;
    r->rc = rk_scanout_lend(r->lease, r->image, RK_SCANOUT_MEMORY, slow_fetch, &r->file, &lent);
    CHECK(r->rc || (lent.width == WIDTH && !lent.root));
    r->done = true;
    return NULL;
}
static void *leave_one(void *context) { Reader *r = context; rk_scanout_leave(r->lease); r->done = true; return NULL; }
static void nobody_waits(void)
{
    static _Alignas(16384) unsigned char memory[3][16384];
    RKScanoutPage *shelf = (RKScanoutPage *)memory[0], *page = (RKScanoutPage *)memory[1], *other = (RKScanoutPage *)memory[2];
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    rk_scanout_output(broker, &output, 60000);
    RKScanoutLease *library = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, shelf), *first = rk_scanout_join(broker, RK_SCANOUT_GAME, other),
                   *game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    ReadyScanoutMode mode;
    ReadyScanoutState s;
    CHECK(!rk_scanout_mode(game, &mode));
    uint32_t b[3], old;
    CHECK(!rk_scanout_add(first, mode.epoch, &image, &from, &old));
    for (int i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &b[i]));
    CHECK(!rk_scanout_show(game, mode.epoch, b[0], 1));
    until(page, 1);
    rk_scanout_read(shelf, &s);
    Reader reader = {.lease = library, .image = s.images[b[0]]}, leaver = {.lease = first};
    CHECK(reader.image);
    pthread_t a, c;

    /* A copy of a file that takes long: the game's pictures still reach the plane. */
    fetch_waits = true;
    CHECK(!pthread_create(&a, NULL, lend_one, &reader));
    while (!fetching) usleep(100);
    for (uint64_t n = 2; n < 8; ++n) { CHECK(!rk_scanout_show(game, mode.epoch, b[(n - 1) % 3], n)); until(page, n); }
    CHECK(fetching && !reader.done);
    /* Its own end waits for the copy: the file must be there until then. */
    const uint32_t kept = files;
    Reader end = {.lease = game};
    CHECK(!pthread_create(&c, NULL, leave_one, &end));
    usleep(30000);
    CHECK(!end.done && files == kept && fetching);
    fetch_waits = false;
    pthread_join(a, NULL);
    pthread_join(c, NULL);
    CHECK(!reader.rc && !reader.file && files == kept - 3);
    CHECK(rk_scanout_lend(library, reader.image, RK_SCANOUT_MEMORY, slow_fetch, &reader.file, &(RKScanoutImage){0}) == -116);

    /* Another program's buffers are closed: that may take long too. */
    memset(page, 0, 16384);
    game = rk_scanout_join(broker, RK_SCANOUT_GAME, page);
    for (int i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &b[i]));
    CHECK(!rk_scanout_show(game, mode.epoch, b[0], 1));
    until(page, 1);
    closing_waits = true;
    CHECK(!pthread_create(&c, NULL, leave_one, &leaver));
    while (!closing) usleep(100);
    const uint64_t asked = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(!rk_scanout_show(game, mode.epoch, b[1], 2) && !rk_scanout_show(game, mode.epoch, b[2], 3)); /* no answer waits */
    CHECK(closing && !leaver.done && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - asked < 1000000000);
    closing_waits = false;
    pthread_join(c, NULL);
    until(page, 3);
    rk_scanout_leave(game);
    rk_scanout_leave(library);
    rk_scanout_output(broker, NULL, 0);
    rk_scanout_destroy(broker);
    CHECK(!files && !open_framebuffers);
    flips = 0;
}

/* Pictures for the library alone. */
static int fetch_page(void *context, int task, int file) { *(int *)context = task * 100 + file; return 0; }
static void page_rules(void)
{
    static const int writer, other, reader, second; /* sessions: only their address counts */
    RKPages *const p = rk_pages_create(forget, NULL);
    const uint32_t before = files;
    RKScanoutImage i = image, seen;
    ReadyPagePicture picture;
    uint64_t token, more[RK_PAGE_STREAMS];
    uint32_t b[4], busy = 0;
    int got = 0;
    CHECK(!rk_page_open(p, &writer, &token) && token);
    CHECK(rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token, &picture) == -11); /* nothing shown */
    for (unsigned n = 0; n < RK_PAGE_IMAGES; ++n) { CHECK(!rk_page_add(p, &writer, token, &i, &(RKScanoutFiles){7, {n ? (int)n : -1, 40 + (int)n}}, &b[n]) && b[n] == n + 1); ++files; }
    CHECK(rk_page_add(p, &writer, token, &i, &from, &b[3]) == -28);
    /* Only its own program, and only the library. */
    CHECK(rk_page_add(p, &other, token, &i, &from, &b[3]) == -116 && rk_page_show(p, &other, token, 1, &busy) == -116 && rk_page_close(p, &other, token) == -116);
    CHECK(rk_page_take(p, &reader, RK_SCANOUT_GAME, token, &picture) == -13 && rk_page_leave(p, &reader, RK_SCANOUT_RECORDER, token) == -13);
    CHECK(rk_page_lend(p, &reader, RK_SCANOUT_GAME, token, 1, 1, fetch_page, &got, &seen) == -13);
    CHECK(rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token ^ 1, &picture) == -116 && rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, 0, &picture) == -116);

    CHECK(rk_page_show(p, &writer, token, 0, &busy) == -22 && rk_page_show(p, &writer, token, 4, &busy) == -22);
    CHECK(!rk_page_show(p, &writer, token, 1, &busy) && busy == 1);
    CHECK(rk_page_show(p, &writer, token, 1, &busy) == -16);
    CHECK(rk_page_lend(p, &reader, RK_SCANOUT_LIBRARY, token, 1, 1, fetch_page, &got, &seen) == -13); /* not taken */
    CHECK(!rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token, &picture) && picture.buffer == 1 && picture.serial == 1 && picture.width == WIDTH);
    CHECK(rk_page_take(p, &second, RK_SCANOUT_LIBRARY, token, &picture) == -13); /* one reader */
    CHECK(rk_page_lend(p, &reader, RK_SCANOUT_LIBRARY, token, 1, 0, fetch_page, &got, &seen) == -95);
    CHECK(rk_page_lend(p, &reader, RK_SCANOUT_LIBRARY, token, 1, 2, fetch_page, &got, &seen) == -22);
    CHECK(!rk_page_lend(p, &reader, RK_SCANOUT_LIBRARY, token, 1, 1, fetch_page, &got, &seen) && got == 740 && seen.width == WIDTH);
    CHECK(rk_page_lend(p, &reader, RK_SCANOUT_LIBRARY, token, 2, 1, fetch_page, &got, &seen) == -13);
    /* While it reads the first, one of three is always free. */
    CHECK(!rk_page_show(p, &writer, token, 2, &busy) && busy == 3 && rk_page_show(p, &writer, token, 1, &busy) == -16);
    CHECK(!rk_page_show(p, &writer, token, 3, &busy) && busy == 5);
    CHECK(!rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token, &picture) && picture.buffer == 3 && picture.serial == 3);
    CHECK(!rk_page_show(p, &writer, token, 1, &busy) && busy == 5);
    CHECK(!rk_page_leave(p, &reader, RK_SCANOUT_LIBRARY, token) && rk_page_leave(p, &reader, RK_SCANOUT_LIBRARY, token) == -13);
    CHECK(!rk_page_show(p, &writer, token, 3, &busy) && busy == 4);
    CHECK(!rk_page_take(p, &second, RK_SCANOUT_LIBRARY, token, &picture) && picture.buffer == 3);
    rk_page_end(p, &second); /* the library died */
    CHECK(!rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token, &picture));

    /* A few streams each, and every file goes with its program. */
    for (unsigned n = 1; n < RK_PAGE_STREAMS_EACH; ++n) CHECK(!rk_page_open(p, &writer, &more[n]) && more[n] != token);
    CHECK(rk_page_open(p, &writer, &more[0]) == -28 && !rk_page_open(p, &other, &more[0]));
    CHECK(!rk_page_add(p, &other, more[0], &i, &from, &b[3]));
    ++files;
    i.width /= 2;
    CHECK(rk_page_add(p, &other, more[0], &i, &from, &b[3]) == -22); /* another size */
    CHECK(files == before + 4);
    rk_page_end(p, &writer);
    CHECK(files == before + 1 && rk_page_take(p, &reader, RK_SCANOUT_LIBRARY, token, &picture) == -116);
    CHECK(!rk_page_close(p, &other, more[0]) && files == before && rk_page_close(p, &other, more[0]) == -116);
    rk_pages_destroy(p);
}

/* A page and the library at once, without locks on the pictures: see the top. The page also
 * closes its stream and opens another, as after a change of size. */
static struct { RKPages *pages; _Atomic uint64_t token; _Atomic bool stop; unsigned pixels[RK_PAGE_IMAGES][256]; uint64_t shown, taken; _Atomic unsigned round, over; } web;
static void *write_page(void *me)
{
    for (unsigned round = 0; round < 60; ++round) {
        uint64_t token;
        uint32_t busy = 0, n;
        CHECK(!rk_page_open(web.pages, me, &token));
        for (unsigned k = 0; k < RK_PAGE_IMAGES; ++k) { CHECK(!rk_page_add(web.pages, me, token, &image, &(RKScanoutFiles){1, {-1, (int)k}}, &n)); ++files; }
        web.token = token;
        for (unsigned k = 0; k < 400; ++k) {
            CHECK(busy != 7);
            const uint32_t free_one = (uint32_t)__builtin_ctz(~busy);
            for (unsigned x = 0; x < 256; ++x) web.pixels[free_one][x] = (unsigned)web.shown;
            CHECK(!rk_page_show(web.pages, me, token, free_one + 1, &busy));
            ++web.shown;
        }
        /* Its memory lives on in the library: here that is the same array, so wait until the
         * reader has seen that it is over, also when it has never seen this stream. */
        web.token = 0;
        web.round = round + 1;
        while (web.over != round + 1) usleep(20);
        CHECK(!rk_page_close(web.pages, me, token));
    }
    web.stop = true;
    return NULL;
}
static void *read_page(void *me)
{
    uint64_t now = 0;
    while (!web.stop) {
        const unsigned round = web.round;
        const uint64_t token = web.token;
        ReadyPagePicture picture;
        if (token != now) {
            if (now) CHECK(!rk_page_leave(web.pages, me, RK_SCANOUT_LIBRARY, now));
            now = 0;
        }
        if (!token) web.over = round;
        const int rc = token ? rk_page_take(web.pages, me, RK_SCANOUT_LIBRARY, token, &picture) : -11;
        CHECK(!rc || rc == -11);
        if (rc) continue;
        now = token;
        const unsigned first = web.pixels[picture.buffer - 1][0];
        for (unsigned x = 0; x < 256; ++x) CHECK(web.pixels[picture.buffer - 1][x] == first);
        ++web.taken;
    }
    return NULL;
}
static void page_race(void)
{
    pthread_t a, b;
    const uint32_t before = files;
    web.pages = rk_pages_create(forget, NULL);
    CHECK(!pthread_create(&a, NULL, write_page, &a) && !pthread_create(&b, NULL, read_page, &b) && !pthread_join(a, NULL) && !pthread_join(b, NULL));
    CHECK(files == before && web.taken);
    rk_pages_destroy(web.pages);
    printf("PAGES shown=%llu taken=%llu\n", web.shown, web.taken);
}

int main(void)
{
    bounds();
    page_rules();
    page_race();
    native_mode();
    handoffs();
    latching(true);
    latching(false);
    menu();
    recorder();
    greedy();
    leaving();
    nobody_waits();
    mixture();
    RKScanout *broker = rk_scanout_create(import, forget, NULL);
    static _Alignas(16384) unsigned char memory[3][16384];
    RKScanoutPage *pages[3];
    for (unsigned i = 0; i < 3; ++i) pages[i] = (RKScanoutPage *)memory[i];
    RKScanoutLease *library = rk_scanout_join(broker, RK_SCANOUT_LIBRARY, pages[0]);
    ReadyScanoutMode mode;
    uint32_t b[READY_SCANOUT_BUFFERS + 1];
    CHECK(library && rk_scanout_mode(library, &mode) == -19 && rk_scanout_add(library, mode.epoch, &image, &from, b) == -19);
    rk_scanout_output(broker, &output, 60000);
    CHECK(!rk_scanout_mode(library, &mode) && mode.width == WIDTH && mode.modifier_count == 1);
    for (unsigned i = 0; i < READY_SCANOUT_BUFFERS; ++i) CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[i]));
    CHECK(rk_scanout_add(library, mode.epoch, &image, &from, &b[READY_SCANOUT_BUFFERS]) == -28);
    RKScanoutImage small = image;
    small.width /= 2;
    CHECK(rk_scanout_add(library, mode.epoch, &small, &from, &b[READY_SCANOUT_BUFFERS]) == -22);

    CHECK(rk_scanout_show(library, mode.epoch, 9, 1) == -22 && rk_scanout_show(library, mode.epoch + 1, b[0], 1) == -116);
    CHECK(!rk_scanout_show(library, mode.epoch, b[0], 1));
    ReadyScanoutState s = until(pages[0], 1);
    CHECK(s.busy == 1u << b[0] && !s.hidden && flips == 1 && s.flip_ns);
    CHECK(rk_scanout_show(library, mode.epoch, b[0], 2) == -16); /* it is on the monitor */
    const uint32_t library_picture = plane;

    /* The game has the monitor. The library's last picture waits behind it. */
    RKScanoutLease *game = rk_scanout_join(broker, RK_SCANOUT_GAME, pages[1]);
    uint32_t g[3];
    for (unsigned i = 0; i < 3; ++i) CHECK(!rk_scanout_add(game, mode.epoch, &image, &from, &g[i]));
    Program program = {game, pages[1], mode.epoch, {g[0], g[1], g[2]}, 300};
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, busy_program, &program));
    pthread_join(thread, NULL);
    s = until(pages[1], 300);
    rk_scanout_read(pages[0], &s);
    CHECK(s.hidden && s.busy == 1u << b[0] && plane != library_picture);
    const uint32_t before = flips;
    CHECK(!rk_scanout_show(library, mode.epoch, b[1], 2)); /* kept, not shown */
    rk_scanout_read(pages[0], &s);
    CHECK(flips == before && s.busy == 1u << b[1] && s.serial == 1);
    rk_scanout_leave(game);
    s = until(pages[0], 2);
    CHECK(!s.hidden && flips == before + 1 && plane == library_picture + 1);

    /* A refused flip: nothing of the old mode is left, the client starts over. */
    broken = 1;
    CHECK(!rk_scanout_show(library, mode.epoch, b[2], 3));
    while (!rk_scanout_lost(broker)) usleep(1000);
    CHECK(!open_framebuffers && rk_scanout_show(library, mode.epoch, b[3], 4) == -116);
    broken = 0;
    rk_scanout_output(broker, &output, 60000);
    const uint32_t old = mode.epoch;
    CHECK(!rk_scanout_mode(library, &mode) && mode.epoch != old);
    CHECK(!rk_scanout_add(library, mode.epoch, &image, &from, &b[0]) && !rk_scanout_show(library, mode.epoch, b[0], 5));
    until(pages[0], 5);

    /* Two programs that come, draw and leave at any moment, while the mode changes. */
    for (unsigned round = 0; round < 40; ++round) {
        RKScanoutLease *other = rk_scanout_join(broker, RK_SCANOUT_GAME, pages[2]);
        uint32_t x = 0;
        CHECK(other && !rk_scanout_mode(other, &mode));
        if (!rk_scanout_add(other, mode.epoch, &image, &from, &x)) (void)rk_scanout_show(other, mode.epoch, x, round + 1);
        if (round % 3 == 0) usleep(round * 50);
        if (round % 5 == 0) rk_scanout_output(broker, &output, 60000);
        rk_scanout_leave(other);
    }
    rk_scanout_leave(library);
    CHECK(!open_framebuffers && !files);
    rk_scanout_output(broker, NULL, 0);
    rk_scanout_destroy(broker);
    printf("SCANOUT_TEST flips=%u framebuffers=%u left=%u\n", flips, names, open_framebuffers);
    return 0;
}
