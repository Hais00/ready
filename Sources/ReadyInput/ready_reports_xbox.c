// SPDX-License-Identifier: GPL-3.0-only
/* Xbox controllers. Over Bluetooth they are HID devices whose descriptor depends
 * on the firmware, so the descriptor is used when there is one; the fixed layouts
 * are those listed by SDL and xpadneo. Over USB macOS's own XboxGamepad driver
 * publishes a HID device that repeats the packets of the wire: the 20-byte Xbox
 * 360 packet and the GIP messages 0x20 (input) and 0x07 (guide). */
#include "ready_reports_private.h"

#define PADDLES (READY_BUTTON_PADDLE1 | READY_BUTTON_PADDLE2 | READY_BUTTON_PADDLE3 | READY_BUTTON_PADDLE4)

static uint32_t paddles(uint8_t bits) { return (uint32_t)(bits & 15) * READY_BUTTON_PADDLE1; }

/* 0-1023 */
static uint16_t trigger10(unsigned value) { return (uint16_t)((value > 1023 ? 1023 : value) * 65535u / 1023u); }

/* Signed, up positive. */
static void signed_sticks(ready_decoder *d, const uint8_t *p) {
    for (int i = 0; i < 4; i++) {
        int value = ready_les16(p + 2 * i);
        if (i & 1) value = -value;
        d->raw.stick[i] = ready_axis(value, -32768, 32767);
    }
}

/* XINPUT_GAMEPAD: buttons, two trigger bytes, four signed axes. */
static void xinput(ready_decoder *d, const uint8_t *p) {
    uint32_t bits = ready_le16(p);
    d->raw.buttons = (bits & 0xf3ffu) | (bits & 0x0400u); /* bit 10 is Guide here too */
    d->raw.trigger[0] = (uint16_t)(p[2] * 257u);
    d->raw.trigger[1] = (uint16_t)(p[3] * 257u);
    signed_sticks(d, p + 4);
}

static void gip(ready_decoder *d, const uint8_t *p, size_t size) {
    static const uint32_t low[8] = { 0, 0, READY_BUTTON_START, READY_BUTTON_BACK,
        READY_BUTTON_SOUTH, READY_BUTTON_EAST, READY_BUTTON_WEST, READY_BUTTON_NORTH };
    static const uint32_t high[8] = { READY_BUTTON_UP, READY_BUTTON_DOWN, READY_BUTTON_LEFT, READY_BUTTON_RIGHT,
        READY_BUTTON_L1, READY_BUTTON_R1, READY_BUTTON_L3, READY_BUTTON_R3 };
    uint32_t pressed = d->raw.buttons & READY_BUTTON_GUIDE; /* has its own message */
    for (int bit = 0; bit < 8; bit++) {
        if (p[0] >> bit & 1) pressed |= low[bit];
        if (p[1] >> bit & 1) pressed |= high[bit];
    }
    if (size > 14 && d->product == 0x0b12 && p[14] & 1) pressed |= READY_BUTTON_SHARE;
    if (size > 14 && d->product == 0x0b00) pressed |= paddles(p[14]);
    d->raw.buttons = pressed;
    d->raw.trigger[0] = trigger10(ready_le16(p + 2));
    d->raw.trigger[1] = trigger10(ready_le16(p + 4));
    signed_sticks(d, p + 6);
}

/* Elite Series 2 with early firmware: paddles in long reports, not in the descriptor. */
static void elite_paddles(ready_decoder *d, const uint8_t *r, size_t size) {
    size_t index = size == 55 ? 33 : size == 39 ? 17 : 0;
    if (!index || (d->product != 0x0b05 && d->product != 0x0b22)) return;
    d->raw.buttons &= ~PADDLES;
    if (!r[index + 2]) d->raw.buttons |= paddles(r[index]); /* not zero: the pad's profile maps them */
}

