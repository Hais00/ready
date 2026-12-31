/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* What each video output of the GPU is really doing, read from the monitor itself.
 *
 * "Cable connected" (hot plug, EDID) is not "the monitor shows our picture": a monitor in standby
 * or on another input keeps its EDID readable. The receiver's own registers tell the truth:
 *   - HDMI 2.0/2.1: SCDC (DDC address 0x54) answers only while the HDMI receiver is powered, and
 *     reports clock detection and channel/lane lock;
 *   - DisplayPort: DPCD over AUX reports the sink's power state, lane lock and "in sync";
 *   - any port, when the monitor implements it: DDC/CI power mode (VCP 0xD6) and input (VCP 0x60).
 * HDMI 1.4 / DVI sinks without DDC/CI have no return channel: only "connected" is known there.
 * See ready_display_state.c. */
#ifndef READY_DISPLAY_STATE_H
#define READY_DISPLAY_STATE_H
#include <stddef.h>
#include <stdint.h>

enum { READY_DISPLAY_KIND_UNKNOWN = 0, READY_DISPLAY_KIND_HDMI = 1, READY_DISPLAY_KIND_DISPLAYPORT = 2 };

/* Tri-state answers: 1 yes, 0 no, -1 the monitor gives no way to know. */
typedef struct ready_display_state {
    uint32_t id;          /* driver's id of the output (NVIDIA display id bit; DRM connector index) */
    int kind;             /* READY_DISPLAY_KIND_* */
    int connected;        /* the driver detects a monitor on the cable */
    int awake;            /* the monitor's receiver for this port answers (SCDC / AUX) */
    int signal;           /* the receiver sees our signal (HDMI clock detected; DP link configured) */
    int locked;           /* the receiver is locked on it: a picture can be shown */
    int frl;              /* HDMI 2.1 fixed rate link in use (0 = TMDS), -1 unknown or not HDMI */
    int power_mode;       /* DDC/CI VCP 0xD6: 1 on, 2 standby, 3 suspend, 4/5 off; -1 not reported */
    int input;            /* DDC/CI VCP 0x60 (monitor's selected input); -1 not reported */
    char name[48];        /* "hdmi", "dp", with the DDC port when known */
    char detail[200];     /* raw registers, for logs */
} ready_display_state;

/* Direct SST panel: lane training can remain valid while the first
 * receive port reports loss of stream sync (DPCD 0x205 bit 0). */
static inline int ready_dp_stream_locked(unsigned lanes, const uint8_t status[4])
{
    if (lanes != 1 && lanes != 2 && lanes != 4) return 0;
    const unsigned all = status[0] | (unsigned)status[1] << 8;
    const unsigned mask = lanes == 4 ? 0x7777 : lanes == 2 ? 0x0077 : 0x0007;
    return (all & mask) == mask && (status[2] & 1) && (status[3] & 1);
}

static inline int ready_display_receiver_awake(const ready_display_state *state)
{
    if (!state->connected || state->awake != 1 || state->power_mode > 1) return 0;
    const int hdmi = state->input == 0x11 || state->input == 0x12;
    const int dp = state->input == 0x0f || state->input == 0x10;
    return !(state->kind == READY_DISPLAY_KIND_HDMI && dp) &&
           !(state->kind == READY_DISPLAY_KIND_DISPLAYPORT && hdmi);
}

/* Fills up to CAPACITY outputs that have a monitor connected; returns how many. DDCCI = 1 also
 * asks the monitor over DDC/CI (two 50 ms exchanges per output). Thread safe. */
unsigned ready_linux_gpu_display_states_v1(ready_display_state *out, unsigned capacity, int ddcci);

/* One line per output on stderr ("READY_DISPLAY_STATE ..."), tagged WHAT. */
void ready_display_state_log(const char *what, int ddcci);

/* READY_DISPLAY_STATE=<ms>: log the states every <ms> while the GPU is in use (diagnostics). */
void ready_display_state_start(void);
void ready_display_state_stop(void);
#endif
