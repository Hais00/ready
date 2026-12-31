/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * One owner, programs that come and go for hours. Join.h has the other side. The one program
 * that is not started here is a title for macOS (--join … title): it comes to a door of its own.
 *
 *   Ready ─┬─ ReadyGPUOwner --service SOCKET ─┬─ the library
 *          ├─ ReadyGPUOwner --join … library  └─ a game, its Wine
 *          └─ ReadyGPUOwner --join … game
 *
 * Every program has a thread of its own here, which starts it, lets it in at an address
 * of its own and reaps it, and a second one that does its requests (Control.c) from
 * when it asks for the card. So a program that hangs, never asks for the card or ends
 * badly holds up nobody. A third kind, one for all, proves the windows (Window.h). */
#pragma once
#include "Control.h"

typedef struct {
    int listener;             /* of rk_service_listen() */
    const char *path;
    RKServeControl serve;
    struct RKScanout *monitor; /* NULL: the card has none */
    /* What the one DMA budget holds now. */
    bool (*dma)(uint64_t *charged, uint64_t *limit, uint64_t *peak);
} RKServiceOptions;

/* Before the card is claimed. TERM, INT, HUP and the end of standard input ask the
 * service to end from here on. The address is new, in a private directory of this user.
 * The programs' own addresses, p1 and up, lie next to it. Returns a socket, or -1. */
int rk_service_listen(const char *path);
/* Until it is asked to end. Returns when no program is left and no view of the card's
 * memory exists in any process, however long that takes. 0, or 1 when a program's
 * session did not give everything back. */
int rk_service_run(const RKServiceOptions *options);
/* One line for Ready. Never waits for its reader. */
void rk_service_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
