/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Stick processing. The calibrator and the stages without memory (dead zones, curve,
 * snapping, backlash, radial gain) are those of the DualSenseMapper project, with its
 * constants and float widths (Stick2DCalibrator, StickProcessor, RadialStickScaler,
 * CalibrationConfig): Tests/ReadyInputTests/stick_test.c compares them with it.
 *
 * The stages with memory (bidirectional linearization, return, angular filter,
 * smoothing) keep the mapper's purpose and its constants, read as speeds and time
 * constants of its 250 Hz, but are Ready's own: the mapper counted samples, switched
 * its return correction on and off every other sample and took a stick's tremor for
 * movement, which walked the corrected value away. Here they follow the path between
 * two samples in time, so they give the same result at 125, 250, 1000 or 8000 Hz;
 * a direction changes only past the stick's own tremor; and every correction returns
 * to the measured position when the stick rests.
 */
#include "ready_stick_internal.h"

#include <math.h>
#include <string.h>

/* clang joins sinf and cosf of one angle in a call that differs in the last bit:
 * apart, they give the mapper's numbers exactly. */
#define EXACT_TRIG __attribute__((no_builtin("sinf", "cosf")))

#define TWO_PI (STICK_PI * 2.0f)

/* Settings ---------------------------------------------------------------- */

void ready_stick_settings_default(ready_stick_settings *s) {
    memset(s, 0, sizeof *s);
    s->center_x = s->center_y = 128.0f;
    s->max_x = s->max_y = 255;
    s->mode = READY_DEADZONE_RADIAL;
    s->deadzone = 0.1f;
    s->scaled = true;
    s->smoothing_factor = 0.5f;
    s->curve = READY_CURVE_LINEAR;
    s->sensitivity = s->radial_gain = 1.0f;
    s->natural_outer_curve = true;
    s->angular_filter_strength = 0.35f;
    s->angular_filter_adaptive = true;
    s->bidirectional_strength = 0.90f;
    s->bidirectional_angular_strength = 0.65f;
}

static float limited(float value, float fallback, float low, float high) {
    return isfinite(value) ? stick_clamp(value, low, high) : fallback;
}

static int limited_raw(int value) { return value < 0 ? 0 : value > 255 ? 255 : value; }

/* All finite and at least one value that is not zero: zeros mean "never measured". */
static bool usable(const float *values, int count) {
    bool any = false;
    for (int i = 0; i < count; i++) {
        if (!isfinite(values[i])) return false;
        if (fabsf(values[i]) > 0.0001f) any = true;
    }
    return any;
}

static void normalize_gains(float *outbound, float *inbound, int count, bool *calibrated) {
    size_t size = (size_t)count * sizeof *outbound;
    if (!usable(outbound, count) || !usable(inbound, count)) {
        memset(outbound, 0, size);
        memset(inbound, 0, size);
        *calibrated = false;
        return;
    }
    for (int i = 0; i < count; i++) {
        outbound[i] = stick_clamp(outbound[i], STICK_GAIN_MIN, STICK_GAIN_MAX);
        inbound[i] = stick_clamp(inbound[i], STICK_GAIN_MIN, STICK_GAIN_MAX);
    }
}

void ready_stick_settings_normalize(ready_stick_settings *s) {
    s->center_x = limited(s->center_x, 128.0f, 0.0f, 255.0f);
    s->center_y = limited(s->center_y, 128.0f, 0.0f, 255.0f);
    s->center_bias_x = limited(s->center_bias_x, 0.0f, -0.25f, 0.25f);
    s->center_bias_y = limited(s->center_bias_y, 0.0f, -0.25f, 0.25f);
    s->min_x = limited_raw(s->min_x);
    s->max_x = limited_raw(s->max_x);
    s->min_y = limited_raw(s->min_y);
    s->max_y = limited_raw(s->max_y);
    if (!usable(s->map, READY_STICK_MAP)) {
        memset(s->map, 0, sizeof s->map);
        memset(s->map_filled, 0, sizeof s->map_filled);
        s->map_filled_present = s->circularity_calibrated = false;
    }

    if ((unsigned)s->mode > READY_DEADZONE_SQUARE) s->mode = READY_DEADZONE_NONE;
    if ((unsigned)s->curve > READY_CURVE_WIDE) s->curve = READY_CURVE_LINEAR;
    s->deadzone = limited(s->deadzone, 0.1f, 0.0f, 1.0f);
    s->anti_deadzone = limited(s->anti_deadzone, 0.0f, 0.0f, 1.0f);
    s->smoothing_factor = limited(s->smoothing_factor, 0.5f, 0.0f, 1.0f);
    s->sensitivity = s->sensitivity > 0.0f ? limited(s->sensitivity, 1.0f, 0.25f, 5.0f) : 1.0f;
    if (!isfinite(s->radial_gain) || s->radial_gain <= 0.0f) s->radial_gain = 1.0f;
    s->outer_deadzone = limited(s->outer_deadzone, 0.0f, 0.0f, 0.90f);
    s->angle_snapping = limited(s->angle_snapping, 0.0f, 0.0f, 20.0f);
    s->backlash = limited(s->backlash, 0.0f, 0.0f, 0.20f);
    s->return_aggressiveness = limited(s->return_aggressiveness, 0.0f, -1.0f, 1.0f);
    s->angular_filter_strength = limited(s->angular_filter_strength, 0.35f, 0.0f, 1.0f);
    s->bidirectional_strength = limited(s->bidirectional_strength, 0.90f, 0.0f, 1.0f);
    s->bidirectional_angular_strength = limited(s->bidirectional_angular_strength, 0.65f, 0.0f, 1.0f);
    s->bidirectional_quality = limited(s->bidirectional_quality, 0.0f, 0.0f, 1.0f);
    normalize_gains(s->outbound, s->inbound, READY_STICK_GAIN_BINS, &s->bidirectional_calibrated);
    normalize_gains(s->angular_outbound, s->angular_inbound, READY_STICK_SECTORS, &s->bidirectional_angular_calibrated);
}

