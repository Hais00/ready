// SPDX-License-Identifier: GPL-3.0-only
/* Nintendo Switch Pro Controller and the licensed pads that speak its protocol.
 * Layouts: Linux hid-nintendo, SDL's Switch driver and the public protocol notes
 * of dekuNukem/Nintendo_Switch_Reverse_Engineering. The HID descriptor of the pad
 * does not describe report 0x30, so it is not used. */
#include "ready_reports_private.h"

bool ready_is_switch_pro(uint16_t vendor, uint16_t product) {
    return (vendor == 0x057e && product == 0x2009) || (vendor == 0x0f0d && product == 0x00f6) ||
           (vendor == 0x0e6f && product == 0x018c);
}

/* Centre and travel of a pad that could not tell its own. */
static const ready_stick_range usual = { 2000, 1500, 1500 };

void ready_switch_default(ready_decoder *d) {
    for (int i = 0; i < 4; i++) d->range[i] = usual;
    /* 16384 units for 4 g, and 13371 units for 936 degrees per second. */
    for (int i = 0; i < 3; i++) {
        d->motion.accel_bias[i] = 0;
        d->motion.accel_scale[i] = 2.0f;
        d->motion.gyro_bias[i] = 0;
        d->motion.gyro_scale[i] = 936.0f * 16 / 13371;
    }
    d->host_clock = true;
}

static void pair(const uint8_t *p, int out[2]) {
    out[0] = p[0] | (p[1] & 15) << 8;
    out[1] = p[1] >> 4 | p[2] << 4;
}

bool ready_switch_stick_calibration(ready_decoder *d, int stick, const uint8_t data[9]) {
    /* Left: travel over, centre, travel under. Right: centre, under, over. */
    int above[2], centre[2], below[2];
    pair(data + (stick ? 6 : 0), above);
    pair(data + (stick ? 0 : 3), centre);
    pair(data + (stick ? 3 : 6), below);
    bool valid = true;
    for (int i = 0; i < 2; i++) {
        /* An erased memory reads all ones. A real stick rests near the middle of
         * 4096 and travels 1000 to 1700 units; the limits are wide around that. */
        if (centre[i] < 1024 || centre[i] > 3072 || above[i] < 400 || below[i] < 400 ||
            centre[i] + above[i] > 4400 || centre[i] - below[i] < -300) valid = false;
    }
    for (int i = 0; i < 2; i++)
        d->range[2 * stick + i] = valid ? (ready_stick_range){ (uint16_t)centre[i], (uint16_t)below[i], (uint16_t)above[i] } : usual;
    return valid;
}

bool ready_switch_motion_calibration(ready_decoder *d, const uint8_t data[24]) {
    ready_motion_calibration m = d->motion;
    for (int i = 0; i < 3; i++) {
        int accel_zero = ready_les16(data + 2 * i), accel_full = ready_les16(data + 6 + 2 * i);
        int gyro_zero = ready_les16(data + 12 + 2 * i), gyro_full = ready_les16(data + 18 + 2 * i);
        if (abs(accel_zero) > 4096 || accel_full - accel_zero < 8192 || abs(gyro_zero) > 4096 || gyro_full - gyro_zero < 6000) return false;
        m.accel_scale[i] = 2.0f * (float)accel_full / (float)(accel_full - accel_zero);
        m.gyro_bias[i] = (float)gyro_zero;
        m.gyro_scale[i] = 936.0f * 16 / (float)(gyro_full - gyro_zero);
    }
    d->motion = m;
    return true;
}

static float stick(const ready_stick_range *range, int value) {
    float offset = (float)(value - range->centre);
    offset /= offset >= 0 ? range->above : range->below;
    return offset > 1 ? 1 : offset < -1 ? -1 : offset;
}

static int16_t rounded(float value) {
    return value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : (int16_t)lrintf(value);
}

