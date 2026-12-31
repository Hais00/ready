/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Calibration capture: centre sessions, circularity map and flick tables, with
 * the thresholds of the DualSenseMapper wizard. Each step works on the live
 * settings and leaves the previous ones in `committed` until it succeeds.
 */
#include "ready_stick_internal.h"

#include <math.h>
#include <string.h>

#define CENTER_MIN_SAMPLES   40
#define CENTER_MAX_DEVIATION 2
#define CENTER_TRIM          6
#define CENTER_MIN_SESSIONS  6
#define CENTER_MIN_AGREEING  4    /* ceil(6 * 0.66) */
#define CIRCLE_NOISE         10.0f
#define CIRCLE_EMPTY         64.0f
#define CIRCLE_SECTORS       72
#define CIRCLE_MIN_COVERAGE  0.70f
/* 4 ms steps of flick each way, 240 ms. The mapper wanted 90 of its samples, but counted the
 * turns of every flick; here a flick gives the part between them (STICK_START, STICK_GUARD). */
#define FLICK_MIN_SAMPLES    60

/* Samples --------------------------------------------------------------------- */

static void measure_circle(ready_stick_settings *s, int x, int y) {
    if (x < s->min_x) s->min_x = x;
    if (x > s->max_x) s->max_x = x;
    if (y < s->min_y) s->min_y = y;
    if (y > s->max_y) s->max_y = y;

    float dx = (float)x - s->center_x, dy = (float)y - s->center_y;
    float distance = sqrtf(dx * dx + dy * dy);
    if (distance < CIRCLE_NOISE) return;
    float angle = atan2f(dy, dx) * 180.0f / STICK_PI;
    if (angle < 0.0f) angle += 360.0f;
    int index = (int)angle;
    if (index >= READY_STICK_MAP) index = 0;
    if (distance > s->map[index]) {
        s->map[index] = distance;
        s->map_filled[index] = true;
    }
}

void ready_stick_capture_raw(ready_stick *stick, int x, int y) {
    if (stick->step == READY_CAPTURE_CIRCULARITY) {
        measure_circle(&stick->live, x, y);
        return;
    }
    stick_capture *c = &stick->capture;
    /* One sample per 4 ms: the window and the minimum keep their length in time. */
    c->recent_credit += stick->interval / STICK_SPAN;
    if (c->recent_credit < 0.999f) return;
    c->recent_credit = c->recent_credit < 2.0f ? c->recent_credit - 1.0f : 0.0f;
    c->recent_x[c->recent_next] = x;
    c->recent_y[c->recent_next] = y;
    c->recent_next = (c->recent_next + 1) % STICK_RECENT;
    if (c->recent_count < STICK_RECENT) c->recent_count++;
}

static void count_piece(stick_capture *c, int direction, int bin, int sector, float distance, float seconds) {
    if (direction > 0) {
        c->outbound_sum[bin] += distance;
        c->outbound_time[bin] += seconds;
        if (sector >= 0) {
            c->angular_outbound_sum[sector] += distance;
            c->angular_outbound_time[sector] += seconds;
        }
        c->outbound_seconds += seconds;
    } else {
        c->inbound_sum[bin] += distance;
        c->inbound_time[bin] += seconds;
        if (sector >= 0) {
            c->angular_inbound_sum[sector] += distance;
            c->angular_inbound_time[sector] += seconds;
        }
        c->inbound_seconds += seconds;
    }
}

void ready_stick_capture_turn(ready_stick *stick, double now) {
    stick_capture *c = &stick->capture;
    c->pending_count = 0;
    c->stroke_start = now;
}

/* The tables come from distance over time, the mean speed in each bin, whatever the report
 * rate; a piece that goes back within the tremor of a stroke takes its distance off. */
