// SPDX-License-Identifier: GPL-3.0-only
/* DualSense, DualSense Edge and DualShock 4. Layouts: Linux hid-playstation
 * (written by Sony) and the DualSense/DualShock 4 pages of controllers.fandom.com.
 * The two families do not share a layout: the DualSense sends the triggers
 * before the buttons, the DualShock 4 after them, and the short Bluetooth
 * report 0x01 of both follows the DualShock 4. */
#include "ready_reports_private.h"
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

uint32_t ready_crc32(uint8_t seed, const uint8_t *data, size_t size) {
    uint32_t crc = ~0u;
#if defined(__ARM_FEATURE_CRC32)
    crc = __crc32b(crc, seed);
    while (size >= 8) {
        uint64_t word;
        memcpy(&word, data, 8);
        crc = __crc32d(crc, word);
        data += 8; size -= 8;
    }
    while (size--) crc = __crc32b(crc, *data++);
#else
    crc ^= seed;
    for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    while (size--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
#endif
    return ~crc;
}

bool ready_crc32_valid(uint8_t seed, const uint8_t *report, size_t size) {
    return size > 4 && ready_crc32(seed, report, size - 4) == ready_le32(report + size - 4);
}

void ready_motion_default(ready_motion_calibration *motion) {
    for (int i = 0; i < 3; i++) {
        motion->gyro_bias[i] = 0.0f;
        motion->gyro_scale[i] = 1.0f;  /* full scale is 2048 degrees per second */
        motion->accel_bias[i] = 0.0f;
        motion->accel_scale[i] = 1.0f; /* 8192 units per g */
    }
}

bool ready_motion_parse(ready_controller_family family, bool bluetooth, const uint8_t *r, size_t size,
                        ready_motion_calibration *motion) {
    ready_motion_default(motion);
    if (size < 35) return false;
    if (bluetooth && size >= 41 && !ready_crc32_valid(READY_CRC_FEATURE, r, 41)) return false;
    int bias[3], plus[3], minus[3];
    for (int i = 0; i < 3; i++) bias[i] = ready_les16(r + 1 + 2 * i);
    /* The DualShock 4 over Bluetooth groups the three maxima before the three
     * minima; over USB they alternate. Maxima are positive, so the sign tells,
     * which also covers the wireless adapter. */
    bool grouped = family == READY_FAMILY_DUALSHOCK4 && ready_les16(r + 9) > 0;
    for (int i = 0; i < 3; i++) {
        plus[i] = ready_les16(r + (grouped ? 7 + 2 * i : 7 + 4 * i));
        minus[i] = ready_les16(r + (grouped ? 13 + 2 * i : 9 + 4 * i));
    }
    int speed = ready_les16(r + 19) + ready_les16(r + 21);
    bool valid = speed > 0;
    ready_motion_calibration result;
    ready_motion_default(&result);
    for (int i = 0; i < 3; i++) {
        int range = abs(plus[i] - bias[i]) + abs(minus[i] - bias[i]);
        int high = ready_les16(r + 23 + 4 * i), low = ready_les16(r + 25 + 4 * i);
        if (range <= 0 || high - low <= 0) { valid = false; break; }
        result.gyro_scale[i] = (float)speed * 16.0f / (float)range;
        result.accel_bias[i] = (float)high - (float)(high - low) / 2.0f;
        result.accel_scale[i] = 2.0f * 8192.0f / (float)(high - low);
        /* A pad with nonsense in its memory is better off with the nominal values. */
        if (result.gyro_scale[i] < 0.25f || result.gyro_scale[i] > 4.0f ||
            result.accel_scale[i] < 0.25f || result.accel_scale[i] > 4.0f) valid = false;
    }
    if (valid) *motion = result;
    return valid;
}

static int16_t to_int16(float value) {
    return value >= 32767.0f ? 32767 : value <= -32768.0f ? -32768 : (int16_t)lrintf(value);
}

static void motion(ready_decoder *d, const uint8_t *p) {
    for (int i = 0; i < 3; i++) {
        d->raw.gyro[i] = to_int16((float)ready_les16(p + 2 * i) * d->motion.gyro_scale[i]);
        d->raw.accel[i] = to_int16(((float)ready_les16(p + 6 + 2 * i) - d->motion.accel_bias[i]) * d->motion.accel_scale[i]);
    }
}

static uint32_t touch(const uint8_t *p, unsigned height) {
    unsigned x = p[1] | (unsigned)(p[2] & 15) << 8, y = p[2] >> 4 | (unsigned)p[3] << 4;
    if (x > 1919) x = 1919;
    if (y >= height) y = height - 1;
    if (height != 1080) y = y * 1079 / (height - 1);
    return READY_TOUCH(!(p[0] & 0x80), p[0] & 0x7f, x, y);
}

/* Same three bytes in both families, at different offsets. */
static uint32_t buttons(const uint8_t *p) {
    uint32_t result = (p[0] & 15) < 8 ? ready_hat_buttons[p[0] & 15] : 0;
    if (p[0] & 0x10) result |= READY_BUTTON_WEST;
    if (p[0] & 0x20) result |= READY_BUTTON_SOUTH;
    if (p[0] & 0x40) result |= READY_BUTTON_EAST;
    if (p[0] & 0x80) result |= READY_BUTTON_NORTH;
    if (p[1] & 0x01) result |= READY_BUTTON_L1;
    if (p[1] & 0x02) result |= READY_BUTTON_R1;
    if (p[1] & 0x10) result |= READY_BUTTON_BACK;
    if (p[1] & 0x20) result |= READY_BUTTON_START;
    if (p[1] & 0x40) result |= READY_BUTTON_L3;
    if (p[1] & 0x80) result |= READY_BUTTON_R3;
    if (p[2] & 0x01) result |= READY_BUTTON_GUIDE;
    if (p[2] & 0x02) result |= READY_BUTTON_TOUCHPAD;
    return result;
}

static void sticks(ready_decoder *d, const uint8_t *p) {
    for (int i = 0; i < 4; i++) d->raw.stick[i] = p[i];
}

static uint16_t trigger(uint8_t value) { return (uint16_t)(value * 257u); }

/* x y rx ry, three button bytes, L2 R2: start of every DualShock 4 report and
 * the whole short Bluetooth report of both families. */
static void dualshock4_head(ready_decoder *d, const uint8_t *p) {
    sticks(d, p);
    d->raw.buttons = buttons(p + 4);
    d->raw.trigger[0] = trigger(p[7]);
    d->raw.trigger[1] = trigger(p[8]);
}

ready_report_result ready_dualsense_input(ready_decoder *d, const uint8_t *r, size_t size) {
    const uint8_t *p;
    if (r[0] == 0x31) {
        if (size < 78 || !ready_crc32_valid(READY_CRC_INPUT, r, 78)) return READY_REPORT_CORRUPT;
        d->full_reports = true;
        p = r + 2;
    } else if (r[0] == 0x01 && d->transport == READY_TRANSPORT_BLUETOOTH) {
        if (size < 10) return READY_REPORT_CORRUPT;
        dualshock4_head(d, r + 1);
        return READY_REPORT_INPUT;
    } else if (r[0] == 0x01) {
        if (size < 64) return READY_REPORT_CORRUPT;
        p = r + 1;
    } else {
        return READY_REPORT_IGNORED;
    }
    sticks(d, p);
    d->raw.trigger[0] = trigger(p[4]);
    d->raw.trigger[1] = trigger(p[5]);
    uint32_t pressed = buttons(p + 7);
    if (p[9] & 0x04) pressed |= READY_BUTTON_MUTE;
    if (ready_is_dualsense_edge(d->vendor, d->product)) {
        if (p[9] & 0x80) pressed |= READY_BUTTON_PADDLE1;
        if (p[9] & 0x40) pressed |= READY_BUTTON_PADDLE2;
        if (p[9] & 0x20) pressed |= READY_BUTTON_PADDLE3;
        if (p[9] & 0x10) pressed |= READY_BUTTON_PADDLE4;
    }
    d->raw.buttons = pressed;
    motion(d, p + 15);
    /* Units of 1/3 us. A running sum, so that the result wraps at 32 bits too. */
    uint32_t ticks = ready_le32(p + 27);
    d->raw.sensor_time += (ticks - d->sensor_ticks + d->sensor_rest) / 3;
    d->sensor_rest = (uint8_t)((ticks - d->sensor_ticks + d->sensor_rest) % 3);
    d->sensor_ticks = ticks;
    d->raw.touch[0] = touch(p + 32, 1080);
    d->raw.touch[1] = touch(p + 36, 1080);
    unsigned level = p[52] & 15, state = p[52] >> 4;
    if (state <= 2) {
        d->raw.battery = (uint8_t)(state == 2 || level >= 10 ? 100 : level * 10 + 5);
        d->raw.charging = state != 0;
    } else {
        d->raw.battery = 255;
        d->raw.charging = 0;
    }
    return READY_REPORT_INPUT;
}

ready_report_result ready_dualshock4_input(ready_decoder *d, const uint8_t *r, size_t size) {
    const uint8_t *p;
    if (d->transport == READY_TRANSPORT_BLUETOOTH && r[0] == 0x01) {
        if (size < 10) return READY_REPORT_CORRUPT;
        dualshock4_head(d, r + 1);
        return READY_REPORT_INPUT;
    }
    if (r[0] == 0x11) {
        if (size < 78 || !ready_crc32_valid(READY_CRC_INPUT, r, 78)) return READY_REPORT_CORRUPT;
        d->full_reports = true;
        p = r + 3;
    } else if (r[0] == 0x01) {
        if (size < 64) return READY_REPORT_CORRUPT;
        p = r + 1;
    } else {
        return READY_REPORT_IGNORED;
    }
    /* The wireless adapter keeps sending reports with no pad behind it. */
    if (d->product == 0x0ba0 && p[30] & 0x04) return READY_REPORT_ABSENT;
    dualshock4_head(d, p);
    uint16_t ticks = ready_le16(p + 9);          /* units of 16/3 us */
    uint32_t step = (uint32_t)(uint16_t)(ticks - (uint16_t)d->sensor_ticks) * 16 + d->sensor_rest;
    d->raw.sensor_time += step / 3;
    d->sensor_rest = (uint8_t)(step % 3);
    d->sensor_ticks = ticks;
    motion(d, p + 12);
    unsigned reports = p[32];
    if (reports && reports <= 4) {               /* oldest first: the last one is now */
        const uint8_t *last = p + 33 + 9 * (reports - 1);
        d->raw.touch[0] = touch(last + 1, 942);
        d->raw.touch[1] = touch(last + 5, 942);
    }
    unsigned level = p[29] & 15;
    bool cable = p[29] & 0x10;
    d->raw.charging = cable && level <= 11;
    d->raw.battery = (uint8_t)(level < 10 ? level * 10 + 5 : cable && level > 11 ? 255 : 100);
    return READY_REPORT_INPUT;
}

static size_t finish_bluetooth(uint8_t *out) {
    ready_put32(out + 74, ready_crc32(READY_CRC_OUTPUT, out, 74));
    return 78;
}

static uint8_t motor(uint16_t value) { return (uint8_t)((value * 255u + 32767u) / 65535u); }

size_t ready_dualsense_output(const ready_decoder *d, ready_output_state *state,
                              const struct ready_input_feedback *f, uint8_t *out) {
    uint8_t *p;
    if (d->transport == READY_TRANSPORT_BLUETOOTH) {
        out[0] = 0x31;
        out[1] = (uint8_t)(state->sequence++ << 4);
        out[2] = 0x10;
        p = out + 3;
    } else {
        out[0] = 0x02;
        p = out + 1;
    }
    p[0] = 0x02 | 0x04 | 0x08;                   /* rumble instead of audio haptics, both triggers */
    if (state->vibration_v2) p[38] |= 0x04; else p[0] |= 0x01;
    p[1] = 0x04 | 0x10;                          /* light bar, player LEDs */
    p[2] = motor(f->high_motor);
    p[3] = motor(f->low_motor);
    if (f->valid & READY_FEEDBACK_MUTE_LED) { p[1] |= 0x01; p[8] = f->mute_led; }
    memcpy(p + 10, f->right_trigger, 11);
    memcpy(p + 21, f->left_trigger, 11);
    if (state->setup) { p[38] |= 0x02; p[41] = 0x02; } /* ends the blue start animation */
    p[43] = f->player_leds & 0x3f;
    p[44] = f->red; p[45] = f->green; p[46] = f->blue;
    return d->transport == READY_TRANSPORT_BLUETOOTH ? finish_bluetooth(out) : 48;
}

size_t ready_dualshock4_output(const ready_decoder *d, ready_output_state *state,
                               const struct ready_input_feedback *f, uint8_t *out) {
    uint8_t *p;
    if (d->transport == READY_TRANSPORT_BLUETOOTH) {
        out[0] = 0x11;
        out[1] = 0xc0 | (state->poll_interval & 0x3f); /* HID data with checksum, and how often the pad reports */
        p = out + 3;
    } else {
        out[0] = 0x05;
        p = out + 1;
    }
    p[0] = 0x01 | 0x02 | 0x04;
    p[3] = motor(f->high_motor);
    p[4] = motor(f->low_motor);
    p[5] = f->red; p[6] = f->green; p[7] = f->blue;
    return d->transport == READY_TRANSPORT_BLUETOOTH ? finish_bluetooth(out) : 32;
}