/* First bytes of reports 0x21, 0x30 and 0x31. */
static void full(ready_decoder *d, const uint8_t *r, size_t size) {
    static const uint32_t right[8] = { READY_BUTTON_WEST, READY_BUTTON_NORTH, READY_BUTTON_SOUTH, READY_BUTTON_EAST, 0, 0, READY_BUTTON_R1, 0 };
    static const uint32_t shared[8] = { READY_BUTTON_BACK, READY_BUTTON_START, READY_BUTTON_R3, READY_BUTTON_L3, READY_BUTTON_GUIDE, READY_BUTTON_SHARE, 0, 0 };
    static const uint32_t left[8] = { READY_BUTTON_DOWN, READY_BUTTON_UP, READY_BUTTON_RIGHT, READY_BUTTON_LEFT, 0, 0, READY_BUTTON_L1, 0 };
    uint32_t pressed = 0;
    for (int bit = 0; bit < 8; bit++) {
        if (r[3] >> bit & 1) pressed |= right[bit];
        if (r[4] >> bit & 1) pressed |= shared[bit];
        if (r[5] >> bit & 1) pressed |= left[bit];
    }
    d->raw.buttons = pressed;
    d->raw.trigger[0] = r[5] & 0x80 ? 65535 : 0;
    d->raw.trigger[1] = r[3] & 0x80 ? 65535 : 0;
    for (int side = 0; side < 2; side++) {
        int value[2];
        pair(r + 6 + 3 * side, value);
        d->raw.stick[2 * side] = 128 + 127 * stick(&d->range[2 * side], value[0]);
        d->raw.stick[2 * side + 1] = 128 - 127 * stick(&d->range[2 * side + 1], value[1]); /* up is positive here */
    }
    unsigned level = r[2] >> 5;
    d->raw.battery = (uint8_t)(level >= 4 ? 100 : level ? level * 25 : 5);
    d->raw.charging = r[2] >> 4 & 1;
    if (r[0] == 0x21 || size < 25) return;
    /* Three samples, the newest first. The axes of the pad turned to those of the DualSense. */
    float accel[3], gyro[3];
    for (int i = 0; i < 3; i++) {
        accel[i] = (float)ready_les16(r + 13 + 2 * i) * d->motion.accel_scale[i];
        gyro[i] = ((float)ready_les16(r + 19 + 2 * i) - d->motion.gyro_bias[i]) * d->motion.gyro_scale[i];
    }
    d->raw.accel[0] = rounded(-accel[1]); d->raw.accel[1] = rounded(accel[2]); d->raw.accel[2] = rounded(-accel[0]);
    d->raw.gyro[0] = rounded(-gyro[1]); d->raw.gyro[1] = rounded(gyro[2]); d->raw.gyro[2] = rounded(-gyro[0]);
}

/* Report 0x3f, over Bluetooth until the full one is asked: sent only when something changes. */
static void simple(ready_decoder *d, const uint8_t *r) {
    static const uint32_t first[8] = { READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_WEST, READY_BUTTON_NORTH, READY_BUTTON_L1, READY_BUTTON_R1, 0, 0 };
    static const uint32_t second[8] = { READY_BUTTON_BACK, READY_BUTTON_START, READY_BUTTON_L3, READY_BUTTON_R3, READY_BUTTON_GUIDE, READY_BUTTON_SHARE, 0, 0 };
    uint32_t pressed = r[3] < 8 ? ready_hat_buttons[r[3]] : 0;
    for (int bit = 0; bit < 8; bit++) {
        if (r[1] >> bit & 1) pressed |= first[bit];
        if (r[2] >> bit & 1) pressed |= second[bit];
    }
    d->raw.buttons = pressed;
    d->raw.trigger[0] = r[1] & 0x40 ? 65535 : 0;
    d->raw.trigger[1] = r[1] & 0x80 ? 65535 : 0;
    for (int i = 0; i < 4; i++) d->raw.stick[i] = ready_axis(ready_le16(r + 4 + 2 * i), 0, 65535);
}

ready_report_result ready_switch_input(ready_decoder *d, const uint8_t *r, size_t size) {
    switch (r[0]) {
    case 0x21: case 0x30: case 0x31:
        if (size < 12) return READY_REPORT_CORRUPT;
        full(d, r, size);
        return READY_REPORT_INPUT;
    case 0x3f:
        if (size < 12) return READY_REPORT_CORRUPT;
        simple(d, r);
        return READY_REPORT_INPUT;
    default: return READY_REPORT_IGNORED;
    }
}

/* Step 0-100 of the pad's logarithmic amplitude scale, 100 is the strongest safe one. */
static int amplitude(uint16_t motor) {
    if (!motor) return 0;
    float a = (float)motor / 65535.0f;
    float step = a > 0.2256f ? 32 * log2f(a * 8.7f) : a > 0.1150f ? 16 * log2f(a * 17.0f) : 15 + 4 * log2f(a * 8.955f);
    int result = (int)lrintf(step);
    return result < 1 ? 1 : result > 100 ? 100 : result;
}

size_t ready_switch_output(const ready_decoder *d, ready_output_state *state, const struct ready_input_feedback *f, uint8_t *out) {
    /* The same for both halves: light motor at 320 Hz, heavy one at 160 Hz. At rest: 00 01 40 40. */
    int high = amplitude(f->high_motor), low = amplitude(f->low_motor);
    out[1] = state->sequence++ & 15;
    for (int side = 0; side < 2; side++) {
        uint8_t *p = out + 2 + 4 * side;
        p[0] = 0x00;
        p[1] = (uint8_t)(0x01 | high << 1);
        p[2] = (uint8_t)(0x40 | (low & 1) << 7);
        p[3] = (uint8_t)(0x40 + (low >> 1));
    }
    out[0] = 0x10;
    /* Player 1-4 as the console shows it: that many lights. */
    uint8_t lights = (uint8_t)((1u << (__builtin_popcount(f->player_leds & 0x1f) > 4 ? 4 : __builtin_popcount(f->player_leds & 0x1f))) - 1);
    if (state->setup || lights != state->player_lights) {
        out[0] = 0x01;
        out[10] = 0x30;
        out[11] = lights;
        state->player_lights = lights;
    }
    return d->transport == READY_TRANSPORT_BLUETOOTH ? 49 : 64;
}