static bool map_is_calibrated(const ready_stick_settings *s) {
    if (!usable(s->map, READY_STICK_MAP)) return false;
    if (s->circularity_calibrated) return true;
    /* Old profiles have no coverage: a flat 64 is the map before any measurement. */
    for (int i = 0; i < READY_STICK_MAP; i++) {
        if (s->map_filled_present ? s->map_filled[i] : fabsf(s->map[i] - 64.0f) > 0.01f) return true;
    }
    return false;
}

static void load_gains(float *outbound, float *inbound, int count, float quality, bool *calibrated, bool *enabled) {
    if (!usable(outbound, count) || !usable(inbound, count)) {
        for (int i = 0; i < count; i++) outbound[i] = inbound[i] = 1.0f;
        *calibrated = false;
    } else {
        *calibrated = *calibrated || quality > 0.001f; /* old profiles have no flag */
    }
    *enabled = *enabled && *calibrated;
}

/* Turns a normalized profile into what the mapper has in memory after loading it. */
static void load_calibration(ready_stick_settings *s) {
    s->center_calibrated = s->center_calibrated || s->center_x != 128.0f || s->center_y != 128.0f
        || fabsf(s->center_bias_x) > 0.0001f || fabsf(s->center_bias_y) > 0.0001f;

    bool calibrated = map_is_calibrated(s);
    if (!calibrated) {
        float left = fmaxf(1.0f, s->center_x - (float)s->min_x), right = fmaxf(1.0f, (float)s->max_x - s->center_x);
        float up = fmaxf(1.0f, s->center_y - (float)s->min_y), down = fmaxf(1.0f, (float)s->max_y - s->center_y);
        float radius = stick_clamp((left + right + up + down) * 0.25f, 64.0f, 140.0f);
        for (int i = 0; i < READY_STICK_MAP; i++) s->map[i] = radius;
        memset(s->map_filled, 0, sizeof s->map_filled);
    } else if (!s->map_filled_present) {
        for (int i = 0; i < READY_STICK_MAP; i++) s->map_filled[i] = true;
    }
    s->map_filled_present = true;
    s->circularity_calibrated = calibrated;

    load_gains(s->outbound, s->inbound, READY_STICK_GAIN_BINS, s->bidirectional_quality,
               &s->bidirectional_calibrated, &s->bidirectional);
    load_gains(s->angular_outbound, s->angular_inbound, READY_STICK_SECTORS, s->bidirectional_quality,
               &s->bidirectional_angular_calibrated, &s->bidirectional_angular);
    if (!s->bidirectional_calibrated && !s->bidirectional_angular_calibrated) s->bidirectional_quality = 0.0f;
}

void ready_stick_copy_center(ready_stick_settings *to, const ready_stick_settings *from) {
    to->center_calibrated = from->center_calibrated;
    to->center_x = from->center_x;
    to->center_y = from->center_y;
    to->center_bias_x = from->center_bias_x;
    to->center_bias_y = from->center_bias_y;
}

void ready_stick_copy_range(ready_stick_settings *to, const ready_stick_settings *from) {
    to->circularity_calibrated = from->circularity_calibrated;
    to->min_x = from->min_x;
    to->max_x = from->max_x;
    to->min_y = from->min_y;
    to->max_y = from->max_y;
    memcpy(to->map, from->map, sizeof to->map);
    memcpy(to->map_filled, from->map_filled, sizeof to->map_filled);
    to->map_filled_present = from->map_filled_present;
}

void ready_stick_copy_gains(ready_stick_settings *to, const ready_stick_settings *from) {
    to->bidirectional = from->bidirectional;
    to->bidirectional_calibrated = from->bidirectional_calibrated;
    to->bidirectional_angular = from->bidirectional_angular;
    to->bidirectional_angular_calibrated = from->bidirectional_angular_calibrated;
    to->bidirectional_quality = from->bidirectional_quality;
    memcpy(to->outbound, from->outbound, sizeof to->outbound);
    memcpy(to->inbound, from->inbound, sizeof to->inbound);
    memcpy(to->angular_outbound, from->angular_outbound, sizeof to->angular_outbound);
    memcpy(to->angular_inbound, from->angular_inbound, sizeof to->angular_inbound);
}

