/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Which windows of the video memory BAR clients have seen, and the proof that one
 * may serve somebody else while other clients still run.
 *
 * All windows are ranges of one VM object. Its reference count says how many views
 * exist, not whose they are. For a process of the same user the kernel also tells,
 * without a task port, which object every range of its address space shows. So
 *
 *   all references = the owner's + a constant number in the kernel + the live clients'
 *
 * leaves none for the copy of a crashed client, a descendant, a right in flight or a
 * third process. At that moment a window that no live client maps is seen by nobody,
 * and nobody has anything left to see it with. Clients that have a view are halted
 * meanwhile and the owner leaves its own alone, so none moves between the two counts. Only ranges found again
 * during the halt are counted: an error can refuse the proof, never give it.
 *
 * While a crashed client's copy exists no window can be proved, not even another
 * client's. They all wait, and new windows are lent as long as RK_BACK_MOST lasts. */
#pragma once
#include "RangeGrant.h"
#include <pthread.h>

typedef enum {
    RK_HELD_NEW,  /* never lent */
    RK_HELD_LENT, /* a client may read and write it */
    RK_HELD_IDLE, /* given back, its memory still exists: it can be lent to the same client again */
    RK_HELD_BACK, /* its memory or its client is gone, waits for the proof */
    RK_HELD_FREE, /* proved */
} RKHeldState;
typedef struct RKHeld {
    struct RKHeld *next;
    RKRun *runs;    /* as offsets in the BAR */
    unsigned count;
    uint64_t bytes, since;
    RKHeldState state;
    bool ended;     /* the client's session is over */
} RKHeld;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    void *alias;
    uint64_t object, lent;
    unsigned constant; /* outside references before the first loan */
    unsigned stage; /* of the group test: 1 both can draw, 2 the first is gone, 3 it runs again */
    bool open; /* proved clean with no client left: the workers may give everything back */
    /* With a service, which proves windows while clients run. */
    bool service, pressed;
    RKHeld *held;
    unsigned back, ended;  /* windows waiting for the proof, and how many of them have no client */
    uint64_t back_bytes, oldest;
    unsigned moving;       /* workers that change the owner's own views just now */
    _Atomic unsigned free; /* proved, not given back yet */
    uint64_t refused;      /* when a client last waited in vain */
} RKWindow;

/* Video memory that may wait for a proof. Beyond it no new window is made. */
#define RK_BACK_MOST (UINT64_C(1) << 30)

/* Around every change of the owner's own views while clients run. */
void rk_window_move(RKWindow *window, bool begins);
/* With the lock. `ended`: no session will ask for this window again. */
void rk_held_set(RKWindow *window, RKHeld *held, RKHeldState state, bool ended);
void rk_held_drop(RKWindow *window, RKHeld *held); /* leaves the record to the caller */

enum { RK_PEERS = 64 };
typedef struct { uint64_t address, bytes, offset; } RKView;
typedef struct { RKView *at; unsigned count, room; } RKViews;
typedef struct {
    uint64_t object;
    RKViews own, peer[RK_PEERS];
    audit_token_t who[RK_PEERS];
    unsigned peers;
    /* of the last proof */
    unsigned freed, halted, halted_us;
    uint64_t bytes;
} RKProof;

/* Reads the address spaces. Slow, halts nobody. A view lent meanwhile spoils the proof,
 * one given back does not. With the window's lock nothing is lent meanwhile. */
bool rk_proof_look(RKProof *proof, uint64_t object, const audit_token_t *peers, unsigned count);
/* With the window's lock, and nothing moving. */
bool rk_proof_settle(RKProof *proof, RKWindow *window);
void rk_proof_end(RKProof *proof);
