// SPDX-License-Identifier: GPL-3.0-only
// The border between the Metal frontend, in the library injected into a game, and
// ReadyNativeLocal.dylib, the renderer in the same process. Everything is reached
// through the tables below: neither side needs a symbol of the other.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Requests keep the numbers, arguments and payloads they have on the wire
// (ReadyNativeTransport.c, wire.rs), without a header and without the ring.
enum { RNMLocalMessage = 1024 };    // Bytes of every message buffer.

// Bytes that go with a request. Without a release they are the caller's until the
// call returns, and are copied. With one they are lent: they must not change until
// it is called, once, on any thread, whatever becomes of the request.
typedef struct {
    const void *bytes;
    size_t length;
    void (*release)(void *owner);
    void *owner;
} RNMLocalPiece;

// Totals since the session began.
typedef struct {
    uint64_t asked, posted;             // answered to a waiting caller, and queued
    uint64_t ahead, turned;             // creations made past the queue, and in their turn
    uint64_t submitted, presented, failed;
    uint64_t lentBytes, copiedBytes, returnedBytes;
    uint64_t roomNS, queueNS;           // callers waited for room, submissions in the queue
} RNMLocalTotals;

// The renderer. Zero is success; else the message says why.
typedef struct {
    void *session;
    // Answers before it returns. Any thread, but no callback of RNMLocalEvents.
    int (*ask)(void *session, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2],
               void *output, size_t capacity, uint64_t *value, size_t *written, char *message);
    // Queues in the order of the calls and returns, without waiting for the
    // renderer unless the queue is full. The two pieces of a submission are its
    // records and its inline data, both lent or both copied.
    int (*post)(void *session, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2],
                char *message);
    void (*totals)(void *session, RNMLocalTotals *totals);
} RNMLocalRenderer;

// What the renderer tells the frontend, on threads of its own and never two of the
// first two at once. None of them may wait for the renderer or call it.
typedef struct {
    void *context;
    // One per serial, in order. The message is borrowed, NULL on success.
    void (*completed)(void *context, uint64_t serial, const char *error, uint64_t gpuNS);
    // One per ticket, in order. The callee frees bytes with free().
    void (*packet)(void *context, uint64_t ticket, void *bytes, size_t length, uint64_t gpuNS,
                   const char *error);
    // GPU work writes these bytes of a buffer with a twin. Before it completes.
    void (*written)(void *context, uint64_t buffer, uint64_t offset, uint64_t length);
    // A block of shared memory, before the reply that first names it. These are the
    // runtime's own pages: they stay mapped until unshared returned.
    void (*shared)(void *context, uint64_t share, void *base, size_t length);
    void (*unshared)(void *context, uint64_t share);
    // Nothing more will come: whatever is still owed has failed.
    void (*lost)(void *context, const char *reason);
} RNMLocalEvents;

enum { ReadyNativeLocalVersion = 1 };
typedef struct ReadyNativeLocalHost {
    uint32_t version, size;             // ReadyNativeLocalVersion, sizeof this
    const RNMLocalEvents *events;       // valid until the process ends
    // Makes the renderer the session of this process, for good. False: it already
    // has one, or the renderer's first answers are not usable.
    bool (*install)(const RNMLocalRenderer *renderer);
    // Refuses new calls and waits for the running ones. Work already queued stays.
    bool (*uninstall)(void *session);
} ReadyNativeLocalHost;

// Exported by ReadyNativeLocal.dylib.
//
// Start checks the components of the Ready bundle the library lies in, opens the
// driver and is admitted by the GPU owner, all from the environment Ready gave this
// process, then installs itself. Zero is success. A failure prints its reason, and
// cannot be tried again.
int ready_native_local_start(const ReadyNativeLocalHost *host);
// Drains and closes. Zero: everything was given back. One: the game still maps
// shared buffers, which stay valid until the process ends. A process may also end
// without it: exit() then waits a bounded time for the card.
int ready_native_local_stop(void);

// ---- The frontend's side, in ReadyNativeTransport.c ----

// The table for start. RNMConnect uses it when READY_NATIVE_LOCAL is set; tests
// install a renderer of their own with it.
__attribute__((visibility("hidden"))) const ReadyNativeLocalHost *RNMLocalHost(void);
__attribute__((visibility("hidden"))) bool RNMLocalSelected(void);
__attribute__((visibility("hidden"))) bool RNMLocalReadTotals(RNMLocalTotals *totals);

#ifdef __cplusplus
}
#endif