static void bluetooth(ready_decoder *d, const uint8_t *r, size_t size) {
    for (int i = 0; i < 4; i++) d->raw.stick[i] = ready_axis(ready_le16(r + 1 + 2 * i), 0, 65535);
    d->raw.trigger[0] = trigger10(ready_le16(r + 9));
    d->raw.trigger[1] = trigger10(ready_le16(r + 11));
    uint32_t pressed = r[13] >= 1 && r[13] <= 8 ? ready_hat_buttons[r[13] - 1] : 0;
    uint8_t a = r[14], b = r[15];
    if (size == 16) {                                /* firmware 3: ten buttons in a row, Guide apart */
        pressed |= d->raw.buttons & READY_BUTTON_GUIDE;
        pressed |= (uint32_t)(a & 15) << 12;
        if (a & 0x10) pressed |= READY_BUTTON_L1;
        if (a & 0x20) pressed |= READY_BUTTON_R1;
        if (a & 0x40) pressed |= READY_BUTTON_BACK;
        if (a & 0x80) pressed |= READY_BUTTON_START;
        if (b & 0x01) pressed |= READY_BUTTON_L3;
        if (b & 0x02) pressed |= READY_BUTTON_R3;
    } else {
        if (a & 0x01) pressed |= READY_BUTTON_SOUTH;
        if (a & 0x02) pressed |= READY_BUTTON_EAST;
        if (a & 0x08) pressed |= READY_BUTTON_WEST;
        if (a & 0x10) pressed |= READY_BUTTON_NORTH;
        if (a & 0x40) pressed |= READY_BUTTON_L1;
        if (a & 0x80) pressed |= READY_BUTTON_R1;
        if (b & 0x04) pressed |= READY_BUTTON_BACK;
        if (b & 0x08) pressed |= READY_BUTTON_START;
        if (b & 0x10 || (d->guide_report && d->raw.buttons & READY_BUTTON_GUIDE)) pressed |= READY_BUTTON_GUIDE;
        if (b & 0x20) pressed |= READY_BUTTON_L3;
        if (b & 0x40) pressed |= READY_BUTTON_R3;
        if (r[16] & 1) pressed |= d->product == 0x0b13 ? READY_BUTTON_SHARE : READY_BUTTON_BACK;
        if (size == 20 && d->product == 0x0b22 && !r[17]) pressed |= paddles(r[19]);
    }
    d->raw.buttons = pressed;
}

ready_report_result ready_xbox_input(ready_decoder *d, const uint8_t *r, size_t size) {
    if (d->family == READY_FAMILY_GENERIC || d->product == 0x028e) {
        if (size >= 14 && r[0] == 0x00 && r[1] >= 0x14 && r[1] <= size) xinput(d, r + 2);
        else if (size >= 13) xinput(d, r + 1);       /* report ID or its placeholder first */
        else if (size == 12) xinput(d, r);
        else return READY_REPORT_IGNORED;
        return READY_REPORT_INPUT;
    }
    if (d->transport != READY_TRANSPORT_BLUETOOTH) {
        if (r[0] == 0x20 && size >= 18) { gip(d, r + 4, size - 4); return READY_REPORT_INPUT; }
        if (r[0] == 0x07 && size >= 5) {
            d->raw.buttons = (d->raw.buttons & ~READY_BUTTON_GUIDE) | (r[4] & 1 ? READY_BUTTON_GUIDE : 0);
            return READY_REPORT_INPUT;
        }
    }
    if (d->plan.usable) {
        int combined = 0;
        if (!ready_hid_plan_decode(&d->plan, r, size, &d->raw, &combined)) return READY_REPORT_IGNORED;
        if (r[0] == 0x01) elite_paddles(d, r, size);
        return READY_REPORT_INPUT;
    }
    if (r[0] == 0x01 && size >= 16) {
        bluetooth(d, r, size);
        elite_paddles(d, r, size);
        return READY_REPORT_INPUT;
    }
    if (r[0] == 0x02 && size >= 2) {
        d->guide_report = true;
        d->raw.buttons = (d->raw.buttons & ~READY_BUTTON_GUIDE) | (r[1] & 1 ? READY_BUTTON_GUIDE : 0);
        return READY_REPORT_INPUT;
    }
    if (r[0] == 0x04 && size >= 2) {
        static const uint8_t percent[4] = { 10, 40, 70, 100 };
        d->raw.battery = percent[r[1] & 3];
        d->raw.charging = (r[1] & 0x0c) == 0;
        return READY_REPORT_INPUT;
    }
    return READY_REPORT_IGNORED;
}

static uint8_t percent(uint16_t motor) { return (uint8_t)((motor * 100u + 32767u) / 65535u); }

size_t ready_xbox_output(const ready_decoder *d, ready_output_state *state, const struct ready_input_feedback *f,
                         uint8_t *out) {
    (void)state;
    if (d->transport != READY_TRANSPORT_BLUETOOTH) return 0;
    out[0] = 0x03;
    out[1] = 0x0f;                                   /* all four motors */
    out[2] = percent(f->left_trigger_motor);
    out[3] = percent(f->right_trigger_motor);
    out[4] = percent(f->low_motor);
    out[5] = percent(f->high_motor);
    out[6] = 0xff;                                   /* 2.55 s, repeated: until the next report */
    out[7] = 0x00;
    out[8] = 0xeb;
    return 9;
}