static bool same_calibration(const ready_stick_settings *a, const ready_stick_settings *b) {
    return a->map_filled_present == b->map_filled_present && a->center_calibrated == b->center_calibrated && a->circularity_calibrated == b->circularity_calibrated
        && a->center_x == b->center_x && a->center_y == b->center_y
        && a->center_bias_x == b->center_bias_x && a->center_bias_y == b->center_bias_y
        && a->min_x == b->min_x && a->max_x == b->max_x && a->min_y == b->min_y && a->max_y == b->max_y
        && a->bidirectional_calibrated == b->bidirectional_calibrated
        && a->bidirectional_angular_calibrated == b->bidirectional_angular_calibrated
        && a->bidirectional_quality == b->bidirectional_quality
        && !memcmp(a->map, b->map, sizeof a->map) && !memcmp(a->map_filled, b->map_filled, sizeof a->map_filled)
        && !memcmp(a->outbound, b->outbound, sizeof a->outbound) && !memcmp(a->inbound, b->inbound, sizeof a->inbound)
        && !memcmp(a->angular_outbound, b->angular_outbound, sizeof a->angular_outbound)
        && !memcmp(a->angular_inbound, b->angular_inbound, sizeof a->angular_inbound);
}

size_t ready_stick_size(void) { return sizeof(ready_stick); }

void ready_stick_init(ready_stick *stick) {
    memset(stick, 0, sizeof *stick);
    ready_stick_settings_default(&stick->live);
    load_calibration(&stick->live);
    stick->raw_x = stick->raw_y = 128.0f;
    stick->interval = STICK_SPAN;
}

void ready_stick_set_interval(ready_stick *stick, float microseconds) {
    float seconds = microseconds * 1e-6f;
    if (!(seconds > 0.0001f)) seconds = 0.0001f;   /* and not-a-number */
    if (seconds > 0.25f) seconds = 0.25f;
    stick->interval = seconds;
}

/* Forgets the path so far: the next sample starts the stages with memory afresh. */
static void forget(ready_stick *stick) {
    stick->primed = stick->smooth_valid = false;
    memset(&stick->jitter, 0, sizeof stick->jitter);
    memset(&stick->linear, 0, sizeof stick->linear);
    memset(&stick->returning, 0, sizeof stick->returning);
    memset(&stick->angular, 0, sizeof stick->angular);
}

void ready_stick_apply(ready_stick *stick, const ready_stick_settings *settings) {
    ready_stick_settings next = *settings;
    ready_stick_settings_normalize(&next);
    /* What was exported comes back with other options: an edit, not a new profile. */
    const ready_stick_settings *current = stick->step == READY_CAPTURE_IDLE ? &stick->live : &stick->committed;
    if (same_calibration(current, &next)) {
        next.bidirectional = next.bidirectional && next.bidirectional_calibrated;
        next.bidirectional_angular = next.bidirectional_angular && next.bidirectional_angular_calibrated;
    } else {
        load_calibration(&next);
        memset(&stick->linear, 0, sizeof stick->linear);
    }
    if (stick->step != READY_CAPTURE_IDLE) {
        /* The capture keeps measuring with the calibration it started from. */
        stick->committed = next;
        ready_stick_copy_center(&next, &stick->live);
        ready_stick_copy_range(&next, &stick->live);
        ready_stick_copy_gains(&next, &stick->live);
    }
    stick->live = next;
}

void ready_stick_export(const ready_stick *stick, ready_stick_settings *settings) {
    *settings = stick->step == READY_CAPTURE_IDLE ? stick->live : stick->committed;
}

bool ready_stick_take_dirty(ready_stick *stick) {
    bool dirty = stick->dirty;
    stick->dirty = false;
    return dirty;
}

/* Calibration: raw position to the unit circle ------------------------------ */

EXACT_TRIG static void calibrate(const ready_stick_settings *s, float raw_x, float raw_y, float *x, float *y) {
    float dx = raw_x - s->center_x, dy = raw_y - s->center_y;
    *x = *y = 0.0f;
    if (fabsf(dx) < 0.001f && fabsf(dy) < 0.001f) return;

    float distance = sqrtf(dx * dx + dy * dy);
    float angle = atan2f(dy, dx) * 180.0f / STICK_PI;
    if (angle < 0.0f) angle += 360.0f;

    int   index = (int)angle;
    float part = angle - (float)index;
    /* A tiny negative angle rounds to exactly 360; the original would leave the map. */
    if (index >= READY_STICK_MAP) index = 0;
    float first = s->map[index], second = s->map[index == READY_STICK_MAP - 1 ? 0 : index + 1];
    float edge = first + (second - first) * part;
    if (edge < 1.0f) edge = 1.0f;

    float magnitude = distance / edge;
    if (magnitude > 1.0f) magnitude = 1.0f;
    float radians = angle * STICK_PI / 180.0f;
    *x = magnitude * cosf(radians);
    *y = magnitude * sinf(radians);
}

/* Statistics use whole raw units; the mapper rounded finer pads the same way. */
static int whole_raw(float value) {
    return value <= 0.0f ? 0 : value >= 255.0f ? 255 : (int)(value + 0.5f);
}

