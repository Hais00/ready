/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "Peer.h"
/* Darwin client side of the Linux userspace loader. A single client per
 * process. No kernel code or native hardware acquisition in this object. */
bool rk_elf_try(long number, const long *args, long *result);
int rk_elf_ioctl(int fd, unsigned long request, void *argument);
void rk_elf_start(RKClient *service);
int rk_elf_seed(void);
int rk_elf_end(void);
