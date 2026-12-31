// SPDX-License-Identifier: GPL-3.0-only
/* Which decoder a controller needs, and the quirks of generic pads. */
#include "ready_reports_private.h"

bool ready_is_dualsense_edge(uint16_t vendor, uint16_t product) { return vendor == 0x054c && product == 0x0df2; }

ready_controller_family ready_controller_family_of(uint16_t vendor, uint16_t product) {
    if (vendor == 0x054c) {
        if (product == 0x0ce6 || product == 0x0df2) return READY_FAMILY_DUALSENSE;
        if (product == 0x05c4 || product == 0x09cc || product == 0x0ba0) return READY_FAMILY_DUALSHOCK4;
    }
    /* Not every Microsoft game device is an Xbox pad: there were SideWinder sticks and wheels. */
    static const uint16_t xbox[] = { 0x028e, 0x028f, 0x0291, 0x02a1, 0x02d1, 0x02dd, 0x02e0, 0x02e3, 0x02ea, 0x02fd, 0x02ff, 0x0719,
        0x0b00, 0x0b05, 0x0b0a, 0x0b0c, 0x0b12, 0x0b13, 0x0b20, 0x0b21, 0x0b22 };
    if (vendor == 0x045e)
        for (size_t i = 0; i < sizeof(xbox) / sizeof(*xbox); i++) if (xbox[i] == product) return READY_FAMILY_XBOX;
    return READY_FAMILY_GENERIC;
}

bool ready_claims_pad(uint16_t vendor, uint16_t product, bool gamepad, const uint8_t *descriptor, size_t size) {
    if (ready_controller_family_of(vendor, product) != READY_FAMILY_GENERIC || ready_is_switch_pro(vendor, product)) return true;
    if (!descriptor || !size) return gamepad;
    bool usage = false, sticks = ready_hid_two_sticks(descriptor, size, &usage);
    return usage || gamepad || sticks;
}

void ready_decoder_init(ready_decoder *d, uint16_t vendor, uint16_t product, ready_controller_transport transport,
                        const uint8_t *descriptor, size_t size) {
    memset(d, 0, sizeof(*d));
    d->family = ready_controller_family_of(vendor, product);
    d->transport = transport;
    d->vendor = vendor;
    d->product = product;
    for (int i = 0; i < 4; i++) d->raw.stick[i] = 128.0f;
    d->raw.battery = 255;
    ready_motion_default(&d->motion);
    d->switch_pro = ready_is_switch_pro(vendor, product);
    d->described = descriptor && size;
    if (d->switch_pro) ready_switch_default(d);
    else if (d->family == READY_FAMILY_XBOX || d->family == READY_FAMILY_GENERIC)
        ready_hid_plan_parse(&d->plan, descriptor, size, d->family == READY_FAMILY_XBOX);
    /* GameSir in DirectInput mode, as in the mapper. */
    d->debounce = vendor == 0x3537 && product == 0x1093;
}

/* One axis for both triggers, from -32767 (right) to 32767 (left). */
static void split_trigger(ready_decoder *d, int value) {
    uint16_t *t = d->raw.trigger;
    if (d->debounce) {
        int zone = value > 8192 ? 1 : value < -8192 ? -1 : 0;
        if (abs(value) <= 4096) {
            d->trigger_neutral_seen = true;
            d->stable_zone = d->pending_zone = d->pending_zone_count = 0;
            t[0] = t[1] = 0;
            return;
        }
        /* Full scale before any rest value is a start-up glitch of the pad. */
        if (!zone || (!d->trigger_neutral_seen && abs(value) >= 31744)) { t[0] = t[1] = 0; return; }
        if (zone != d->stable_zone) {
            if (zone != d->pending_zone) { d->pending_zone = zone; d->pending_zone_count = 1; t[0] = t[1] = 0; return; }
            if (++d->pending_zone_count < 2) { t[0] = t[1] = 0; return; }
            d->stable_zone = zone;
            d->pending_zone_count = 0;
        }
    }
    int size = abs(value);
    uint16_t travel = size <= 512 ? 0 : (uint16_t)(size >= 32767 ? 65535 : size * 2);
    t[0] = value > 0 ? travel : 0;
    t[1] = value < 0 ? travel : 0;
}