void ready_stick_capture_motion(ready_stick *stick, double now, float magnitude, float distance, float seconds, int direction, int bin, int sector) {
    stick_capture *c = &stick->capture;
    if (magnitude > c->peak) c->peak = magnitude;
    if (seconds <= 0.0f) {             /* slower than a flick: the stroke ends here */
        ready_stick_capture_turn(stick, now);
        return;
    }
    while (c->pending_count && c->pending[c->pending_first].time <= now - STICK_GUARD) {
        count_piece(c, c->pending[c->pending_first].direction, c->pending[c->pending_first].bin, c->pending[c->pending_first].sector,
                    c->pending[c->pending_first].distance, c->pending[c->pending_first].seconds);
        c->pending_first = (c->pending_first + 1) % STICK_PENDING;
        c->pending_count--;
    }
    if (now - c->stroke_start < STICK_START) return;
    if (c->pending_count == STICK_PENDING) {   /* steps shorter than expected: the oldest counts now */
        count_piece(c, c->pending[c->pending_first].direction, c->pending[c->pending_first].bin, c->pending[c->pending_first].sector,
                    c->pending[c->pending_first].distance, c->pending[c->pending_first].seconds);
        c->pending_first = (c->pending_first + 1) % STICK_PENDING;
        c->pending_count--;
    }
    int slot = (c->pending_first + c->pending_count++) % STICK_PENDING;
    c->pending[slot].time = now;
    c->pending[slot].distance = distance;
    c->pending[slot].seconds = seconds;
    c->pending[slot].bin = (short)bin;
    c->pending[slot].sector = (short)sector;
    c->pending[slot].direction = (short)direction;
}

/* Centre ------------------------------------------------------------------------ */

static int median(const int *values, int count) {
    int sorted[STICK_RECENT];
    for (int i = 0; i < count; i++) {
        int j = i;
        for (; j > 0 && sorted[j - 1] > values[i]; j--) sorted[j] = sorted[j - 1];
        sorted[j] = values[i];
    }
    return count & 1 ? sorted[count / 2] : (sorted[count / 2 - 1] + sorted[count / 2]) / 2;
}

static int deviation(const int *values, int count, int middle) {
    int distances[STICK_RECENT];
    for (int i = 0; i < count; i++) distances[i] = values[i] < middle ? middle - values[i] : values[i] - middle;
    return median(distances, count);
}

/* Mean of the points close to the median; false when fewer than `least` are. */
static bool trimmed_center(const int *xs, const int *ys, int count, int least, int *x, int *y) {
    int middle_x = median(xs, count), middle_y = median(ys, count);
    long sum_x = 0, sum_y = 0;
    int  used = 0;
    for (int i = 0; i < count; i++) {
        int dx = xs[i] - middle_x, dy = ys[i] - middle_y;
        if (dx < -CENTER_TRIM || dx > CENTER_TRIM || dy < -CENTER_TRIM || dy > CENTER_TRIM) continue;
        sum_x += xs[i];
        sum_y += ys[i];
        used++;
    }
    if (used < least) return false;
    *x = (int)round((double)sum_x / used);
    *y = (int)round((double)sum_y / used);
    return true;
}

static bool resting_center(const stick_capture *c, int *x, int *y) {
    int count = c->recent_count;
    if (count < CENTER_MIN_SAMPLES) return false;
    /* The moving stick fills the middle half with far values: the deviation shows it. */
    if (deviation(c->recent_x, count, median(c->recent_x, count)) > CENTER_MAX_DEVIATION) return false;
    if (deviation(c->recent_y, count, median(c->recent_y, count)) > CENTER_MAX_DEVIATION) return false;
    return trimmed_center(c->recent_x, c->recent_y, count, CENTER_MIN_SAMPLES, x, y);
}

bool ready_stick_capture_center_session(ready_stick *stick) {
    if (stick->step != READY_CAPTURE_CENTER) return false;
    stick_capture *c = &stick->capture;
    int  x, y;
    bool stable = resting_center(c, &x, &y);
    c->recent_next = c->recent_count = 0;
    if (!stable) return false;
    if (c->session_count == STICK_SESSIONS) {
        memmove(c->session_x, c->session_x + 1, sizeof c->session_x - sizeof c->session_x[0]);
        memmove(c->session_y, c->session_y + 1, sizeof c->session_y - sizeof c->session_y[0]);
        c->session_count--;
    }
    c->session_x[c->session_count] = x;
    c->session_y[c->session_count++] = y;
    return true;
}

