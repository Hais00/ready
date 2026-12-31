// SPDX-License-Identifier: GPL-3.0-only
// Stand-in, see ReadyNativeMetal.h in this folder.
#pragma once
#include <stdint.h>
typedef struct { uint64_t faults; } RNTStats;
static inline RNTStats RNTReadStats(void) { return (RNTStats){0}; }
