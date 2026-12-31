/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Stick calibration and processing: centre, 360-degree circularity map, dead
 * zones, curve, snapping, bidirectional linearisation, hysteresis, angular
 * filter, smoothing and radial gain. The order, formulas and limits are those of
 * the DualSenseMapper project, so its profiles give the same output here.
 *
 * Processing allocates nothing and takes no lock; calibration capture belongs to
 * the same thread (the HID thread) and is observed through snapshots.
 */
#ifndef READY_INPUT_STICK_H
#define READY_INPUT_STICK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READY_STICK_MAP        360
#define READY_STICK_GAIN_BINS  64
#define READY_STICK_SECTORS    24

typedef enum { READY_DEADZONE_NONE, READY_DEADZONE_AXIAL, READY_DEADZONE_RADIAL, READY_DEADZONE_SQUARE } ready_deadzone_mode;
typedef enum { READY_CURVE_LINEAR, READY_CURVE_SQUARED, READY_CURVE_AGGRESSIVE, READY_CURVE_WIDE } ready_curve;

/* Field by field the persistent part of the mapper's profile for one stick. */
typedef struct {
    /* StickCalibrationData: raw units are 0-255 with fractions on finer pads. */
    bool  center_calibrated, circularity_calibrated;
    float center_x, center_y, center_bias_x, center_bias_y;
    int   min_x, max_x, min_y, max_y;
    bool  auto_calibrate;
    float map[READY_STICK_MAP];
    bool  map_filled[READY_STICK_MAP];
    bool  map_filled_present;

    ready_deadzone_mode mode;
    float deadzone, anti_deadzone;
    bool  scaled, smoothing;
    float smoothing_factor;
    ready_curve curve;
    float sensitivity, radial_gain, outer_deadzone;
    bool  natural_outer_curve;
    float angle_snapping, backlash, return_aggressiveness;
    bool  angular_filter;
    float angular_filter_strength;
    bool  angular_filter_adaptive;
    bool  bidirectional, bidirectional_calibrated;
    float bidirectional_strength;
    bool  bidirectional_angular, bidirectional_angular_calibrated;
    float bidirectional_angular_strength;
    float bidirectional_quality;
    float outbound[READY_STICK_GAIN_BINS], inbound[READY_STICK_GAIN_BINS];
    float angular_outbound[READY_STICK_SECTORS], angular_inbound[READY_STICK_SECTORS];
} ready_stick_settings;

void ready_stick_settings_default(ready_stick_settings *settings);
/* Clamps every value to the mapper's limits; non-finite numbers become defaults. */
void ready_stick_settings_normalize(ready_stick_settings *settings);

/* Calibrator + processor of one stick. Opaque, fixed size, no pointer inside. */
typedef struct ready_stick ready_stick;
size_t ready_stick_size(void);
void ready_stick_init(ready_stick *stick);
/* Applies new settings and keeps the filter state when the calibration is unchanged. */
void ready_stick_apply(ready_stick *stick, const ready_stick_settings *settings);
/* Current settings, including what auto-expand and calibration learned. */
void ready_stick_export(const ready_stick *stick, ready_stick_settings *settings);

/* raw_x, raw_y: 0-255 scale, y grows downwards as in HID. Output: -1..1, up positive. */
void ready_stick_process(ready_stick *stick, float raw_x, float raw_y, float *x, float *y);
/* Time between the previous sample and the next one given to ready_stick_process, 4000
 * (250 Hz) until set. The stages with memory (bidirectional linearization, return, angular
 * filter, smoothing) and the wizard's measurements work in this time, not in samples: the
 * same stick movement gives the same output and the same calibration at any report rate. */
void ready_stick_set_interval(ready_stick *stick, float microseconds);
/* True once after auto-expand or a capture changed persistent data. */
bool ready_stick_take_dirty(ready_stick *stick);

/* Wizard. The HID thread feeds samples through ready_stick_process while a
 * capture is active. Steps may be skipped except circularity, as in the mapper. */
typedef enum {
    READY_CAPTURE_IDLE, READY_CAPTURE_CENTER, READY_CAPTURE_CIRCULARITY, READY_CAPTURE_FLICK,
} ready_capture_step;

typedef struct {
    ready_capture_step step;
    float raw_x, raw_y;                 /* last sample, 0-255 scale */
    int   center_sessions;
    bool  center_stable;
    float center_x, center_y;           /* candidate */
    float circularity;                  /* 0-1 of the 360 degrees */
    float circularity_sectors;          /* 0-1 of 72 sectors */
    float map[READY_STICK_MAP];
    bool  map_filled[READY_STICK_MAP];
    float max_radius;
    int   outbound_samples, inbound_samples;
    float peak_magnitude;
    float magnitude_coverage, angular_coverage;  /* 0-1 */
    int   outbound_counts[READY_STICK_GAIN_BINS], inbound_counts[READY_STICK_GAIN_BINS];
    int   angular_outbound_counts[READY_STICK_SECTORS], angular_inbound_counts[READY_STICK_SECTORS];
} ready_capture_snapshot;

typedef struct {
    bool  applied;
    int   outbound_samples, inbound_samples;
    float mismatch_before, mismatch_after, quality;
} ready_flick_result;

void ready_stick_capture_begin(ready_stick *stick, ready_capture_step step);
void ready_stick_capture_snapshot(const ready_stick *stick, ready_capture_snapshot *snapshot);
/* Centre: the user let go and pressed "next": stores one stable session. */
bool ready_stick_capture_center_session(ready_stick *stick);
/* Ends the step and applies it. Returns false (and keeps capturing) when the
 * samples are not enough by the mapper's thresholds. */
bool ready_stick_capture_finish(ready_stick *stick, ready_flick_result *flick);
/* Restores what was active before the capture began. */
void ready_stick_capture_cancel(ready_stick *stick);

#ifdef __cplusplus
}
#endif
#endif