static bool finish_center(ready_stick *stick) {
    const stick_capture *c = &stick->capture;
    if (c->session_count < CENTER_MIN_SESSIONS) return false;
    int x, y;
    if (!trimmed_center(c->session_x, c->session_y, c->session_count, CENTER_MIN_AGREEING, &x, &y)) {
        /* The sessions disagree. The mapper took the last raw value, read right after
         * the last session; here the stick may have moved since, the session has not. */
        x = c->session_x[c->session_count - 1];
        y = c->session_y[c->session_count - 1];
    }
    ready_stick_settings *s = &stick->committed;
    s->center_calibrated = true;
    s->center_x = (float)x;
    s->center_y = (float)y;
    s->center_bias_x = s->center_bias_y = 0.0f;
    return true;
}

/* Circularity ---------------------------------------------------------------------- */

static void begin_circularity(ready_stick_settings *s) {
    s->min_x = s->max_x = (int)s->center_x;
    s->min_y = s->max_y = (int)s->center_y;
    s->circularity_calibrated = false;
    for (int i = 0; i < READY_STICK_MAP; i++) s->map[i] = CIRCLE_EMPTY;
    memset(s->map_filled, 0, sizeof s->map_filled);
}

static float sector_coverage(const bool *filled) {
    const int width = READY_STICK_MAP / CIRCLE_SECTORS;
    int covered = 0;
    for (int sector = 0; sector < CIRCLE_SECTORS; sector++)
        covered += memchr(filled + sector * width, true, (size_t)width) != NULL;
    return (float)covered / (float)CIRCLE_SECTORS;
}

static int filled_distance(const bool *filled, int from, int step) {
    int distance = 1;
    while (!filled[(from + step * distance + READY_STICK_MAP) % READY_STICK_MAP]) distance++;
    return distance;
}

static void smooth_tables(float *values, int count, float side, float middle, bool circular) {
    float smoothed[READY_STICK_MAP];
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < count; i++) {
            int left = i > 0 ? i - 1 : circular ? count - 1 : i;
            int right = i < count - 1 ? i + 1 : circular ? 0 : i;
            smoothed[i] = values[left] * side + values[i] * middle + values[right] * side;
        }
        memcpy(values, smoothed, (size_t)count * sizeof *values);
    }
}

static bool finish_circularity(ready_stick *stick) {
    ready_stick_settings *s = &stick->live;
    if (sector_coverage(s->map_filled) < CIRCLE_MIN_COVERAGE) return false;

    float complete[READY_STICK_MAP];
    for (int i = 0; i < READY_STICK_MAP; i++) {
        complete[i] = s->map[i];
        if (s->map_filled[i]) continue;
        int before = filled_distance(s->map_filled, i, -1), after = filled_distance(s->map_filled, i, 1);
        float low = s->map[(i - before + READY_STICK_MAP) % READY_STICK_MAP], high = s->map[(i + after) % READY_STICK_MAP];
        complete[i] = low + (high - low) * ((float)before / (float)(before + after));
    }
    smooth_tables(complete, READY_STICK_MAP, 0.20f, 0.60f, true);
    memcpy(s->map, complete, sizeof s->map);
    s->circularity_calibrated = true;

    ready_stick_copy_center(&stick->committed, s);
    ready_stick_copy_range(&stick->committed, s);
    return true;
}

/* Flick ------------------------------------------------------------------------------- */

typedef struct { float outbound, inbound, target; } flick_means;

static flick_means overall(const float *out_sum, const float *out_count, const float *in_sum, const float *in_count, int count) {
    flick_means m = {0};
    float outs = 0, ins = 0;
    for (int i = 0; i < count; i++) {
        m.outbound += out_sum[i];
        outs += out_count[i];
        m.inbound += in_sum[i];
        ins += in_count[i];
    }
    m.outbound = outs > 0 && m.outbound > 0 ? m.outbound / outs : 0.0f;
    m.inbound = ins > 0 && m.inbound > 0 ? m.inbound / ins : 0.0f;
    m.target = m.outbound > 0.0f && m.inbound > 0.0f ? (m.outbound + m.inbound) * 0.5f : m.outbound + m.inbound;
    return m;
}

