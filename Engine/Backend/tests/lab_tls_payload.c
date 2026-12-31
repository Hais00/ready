/* SPDX-License-Identifier: GPL-3.0-only */
/* Compile freestanding for Linux AArch64. No host C library or device. */
static _Thread_local long slot = 0x1234;
long read_tls(void) { return slot; }
void write_tls(long value) { slot = value; }
