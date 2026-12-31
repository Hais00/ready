/* SPDX-License-Identifier: MIT */
#ifndef READY_DRIVER_MEMORY_H
#define READY_DRIVER_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct lkl_host_operations;
struct lkl_openpci_bridge;

/* One owner per backend lifetime. These locks are independent of OpenPCI's DMA wiring. */
bool ready_driver_memory_start(struct lkl_host_operations *ops);
void ready_driver_memory_stop(void);
bool ready_driver_pin_image(const void *address, size_t bytes, const char *role);
bool ready_driver_pin_dependency(const void *address, size_t bytes);
void ready_driver_pin_control(const void *allocation);
void ready_driver_pin_static(const void *address, size_t bytes);
bool ready_driver_unpin(const void *owner);
void ready_driver_memory_report(void);
void ready_driver_verify_images(void);

/* The firmware worker starts its page scan after the ICD has been loaded. */
size_t ready_driver_kernel_budget(void);
void ready_driver_kernel_usage(size_t bytes);
void ready_driver_lkl_step(const struct lkl_openpci_bridge *bridge, uint64_t now_ns, bool pressure);
void ready_driver_lkl_stop(void);

#endif
