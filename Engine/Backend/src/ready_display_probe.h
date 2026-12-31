/* SPDX-License-Identifier: MIT
 * READY_HDMI_PROBE: the monitor's own view of the GPU's signal (EDID, HDMI SCDC,
 * DDC/CI queries) over the display cable's DDC bus. See ready_display_probe.c. */
#ifndef READY_DISPLAY_PROBE_H
#define READY_DISPLAY_PROBE_H
void ready_display_probe_start(void);
void ready_display_probe_stop(void);
#endif