typedef struct { float before, after; int count; } flick_mismatch;

static float mismatch(float a, float b) { return fabsf(a - b) / fmaxf(a, b); }

/* Gains that bring both directions to the same mean speed, bin by bin. */
static void solve_gains(const float *out_sum, const float *out_count, const float *in_sum, const float *in_count, int count,
                        float strength, bool circular, float *out_gain, float *in_gain, flick_mismatch *total) {
    flick_means all = overall(out_sum, out_count, in_sum, in_count, count);
    float default_out = all.outbound > 0.0f ? all.target / all.outbound : 1.0f;
    float default_in = all.inbound > 0.0f ? all.target / all.inbound : 1.0f;
    for (int i = 0; i < count; i++) {
        float out = out_count[i] > 0 && out_sum[i] > 0 ? out_sum[i] / out_count[i] : 0.0f;
        float in = in_count[i] > 0 && in_sum[i] > 0 ? in_sum[i] / in_count[i] : 0.0f;
        bool  both = out > 0.0f && in > 0.0f;
        float target = (out + in) * 0.5f;
        /* A bin measured one way only says nothing about the difference: the overall one. */
        out_gain[i] = stick_clamp(both ? target / out : default_out, STICK_GAIN_MIN, STICK_GAIN_MAX);
        in_gain[i] = stick_clamp(both ? target / in : default_in, STICK_GAIN_MIN, STICK_GAIN_MAX);
        if (!both) continue;
        total->before += mismatch(out, in);
        total->after += mismatch(out * out_gain[i], in * in_gain[i]);
        total->count++;
    }
    smooth_tables(out_gain, count, 0.25f, 0.5f, circular);
    smooth_tables(in_gain, count, 0.25f, 0.5f, circular);
    for (int i = 0; i < count; i++) {
        out_gain[i] = stick_clamp(1.0f + (out_gain[i] - 1.0f) * strength, STICK_GAIN_MIN, STICK_GAIN_MAX);
        in_gain[i] = stick_clamp(1.0f + (in_gain[i] - 1.0f) * strength, STICK_GAIN_MIN, STICK_GAIN_MAX);
    }
}

/* Flick time as the mapper's samples: one per 4 ms. */
static int flick_samples(float seconds) { return (int)(seconds / STICK_SPAN + 0.5f); }

static bool finish_flick(ready_stick *stick, ready_flick_result *result) {
    const stick_capture *c = &stick->capture;
    result->outbound_samples = flick_samples(c->outbound_seconds);
    result->inbound_samples = flick_samples(c->inbound_seconds);
    if (result->outbound_samples < FLICK_MIN_SAMPLES || result->inbound_samples < FLICK_MIN_SAMPLES) return false;

    ready_stick_settings *s = &stick->committed;
    flick_mismatch total = {0};
    solve_gains(c->outbound_sum, c->outbound_time, c->inbound_sum, c->inbound_time, READY_STICK_GAIN_BINS,
                s->bidirectional_strength, false, s->outbound, s->inbound, &total);
    solve_gains(c->angular_outbound_sum, c->angular_outbound_time, c->angular_inbound_sum, c->angular_inbound_time,
                READY_STICK_SECTORS, s->bidirectional_angular_strength, true, s->angular_outbound, s->angular_inbound, &total);

    result->mismatch_before = total.count > 0 ? total.before / (float)total.count : 0.0f;
    result->mismatch_after = total.count > 0 ? total.after / (float)total.count : 0.0f;
    result->quality = stick_clamp01(1.0f - result->mismatch_after);
    result->applied = true;
    s->bidirectional = s->bidirectional_calibrated = true;
    s->bidirectional_angular = s->bidirectional_angular_calibrated = true;
    s->bidirectional_quality = result->quality;
    /* The tables replace the two manual corrections. */
    s->return_aggressiveness = s->backlash = 0.0f;
    return true;
}

/* Steps ---------------------------------------------------------------------------------- */