static bool expand_range(ready_stick_settings *s, int x, int y) {
    if (x >= s->min_x && x <= s->max_x && y >= s->min_y && y <= s->max_y) return false;
    if (x < s->min_x) s->min_x = x;
    if (x > s->max_x) s->max_x = x;
    if (y < s->min_y) s->min_y = y;
    if (y > s->max_y) s->max_y = y;
    return true;
}

static void auto_expand(ready_stick *stick, int x, int y) {
    if (expand_range(&stick->live, x, y)) stick->dirty = true;
    if (stick->step != READY_CAPTURE_IDLE) expand_range(&stick->committed, x, y);
}

/* 1. Dead zones and outer saturation ----------------------------------------- */

static float dead_zone_magnitude(const ready_stick_settings *s, float magnitude, float deadzone) {
    float threshold = 1.0f - s->outer_deadzone;
    if (threshold < deadzone) threshold = deadzone;
    threshold = stick_clamp(threshold, 0.0001f, 1.0f);
    if (magnitude >= threshold) return 1.0f;

    if (s->scaled && deadzone > 0.0001f) {
        float range = 1.0f - deadzone;
        if (range <= 0.0001f) return 1.0f;
        magnitude = (magnitude - deadzone) / range;
        threshold = (threshold - deadzone) / range;
    }

    magnitude = stick_clamp01(magnitude);
    threshold = stick_clamp(threshold, 0.0001f, 1.0f);
    if (magnitude <= 0.0001f) return 0.0f;
    if (threshold >= 0.9999f) return magnitude;
    if (magnitude >= threshold) return 1.0f;
    float ratio = stick_clamp01(magnitude / threshold);
    if (!s->natural_outer_curve) return ratio;
    float square = ratio * ratio, edge = square * square;
    return stick_clamp01(magnitude + (1.0f - threshold) * edge);
}

static float axial_dead_zone(const ready_stick_settings *s, float value) {
    float size = fabsf(value);
    if (size <= s->deadzone) return 0.0f;
    float result = dead_zone_magnitude(s, size, s->deadzone);
    if (s->anti_deadzone > 0.0f) {
        if (result <= 0.0001f) return 0.0f;
        result = stick_clamp01(s->anti_deadzone + result * (1.0f - s->anti_deadzone));
    }
    return value < 0.0f ? -result : result;
}

static void radial_dead_zone(const ready_stick_settings *s, float deadzone, float *x, float *y) {
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (!isfinite(magnitude) || magnitude <= 0.0001f || magnitude <= deadzone) {
        *x = *y = 0.0f;
        return;
    }
    float scale = stick_clamp01(dead_zone_magnitude(s, magnitude, deadzone)) / magnitude;
    *x *= scale;
    *y *= scale;
    if (s->anti_deadzone <= 0.0f) return;

    magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude <= 0.0001f) {
        *x = *y = 0.0f;
        return;
    }
    scale = stick_clamp01(s->anti_deadzone + magnitude * (1.0f - s->anti_deadzone)) / magnitude;
    *x *= scale;
    *y *= scale;
}

static void apply_dead_zone(const ready_stick_settings *s, float *x, float *y) {
    switch (s->mode) {
    case READY_DEADZONE_AXIAL:
    case READY_DEADZONE_SQUARE:
        *x = axial_dead_zone(s, *x);
        *y = axial_dead_zone(s, *y);
        break;
    case READY_DEADZONE_RADIAL:
        radial_dead_zone(s, s->deadzone, x, y);
        break;
    default:
        radial_dead_zone(s, 0.0f, x, y);
        break;
    }
}

/* 2. Response curve and sensitivity ------------------------------------------- */

static void apply_curve(const ready_stick_settings *s, float *x, float *y) {
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude < 0.001f) {
        *x = *y = 0.0f;
        return;
    }
    float direction_x = *x / magnitude, direction_y = *y / magnitude;
    if (s->curve == READY_CURVE_SQUARED) magnitude = magnitude * magnitude;
    else if (s->curve == READY_CURVE_AGGRESSIVE) magnitude = sqrtf(magnitude);

    magnitude = stick_clamp01(magnitude);
    if (fabsf(s->sensitivity - 1.0f) > 0.0001f) {
        float denominator = 1.0f + (s->sensitivity - 1.0f) * magnitude;
        if (denominator > 0.0001f) magnitude = stick_clamp01(s->sensitivity * magnitude / denominator);
    }
    *x = direction_x * magnitude;
    *y = direction_y * magnitude;
}

/* 3. Snap to the four main directions ------------------------------------------ */

EXACT_TRIG static void apply_snapping(const ready_stick_settings *s, float *x, float *y) {
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude < 0.001f) {
        *x = *y = 0.0f;
        return;
    }
    if (s->angle_snapping <= 0.0f) return;
    float degrees = atan2f(*y, *x) * 180.0f / STICK_PI;
    if (degrees < 0.0f) degrees += 360.0f;
    for (int i = 0; i <= 4; i++) {
        float cardinal = 90.0f * (float)i;
        if (fabsf(degrees - cardinal) >= s->angle_snapping) continue;
        float radians = cardinal * STICK_PI / 180.0f;
        *x = magnitude * cosf(radians);
        *y = magnitude * sinf(radians);
        return;
    }
}

/* Signals in time ------------------------------------------------------------------ */

