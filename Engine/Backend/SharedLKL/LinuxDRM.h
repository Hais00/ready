/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#ifndef READY_SHARED_LKL_LAB
#error This kernel interface is only for the offline multiprocess lab
#endif

/* All arguments live inside the owner. Never include these declarations
 * in the client ABI. Linux handles and fds are local to the worker. */
int rk_kernel_ioctl(int fd, unsigned int command, void *local);
int rk_is_vgem(int render);
struct rk_version;
int rk_get_version(int render, struct rk_version *version);
int rk_get_prime_cap(int render, unsigned long long *bits);
int rk_export_prime(int render, unsigned int handle, unsigned int flags);
int rk_memfd_flags(void);
int rk_export_page(int udma, int memfd, unsigned long long offset, unsigned long long length);
int rk_import_prime(int render, int dmabuf, unsigned int *handle);
int rk_drop_gem(int render, unsigned int handle);
int rk_reserve_write(int render, unsigned int handle, unsigned int *fence);
int rk_signal_write(int render, unsigned int fence);
int rk_export_sync(int dmabuf);
int rk_import_sync(int dmabuf, int sync);
int rk_sync_status(int sync);
int rk_cpu_access(int dmabuf, int write, int finish);
