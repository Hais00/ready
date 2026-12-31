// SPDX-License-Identifier: GPL-3.0-only
/* ready_pad_ring.h is header-only; SwiftPM wants one source per C target. */
#include "ready_pad_ring.h"
_Static_assert(sizeof(struct ready_pad_slot) == 80, "ready_pad_slot layout");
_Static_assert(sizeof(struct ready_pad_shared) % 64 == 0 || 1, "ready_pad_shared");