static void lag_clear(stick_lag *lag) { lag->next = lag->count = 0; }

static void lag_push(stick_lag *lag, double time, float value) {
    lag->time[lag->next] = time;
    lag->value[lag->next] = value;
    lag->next = (lag->next + 1) % STICK_LAG;
    if (lag->count < STICK_LAG) lag->count++;
}

/* Change of the signal per second over the last STICK_SPAN, `value` being the newest:
 * the mean speed, which carries the same noise at any report rate. 0 without history. */
static float lag_speed(const stick_lag *lag, double now, float value) {
    if (!lag->count) return 0.0f;
    const double wanted = now - (double)STICK_SPAN;
    int newer = -1, index = (lag->next + STICK_LAG - 1) % STICK_LAG;
    for (int seen = 0; seen < lag->count; seen++) {
        if (lag->time[index] <= wanted) {
            float before = lag->value[index];
            if (newer >= 0 && lag->time[newer] > lag->time[index])
                before += (lag->value[newer] - before) * (float)((wanted - lag->time[index]) / (lag->time[newer] - lag->time[index]));
            return (value - before) / STICK_SPAN;
        }
        newer = index;
        index = (index + STICK_LAG - 1) % STICK_LAG;
    }
    /* Younger than the span: over the time there is. */
    double elapsed = now - lag->time[newer];
    return elapsed > 0.0002 ? (value - lag->value[newer]) / (float)elapsed : 0.0f;
}

static float smoothstep(float low, float high, float value) {
    float t = stick_clamp01((value - low) / (high - low));
    return t * t * (3.0f - 2.0f * t);
}

/* y' = r (x - y) while x goes from x0 to x1: exact for the ramp. `fraction` is
 * 1 - e^(-r h), the part of a step a resting x would have been approached by. */
static float follow(float y, float x0, float x1, float fraction) {
    if (fraction >= 1.0f) return x1;
    if (fraction <= 0.0f) return y;
    float rh = -logf(1.0f - fraction);
    float part = rh < 1e-4f ? 1.0f - rh * 0.5f : fraction / rh;
    return x1 - (x1 - x0) * part + (y - x0) * (1.0f - fraction);
}

/* Tremor ------------------------------------------------------------------------------ */

#define JITTER_WINDOW   0.040f   /* seconds looked at, */
#define JITTER_SAMPLES  12       /* or this many reports of a slow pad, */
#define JITTER_LONGEST  0.200f   /* but never longer */
#define JITTER_LARGEST  0.05f    /* a wider swing is the thumb */
#define JITTER_RELEASE  2.0f     /* seconds the band takes to fall to 1/e */
#define REVERSAL_LEAST  0.006f   /* a turn is at least this far back */

/* Once per sample, with the magnitude the stages with memory receive. A window in which the
 * magnitude changed direction several times and came back near to where it started is
 * tremor: quantization flicker, sensor noise, a hand shaking. */
static void jitter_sample(stick_jitter *j, float magnitude, float seconds) {
    if (!j->open) {
        j->open = true;
        j->low = j->high = j->first = j->previous = magnitude;
        j->time = 0.0f;
        j->turns = j->sign = j->samples = 0;
    }
    float step = magnitude - j->previous;
    int sign = step > 0.0f ? 1 : step < 0.0f ? -1 : 0;
    if (sign && j->sign && sign != j->sign) j->turns++;
    if (sign) j->sign = sign;
    if (magnitude < j->low) j->low = magnitude;
    if (magnitude > j->high) j->high = magnitude;
    j->previous = j->last = magnitude;
    j->time += seconds;
    j->samples++;
    if (j->time < JITTER_LONGEST && (j->time < JITTER_WINDOW || j->samples < JITTER_SAMPLES)) return;

    float range = j->high - j->low, net = fabsf(j->last - j->first);
    j->band *= expf(-j->time / JITTER_RELEASE);
    if (j->band < 1e-5f) j->band = 0.0f;
    if (j->turns >= 3 && range <= JITTER_LARGEST && net < 0.5f * range && range * 1.5f > j->band) j->band = range * 1.5f;
    j->open = false;
}

/* 4. Bidirectional linearization ------------------------------------------------------ */

#define MOVING_FROM   0.30f     /* magnitudes per second: below it the stick rests */
#define MOVING_FULLY  0.45f     /* the mapper's 0.0015 a sample is 0.375 */
#define REST_GLIDE    0.30f     /* of the way back to the measured value in STICK_SPAN */

static float wrap_delta(float angle) {
    while (angle > STICK_PI) angle -= TWO_PI;
    while (angle < -STICK_PI) angle += TWO_PI;
    return angle;
}

static float wrap_angle(float angle) {
    while (angle < 0.0f) angle += TWO_PI;
    while (angle >= TWO_PI) angle -= TWO_PI;
    return angle;
}

static int angular_sector(float angle) {
    int sector = (int)floorf(wrap_angle(angle) / TWO_PI * (float)READY_STICK_SECTORS);
    return sector < 0 ? 0 : sector >= READY_STICK_SECTORS ? READY_STICK_SECTORS - 1 : sector;
}

