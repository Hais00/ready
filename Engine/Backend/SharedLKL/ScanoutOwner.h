/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * For the process that owns the card, after the driver and nvidia-drm started:
 *
 *   RKMonitor *monitor = ready_scanout_open_v1();
 *   worker.scanout = ready_scanout_service_v1(monitor); worker.scanout_rank = ...;
 *   ... every client has ended ...
 *   ready_scanout_close_v1(monitor);
 *
 * READY_DISPLAY_CONNECTOR and READY_DISPLAY_MODE=WIDTHxHEIGHT@HERTZ choose
 * the output. 119.880 is one exact rate, 120 is any that rounds to it and a number
 * from 1000 is in millihertz. Without them, or when the monitor does not have that
 * mode, it is the first monitor, at its own resolution and highest rate. The library
 * can ask for another one later (ReadyScanoutPort.configure). */
#pragma once
#include "Scanout.h"
#define READY_SCANOUT_OPEN_SYMBOL "ready_scanout_open_v1"
#define READY_SCANOUT_SERVICE_SYMBOL "ready_scanout_service_v1"
#define READY_SCANOUT_CLOSE_SYMBOL "ready_scanout_close_v1"
typedef struct RKMonitor RKMonitor;
RKMonitor *ready_scanout_open_v1(void);
RKScanout *ready_scanout_service_v1(RKMonitor *monitor);
void ready_scanout_close_v1(RKMonitor *monitor);
