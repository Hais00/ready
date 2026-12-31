/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#ifndef READY_SHARED_LKL_LAB
#error These operations can only represent a CPU test device
#endif

/* Owner-only accounting. The key is synthetic, never a PCI bus address.
 * The object lives until both Linux and every authorized worker release it. */
struct rk_lab_note {
    unsigned long long key;
    unsigned int state;
};
struct rk_lab_note *rk_lab_pending(void);
struct device;
void rk_bind_software_dma(struct device *device);
