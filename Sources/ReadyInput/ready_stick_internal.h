/* SPDX-License-Identifier: GPL-3.0-only */
/* Shared by the stick processing and the calibration capture. Not public. */
#ifndef READY_STICK_INTERNAL_H
#define READY_STICK_INTERNAL_H

#include "ready_input_stick.h"

#include <math.h>

/* No fused multiply-add: the same numbers on every compiler. Here, so that it also
 * covers the inline functions below. */
#pragma STDC FP_CONTRACT OFF

#define STICK_RECENT     96   /* centre samples kept, one per 4 ms: 384 ms */
#define STICK_SESSIONS   32
#define STICK_GAIN_MIN   0.60f
#define STICK_GAIN_MAX   1.75f
#define STICK_PI         3.14159274101257324219f

/* The stages with memory work in time, not in samples: speeds and thresholds are defined
 * over STICK_SPAN (one report of a 250 Hz pad, which their constants were chosen for) and
 * the path between two samples is followed in steps of at most STICK_SUBSTEP, so the
 * result is the same whatever the report rate. */
#define STICK_SPAN       0.004f
#define STICK_SUBSTEP    0.0005f
#define STICK_LAG        72
#define STICK_PENDING    64
#define STICK_GUARD      0.008    /* seconds before a turn that a flick table leaves out */
#define STICK_START      0.006    /* and after it */

/* The last values of a signal with their times, to read it STICK_SPAN ago. */
typedef struct {
    double time[STICK_LAG];
    float  value[STICK_LAG];
    int    next, count;
} stick_lag;

/* How far the magnitude trembles without going anywhere. It rises within one window of
 * tremor and falls slowly; a reversal smaller than it is not a change of direction. */
typedef struct {
    float low, high, first, last, previous;
    float time;
    int   turns, sign, samples;
    bool  open;
    float band;
} stick_jitter;

typedef struct {          /* 4. bidirectional linearization */
    stick_lag lag;
    float offset;         /* corrected minus measured magnitude */
    float last, angle;
    bool  angle_valid;
    int   direction;      /* 1 outbound, -1 inbound, 0 not known yet */
    float extreme;        /* furthest magnitude of this stroke */
} stick_linear;

typedef struct {          /* 5. return */
    stick_lag lag;
    float weight;         /* 0 held or pushed, 1 returning */
} stick_return;

typedef struct {          /* 6. angular filter */
    stick_lag lag;
    bool  valid;
    float angle;
} stick_angular;

typedef struct {
    int recent_x[STICK_RECENT], recent_y[STICK_RECENT], recent_next, recent_count;
    float recent_credit;                /* 4 ms steps not yet recorded for the centre */
    int session_x[STICK_SESSIONS], session_y[STICK_SESSIONS], session_count;

    /* Flicks: distance travelled and time spent in each bin, each way. */
    float outbound_sum[READY_STICK_GAIN_BINS], inbound_sum[READY_STICK_GAIN_BINS];
    float outbound_time[READY_STICK_GAIN_BINS], inbound_time[READY_STICK_GAIN_BINS];
    float angular_outbound_sum[READY_STICK_SECTORS], angular_inbound_sum[READY_STICK_SECTORS];
    float angular_outbound_time[READY_STICK_SECTORS], angular_inbound_time[READY_STICK_SECTORS];
    float outbound_seconds, inbound_seconds;
    float peak;
    /* Pieces of a stroke wait STICK_GUARD before they count: those just before the stick
     * turns or stops, where a slow pad cuts the corner, are dropped with those just after. */
    struct { double time; float distance, seconds; short bin, sector; short direction; } pending[STICK_PENDING];
    int    pending_first, pending_count;
    double stroke_start;
} stick_capture;

struct ready_stick {
    ready_stick_settings live;       /* what processing uses now, always normalized */

    double clock;                    /* seconds of this stick's samples */
    float  interval;                 /* seconds since the previous sample */
    bool   primed;                   /* there is a previous sample */
    float  before_x, before_y;       /* it, after the stages without memory */
    stick_jitter  jitter;
    stick_linear  linear;
    stick_return  returning;
    stick_angular angular;
    bool   smooth_valid;             /* 7. smoothing: its output and what it last received */
    float  smooth_x, smooth_y, smooth_from_x, smooth_from_y;

    bool  dirty;
    ready_capture_step step;
    float raw_x, raw_y;

    ready_stick_settings committed;  /* while capturing: what cancel restores and export reports */
    stick_capture capture;
};

/* The parts of the settings a capture step produces. */
void ready_stick_copy_center(ready_stick_settings *to, const ready_stick_settings *from);
void ready_stick_copy_range(ready_stick_settings *to, const ready_stick_settings *from);
void ready_stick_copy_gains(ready_stick_settings *to, const ready_stick_settings *from);

/* Capture side of one sample. x and y are whole raw units. */
void ready_stick_capture_raw(ready_stick *stick, int x, int y);
/* A piece of a flick ending at `now`: `distance` travelled along `direction` (1 out, -1 in)
 * in `seconds`; 0 seconds when the stick is slower than a flick. */
void ready_stick_capture_motion(ready_stick *stick, double now, float magnitude, float distance, float seconds, int direction, int bin, int sector);
/* The stroke turned or began at `now`. */
void ready_stick_capture_turn(ready_stick *stick, double now);

/* Everything after the calibrator: x and y already in -1..1, up positive. */
void ready_stick_process_normalized(ready_stick *stick, float x, float y, float *out_x, float *out_y);

static inline float stick_clamp(float value, float low, float high) {
    if (!__builtin_isfinite(value) || value < low) return low;
    return value > high ? high : value;
}
static inline float stick_clamp01(float value) { return stick_clamp(value, 0.0f, 1.0f); }
static inline float stick_lerp(float from, float to, float t) { return from + (to - from) * t; }
/* A fraction of the way covered in STICK_SPAN, as the fraction covered in `seconds`. */
static inline float stick_fraction(float per_span, float seconds) {
    if (per_span >= 1.0f) return 1.0f;
    if (per_span <= 0.0f || seconds <= 0.0f) return 0.0f;
    return 1.0f - powf(1.0f - per_span, seconds / STICK_SPAN);
}

#endif
