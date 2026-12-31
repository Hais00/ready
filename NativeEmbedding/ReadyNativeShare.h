// SPDX-License-Identifier: GPL-3.0-only
// Client half of the shared Metal memory: the renderer sends one memory entry
// per shared block to a private Mach port, and the client maps it.
#ifndef READY_NATIVE_SHARE_H
#define READY_NATIVE_SHARE_H
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Checks in a random one-use service name and draws the nonce that every
// message must carry. One channel per process until RNSClose.
bool RNSPrepare(char name[128], uint64_t *nonce);
// A block of this process, mapped by its owner: RNSForget leaves the memory alone.
bool RNSAdopt(uint64_t id, void *base, uint64_t length);
// The mapped base of a block, receiving messages until the id is known.
// NULL after three seconds without it.
void *RNSBlock(uint64_t id);
// Mapped bytes of a known block, otherwise zero.
uint64_t RNSLength(uint64_t id);
// Unmaps a block. Every pointer into it becomes invalid.
void RNSForget(uint64_t id);
// Unmaps everything and gives up the port.
void RNSClose(void);

#ifdef __cplusplus
}
#endif
#endif