void ready_stick_capture_begin(ready_stick *stick, ready_capture_step step) {
    ready_stick_capture_cancel(stick);
    if (step != READY_CAPTURE_CENTER && step != READY_CAPTURE_CIRCULARITY && step != READY_CAPTURE_FLICK) return;
    stick->committed = stick->live;
    memset(&stick->capture, 0, sizeof stick->capture);
    stick->step = step;
    if (step == READY_CAPTURE_CIRCULARITY) begin_circularity(&stick->live);
    if (step == READY_CAPTURE_FLICK) {
        stick->live.bidirectional_quality = 0.0f;
        memset(&stick->linear, 0, sizeof stick->linear);
    }
}

bool ready_stick_capture_finish(ready_stick *stick, ready_flick_result *flick) {
    ready_flick_result result = {0};
    bool done = false;
    switch (stick->step) {
    case READY_CAPTURE_CENTER:      done = finish_center(stick); break;
    case READY_CAPTURE_CIRCULARITY: done = finish_circularity(stick); break;
    case READY_CAPTURE_FLICK:       done = finish_flick(stick, &result); break;
    case READY_CAPTURE_IDLE:        break;
    }
    if (flick) *flick = result;
    if (!done) return false;
    ready_stick_capture_cancel(stick);
    stick->dirty = true;
    return true;
}

void ready_stick_capture_cancel(ready_stick *stick) {
    if (stick->step == READY_CAPTURE_IDLE) return;
    stick->live = stick->committed;
    stick->step = READY_CAPTURE_IDLE;
}

static float pair_coverage(const float *outbound, const float *inbound, int count) {
    int covered = 0;
    for (int i = 0; i < count; i++) covered += outbound[i] > 0 && inbound[i] > 0;
    return (float)covered / (float)count;
}

void ready_stick_capture_snapshot(const ready_stick *stick, ready_capture_snapshot *snapshot) {
    const stick_capture *c = &stick->capture;
    const ready_stick_settings *s = &stick->live;
    memset(snapshot, 0, sizeof *snapshot);
    snapshot->step = stick->step;
    snapshot->raw_x = snapshot->center_x = stick->raw_x;
    snapshot->raw_y = snapshot->center_y = stick->raw_y;

    int x, y;
    snapshot->center_sessions = c->session_count;
    snapshot->center_stable = stick->step == READY_CAPTURE_CENTER && resting_center(c, &x, &y);
    if (snapshot->center_stable) {
        snapshot->center_x = (float)x;
        snapshot->center_y = (float)y;
    }

    int filled = 0;
    for (int i = 0; i < READY_STICK_MAP; i++) {
        if (!s->map_filled[i]) continue;
        filled++;
        if (s->map[i] > snapshot->max_radius) snapshot->max_radius = s->map[i];
    }
    snapshot->circularity = (float)filled / (float)READY_STICK_MAP;
    snapshot->circularity_sectors = sector_coverage(s->map_filled);
    memcpy(snapshot->map, s->map, sizeof snapshot->map);
    memcpy(snapshot->map_filled, s->map_filled, sizeof snapshot->map_filled);

    snapshot->outbound_samples = flick_samples(c->outbound_seconds);
    snapshot->inbound_samples = flick_samples(c->inbound_seconds);
    snapshot->peak_magnitude = c->peak;
    snapshot->magnitude_coverage = pair_coverage(c->outbound_time, c->inbound_time, READY_STICK_GAIN_BINS);
    snapshot->angular_coverage = pair_coverage(c->angular_outbound_time, c->angular_inbound_time, READY_STICK_SECTORS);
    for (int i = 0; i < READY_STICK_GAIN_BINS; i++) {
        snapshot->outbound_counts[i] = (int)ceilf(c->outbound_time[i] / STICK_SPAN);
        snapshot->inbound_counts[i] = (int)ceilf(c->inbound_time[i] / STICK_SPAN);
    }
    for (int i = 0; i < READY_STICK_SECTORS; i++) {
        snapshot->angular_outbound_counts[i] = (int)ceilf(c->angular_outbound_time[i] / STICK_SPAN);
        snapshot->angular_inbound_counts[i] = (int)ceilf(c->angular_inbound_time[i] / STICK_SPAN);
    }
}