/* The stick's speed above its tremor, magnitudes per second. */
static float real_speed(const ready_stick *stick, float speed) {
    float real = fabsf(speed) - stick->jitter.band / STICK_SPAN;
    return real > 0.0f ? real : 0.0f;
}

/* Out and back do not move a stick at the same speed. While the stick moves, the
 * corrected magnitude advances by the measured step times the gain of the direction
 * (the flick tables); when it rests, it glides back to the measured one. A stroke turns
 * only when the stick comes back by more than its tremor, and the steps of a tremor,
 * forth and back with one gain, cancel: nothing walks away. */
static void apply_linearization(ready_stick *stick, double now, float seconds, float *x, float *y) {
    const ready_stick_settings *s = &stick->live;
    stick_linear *l = &stick->linear;
    if (!s->bidirectional && !s->bidirectional_angular && stick->step != READY_CAPTURE_FLICK) {
        if (l->lag.count) memset(l, 0, sizeof *l);
        return;
    }
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude < 0.0005f) {
        memset(l, 0, sizeof *l);
        lag_push(&l->lag, now, 0.0f);
        if (stick->step == READY_CAPTURE_FLICK) ready_stick_capture_turn(stick, now);
        *x = *y = 0.0f;
        return;
    }
    if (!l->lag.count) {             /* the first sample: nothing to compare with */
        l->last = l->extreme = magnitude;
        l->offset = 0.0f;
        l->direction = 0;
        l->angle_valid = false;
    }
    float angle = atan2f(*y, *x);
    float speed = lag_speed(&l->lag, now, magnitude);
    lag_push(&l->lag, now, magnitude);

    float moving = smoothstep(MOVING_FROM, MOVING_FULLY, real_speed(stick, speed));
    float reversal = fmaxf(REVERSAL_LEAST, stick->jitter.band);
    const int direction_before = l->direction;
    if (l->direction == 0) {
        if (moving > 0.0f) { l->direction = speed > 0.0f ? 1 : -1; l->extreme = magnitude; }
    } else if (l->direction > 0) {
        if (magnitude > l->extreme) l->extreme = magnitude;
        else if (magnitude < l->extreme - reversal) { l->direction = -1; l->extreme = magnitude; }
    } else {
        if (magnitude < l->extreme) l->extreme = magnitude;
        else if (magnitude > l->extreme + reversal) { l->direction = 1; l->extreme = magnitude; }
    }

    float delta = magnitude - l->last;
    int   bin = (int)rintf(stick_clamp01((magnitude + l->last) * 0.5f) * (float)(READY_STICK_GAIN_BINS - 1));
    /* Half way between the two points; without a previous one there is no sector. */
    int   sector = -1;
    if (l->angle_valid && (s->bidirectional_angular || stick->step == READY_CAPTURE_FLICK))
        sector = angular_sector(l->angle + wrap_delta(angle - l->angle) * 0.5f);

    if (stick->step == READY_CAPTURE_FLICK && l->direction != 0) {
        if (l->direction != direction_before) ready_stick_capture_turn(stick, now);
        /* The mapper's slowest flick, 0.002 a sample, is 0.5 a second. */
        ready_stick_capture_motion(stick, now, magnitude, delta * (float)l->direction, real_speed(stick, speed) >= 0.5f ? seconds : 0.0f,
                                   l->direction, bin, sector);
    }

    if ((s->bidirectional || s->bidirectional_angular) && l->direction != 0) {
        float gain = 1.0f;
        if (s->bidirectional) gain = l->direction > 0 ? s->outbound[bin] : s->inbound[bin];
        if (s->bidirectional_angular && sector >= 0)
            gain *= l->direction > 0 ? s->angular_outbound[sector] : s->angular_inbound[sector];
        l->offset += moving * (stick_clamp(gain, STICK_GAIN_MIN, STICK_GAIN_MAX) - 1.0f) * delta;
        /* At rest the corrected value glides back to the measured one. */
        l->offset *= 1.0f - stick_fraction(REST_GLIDE, seconds) * (1.0f - moving);
        if (fabsf(l->offset) < 1e-6f) l->offset = 0.0f;
    } else {
        l->offset = 0.0f;
    }
    float corrected = stick_clamp01(magnitude + l->offset);
    l->offset = corrected - magnitude;

    l->last = magnitude;
    l->angle = angle;
    l->angle_valid = true;

    float scale = corrected < 0.0005f ? 0.0f : corrected / magnitude;
    *x *= scale;
    *y *= scale;
}

/* 5. Backlash and return ---------------------------------------------------------- */

#define RETURN_FROM   1.00f     /* magnitudes per second towards the centre: the mapper's */
#define RETURN_FULLY  1.50f     /* 0.005 a sample is 1.25 */
#define RETURN_BLEND  0.006f    /* seconds the correction takes to come and go */

/* A stick let go comes back slower (or faster) than wanted: while it returns, the
 * magnitude is raised to a power. The correction comes and goes over a few milliseconds
 * and is decided by the stick's speed, so the output never jumps. */