static ready_report_result generic_input(ready_decoder *d, const uint8_t *r, size_t size) {
    uint32_t before = d->stable_buttons;
    int combined = INT32_MIN;
    if (!ready_hid_plan_decode(&d->plan, r, size, &d->raw, &combined)) return READY_REPORT_IGNORED;
    if (combined != INT32_MIN) split_trigger(d, combined);
    if (d->debounce) {
        uint32_t now = d->raw.buttons;
        if (now == before || now == d->pending_buttons) d->stable_buttons = now;
        d->pending_buttons = now;
        d->raw.buttons = d->stable_buttons;
    }
    return READY_REPORT_INPUT;
}

ready_report_result ready_decoder_input(ready_decoder *d, const uint8_t *report, size_t size) {
    if (!size) return READY_REPORT_CORRUPT;
    if (d->switch_pro) return ready_switch_input(d, report, size);
    switch (d->family) {
    case READY_FAMILY_DUALSENSE:  return ready_dualsense_input(d, report, size);
    case READY_FAMILY_DUALSHOCK4: return ready_dualshock4_input(d, report, size);
    case READY_FAMILY_XBOX:       return ready_xbox_input(d, report, size);
    default: break;
    }
    if (d->plan.usable) return generic_input(d, report, size);
    /* No descriptor at all: the raw XInput structure, as the mapper assumes. One
     * without sticks is something else, and guessing would give a wild pad. */
    return d->described ? READY_REPORT_IGNORED : ready_xbox_input(d, report, size);
}

uint32_t ready_decoder_capabilities(const ready_decoder *d) {
    if (d->switch_pro) return READY_CAP_RUMBLE | READY_CAP_PLAYER_LEDS | READY_CAP_MOTION | READY_CAP_BATTERY;
    switch (d->family) {
    case READY_FAMILY_DUALSENSE:
        return READY_CAP_RUMBLE | READY_CAP_ADAPTIVE_TRIGGER | READY_CAP_LIGHTBAR | READY_CAP_PLAYER_LEDS |
               READY_CAP_TOUCHPAD | READY_CAP_MOTION | READY_CAP_BATTERY;
    case READY_FAMILY_DUALSHOCK4:
        return READY_CAP_RUMBLE | READY_CAP_LIGHTBAR | READY_CAP_TOUCHPAD | READY_CAP_MOTION | READY_CAP_BATTERY;
    case READY_FAMILY_XBOX:
        /* Over USB the pad is behind Apple's driver, whose output reports are not documented. */
        return d->transport == READY_TRANSPORT_BLUETOOTH
            ? READY_CAP_RUMBLE | READY_CAP_TRIGGER_RUMBLE | READY_CAP_BATTERY : 0;
    default: break;
    }
    for (int i = 0; i < d->plan.count; i++)
        if (d->plan.fields[i].role == READY_FIELD_BATTERY) return READY_CAP_BATTERY;
    return 0;
}

int ready_decoder_axis_bits(const ready_decoder *d) {
    if (d->family == READY_FAMILY_DUALSENSE || d->family == READY_FAMILY_DUALSHOCK4) return 8;
    if (d->switch_pro) return 12;
    return d->plan.usable ? d->plan.axis_bits : 16;
}

bool ready_output_takes(const ready_decoder *d) {
    return (ready_decoder_capabilities(d) & (READY_CAP_RUMBLE | READY_CAP_LIGHTBAR)) != 0;
}

size_t ready_output_report(const ready_decoder *d, ready_output_state *state, const struct ready_input_feedback *f,
                           uint8_t out[READY_OUTPUT_SIZE]) {
    memset(out, 0, READY_OUTPUT_SIZE);
    size_t size = 0;
    if (d->switch_pro) size = ready_switch_output(d, state, f, out);
    else switch (d->family) {
    case READY_FAMILY_DUALSENSE:  size = ready_dualsense_output(d, state, f, out); break;
    case READY_FAMILY_DUALSHOCK4: size = ready_dualshock4_output(d, state, f, out); break;
    case READY_FAMILY_XBOX:       size = ready_xbox_output(d, state, f, out); break;
    default: break;
    }
    if (size) state->setup = false;
    return size;
}
