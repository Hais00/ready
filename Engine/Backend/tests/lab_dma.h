/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Dedicated simulator, with no public device selector or native GPU API. */
int lab_dma_begin(uint64_t clients);
void *lab_dma_map(uint64_t client, void *aligned, uint64_t bytes);
uint64_t lab_dma_key(const void *lease);
void lab_dma_drop(void *lease);
void lab_dma_finish(void);

#ifdef __cplusplus
}
#endif