static void apply_hysteresis(ready_stick *stick, double now, float seconds, float *x, float *y) {
    const ready_stick_settings *s = &stick->live;
    stick_return *r = &stick->returning;
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude < 0.001f) {
        lag_clear(&r->lag);
        lag_push(&r->lag, now, 0.0f);
        r->weight = 0.0f;
        *x = *y = 0.0f;
        return;
    }
    if (s->backlash > 0.0f && magnitude < 1.0f) {
        float boosted = magnitude + s->backlash;
        if (boosted > 1.0f) boosted = 1.0f;
        float scale = boosted / magnitude;
        *x *= scale;
        *y *= scale;
        magnitude = boosted;
    }
    float aggressiveness = s->return_aggressiveness;
    if (aggressiveness == 0.0f) {
        r->weight = 0.0f;
        lag_clear(&r->lag);
        return;
    }
    float speed = lag_speed(&r->lag, now, magnitude);
    lag_push(&r->lag, now, magnitude);
    float returning = speed < 0.0f ? smoothstep(RETURN_FROM, RETURN_FULLY, real_speed(stick, speed)) : 0.0f;
    r->weight += (returning - r->weight) * (1.0f - expf(-seconds / RETURN_BLEND));
    if (r->weight < 1e-5f) { r->weight = 0.0f; return; }

    float power = aggressiveness > 0.0f ? 1.0f + aggressiveness * 2.0f : 1.0f + aggressiveness * 0.5f;
    float returned = powf(magnitude, 1.0f + (power - 1.0f) * r->weight);
    float scale = returned / magnitude;
    *x *= scale;
    *y *= scale;
}

/* 6. Angular filter ------------------------------------------------------------------ */

/* The direction follows the stick with a delay that shrinks when the stick turns far or
 * moves in or out fast. The mapper's fractions per sample are fractions per STICK_SPAN. */
static void apply_angular_filter(ready_stick *stick, double now, float seconds, float *x, float *y) {
    const ready_stick_settings *s = &stick->live;
    stick_angular *a = &stick->angular;
    if (!s->angular_filter) {
        a->valid = false;
        return;
    }
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude < 0.0015f) {
        a->valid = false;
        *x = *y = 0.0f;
        return;
    }
    float angle = atan2f(*y, *x);
    if (!a->valid) {
        a->valid = true;
        a->angle = angle;
        lag_clear(&a->lag);
        lag_push(&a->lag, now, magnitude);
        return;
    }
    float speed = lag_speed(&a->lag, now, magnitude);
    lag_push(&a->lag, now, magnitude);
    float delta = wrap_delta(angle - a->angle);
    float boost = 0.0f;
    if (s->angular_filter_adaptive) {
        float turn = stick_clamp01(fabsf(delta) / 0.35f);
        float radial = stick_clamp01(real_speed(stick, speed) * STICK_SPAN * 8.0f);
        boost = fmaxf(turn, radial);
    }
    const float slowest = stick_lerp(0.92f, 0.14f, s->angular_filter_strength);
    float alpha = stick_lerp(slowest, 1.0f, boost);
    if (s->angular_filter_adaptive) {
        /* The turn that is left shrinks during the step: the fraction of its middle. */
        float left = fabsf(delta) * (1.0f - stick_fraction(alpha, seconds));
        float after = stick_lerp(slowest, 1.0f, fmaxf(stick_clamp01(left / 0.35f), boost < 1.0f ? stick_clamp01(real_speed(stick, speed) * STICK_SPAN * 8.0f) : 1.0f));
        alpha = (alpha + after) * 0.5f;
    }
    float filtered = wrap_angle(a->angle + delta * stick_fraction(alpha, seconds));
    a->angle = filtered;
    *x = magnitude * cosf(filtered);
    *y = magnitude * sinf(filtered);
}

/* 7. Smoothing -------------------------------------------------------------------------- */

/* Follows the value faster the further it is from it; the mapper's fraction per sample is a
 * fraction per STICK_SPAN, followed exactly while the value moves from `from` to `to`. */
static float smooth(float last, float from, float to, float strength, float seconds) {
    const float slowest = stick_lerp(0.35f, 0.06f, strength), reach = stick_lerp(12.0f, 5.0f, strength);
    const float highest = stick_lerp(1.00f, 0.92f, strength);
    float alpha = fminf(slowest + fabsf(to - last) * reach, highest);
    /* The distance shrinks during the step: the fraction of its middle, so that the length
     * of the steps does not show. */
    float first = follow(last, from, to, stick_fraction(alpha, seconds));
    alpha = (alpha + fminf(slowest + fabsf(to - first) * reach, highest)) * 0.5f;
    float next = follow(last, from, to, stick_fraction(alpha, seconds));
    return fabsf(to - next) < 1e-6f ? to : next;
}

/* 8. Radial gain: in double, the radius saturates and never one axis alone ----------------- */

static void apply_radial_gain(float gain, float *x, float *y) {
    double square = (double)*x * *x + (double)*y * *y;
    if (!(square > 0.0)) {
        *x = *y = 0.0f;
        return;
    }
    double limit = 1.0 / gain;
    if (square <= limit * limit) {
        *x *= gain;
        *y *= gain;
        return;
    }
    double radius = sqrt(square);
    *x = (float)(*x / radius);
    *y = (float)(*y / radius);
}

static bool has_memory(const ready_stick *stick) {
    const ready_stick_settings *s = &stick->live;
    return s->bidirectional || s->bidirectional_angular || s->return_aggressiveness != 0.0f || s->angular_filter ||
           s->smoothing || stick->step == READY_CAPTURE_FLICK;
}

/* One step of the stages with memory: the point reached (*x, *y) `seconds` after the
 * previous step, at `now`. */
static void advance(ready_stick *stick, double now, float seconds, float *x, float *y) {
    const ready_stick_settings *s = &stick->live;
    apply_linearization(stick, now, seconds, x, y);
    apply_hysteresis(stick, now, seconds, x, y);
    apply_angular_filter(stick, now, seconds, x, y);
    if (!s->smoothing) {
        stick->smooth_valid = false;
        return;
    }
    if (!stick->smooth_valid) {      /* starts where the stick is: no way to catch up */
        stick->smooth_valid = true;
        stick->smooth_x = stick->smooth_from_x = *x;
        stick->smooth_y = stick->smooth_from_y = *y;
    }
    const float to_x = *x, to_y = *y;
    *x = smooth(stick->smooth_x, stick->smooth_from_x, to_x, s->smoothing_factor, seconds);
    *y = smooth(stick->smooth_y, stick->smooth_from_y, to_y, s->smoothing_factor, seconds);
    stick->smooth_from_x = to_x;
    stick->smooth_from_y = to_y;
    float magnitude = sqrtf(*x * *x + *y * *y);
    if (magnitude > 1.0f) { *x /= magnitude; *y /= magnitude; }
    stick->smooth_x = *x;
    stick->smooth_y = *y;
}

void ready_stick_process_normalized(ready_stick *stick, float x, float y, float *out_x, float *out_y) {
    const ready_stick_settings *s = &stick->live;
    if (!isfinite(x) || !isfinite(y)) x = y = 0.0f;

    apply_dead_zone(s, &x, &y);
    apply_curve(s, &x, &y);
    apply_snapping(s, &x, &y);

    if (!has_memory(stick)) {
        /* Nothing to remember: each sample alone, at no cost in time. */
        if (stick->primed) forget(stick);
        float magnitude = sqrtf(x * x + y * y);
        if (magnitude < 0.001f) {
            x = y = 0.0f;
        } else if (s->backlash > 0.0f && magnitude < 1.0f) {
            float boosted = magnitude + s->backlash;
            if (boosted > 1.0f) boosted = 1.0f;
            float scale = boosted / magnitude;
            x *= scale;
            y *= scale;
        }
    } else {
        float seconds = stick->interval;
        if (!stick->primed) {
            stick->primed = true;
            stick->before_x = x;
            stick->before_y = y;
        }
        jitter_sample(&stick->jitter, sqrtf(x * x + y * y), seconds);
        const float from_x = stick->before_x, from_y = stick->before_y;
        /* A pad that reports only changes was still until shortly before this report. */
        float ramp = seconds > 0.012f ? STICK_SPAN : seconds, still = seconds - ramp;
        float rx = from_x, ry = from_y;
        for (int left = 32; still > 0.0f; left--) {
            float step = left > 1 && still > 0.001f ? 0.001f : still;
            still -= step;
            stick->clock += (double)step;
            rx = from_x;
            ry = from_y;
            advance(stick, stick->clock, step, &rx, &ry);
        }
        /* The path to the new point, in steps short enough to be the same at any rate. */
        int steps = (int)ceilf(ramp / STICK_SUBSTEP - 0.001f);
        if (steps < 1) steps = 1;
        const float step = ramp / (float)steps;
        for (int i = 1; i <= steps; i++) {
            float part = (float)i / (float)steps;
            rx = i == steps ? x : from_x + (x - from_x) * part;
            ry = i == steps ? y : from_y + (y - from_y) * part;
            stick->clock += (double)step;
            advance(stick, stick->clock, step, &rx, &ry);
        }
        stick->before_x = x;
        stick->before_y = y;
        x = rx;
        y = ry;
    }

    float magnitude = sqrtf(x * x + y * y);
    if (!isfinite(magnitude) || magnitude <= 0.0001f) {
        x = y = 0.0f;
    } else if (magnitude > 1.0f) {
        float scale = 1.0f / magnitude;
        x *= scale;
        y *= scale;
    }
    apply_radial_gain(s->radial_gain, &x, &y);
    *out_x = x;
    *out_y = y;
}

void ready_stick_process(ready_stick *stick, float raw_x, float raw_y, float *x, float *y) {
    float normal_x = 0.0f, normal_y = 0.0f;
    if (isfinite(raw_x) && isfinite(raw_y)) {
        stick->raw_x = raw_x;
        stick->raw_y = raw_y;
        if (stick->step == READY_CAPTURE_CENTER || stick->step == READY_CAPTURE_CIRCULARITY)
            ready_stick_capture_raw(stick, whole_raw(raw_x), whole_raw(raw_y));
        if (stick->step != READY_CAPTURE_CIRCULARITY && stick->live.auto_calibrate)
            auto_expand(stick, whole_raw(raw_x), whole_raw(raw_y));
        calibrate(&stick->live, raw_x, raw_y, &normal_x, &normal_y);
    }
    ready_stick_process_normalized(stick, normal_x, -normal_y, x, y);
}
