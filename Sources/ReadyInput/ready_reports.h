/* SPDX-License-Identifier: GPL-3.0-only */
/* Bytes of the physical controllers: input reports to one common form and the
 * feedback back to their output reports. Pure functions, no IOKit. Not public. */
#ifndef READY_REPORTS_H
#define READY_REPORTS_H

#include "ready_input_protocol.h"
#include "ready_input_service.h"

/* What a report says, before calibration. Reports may carry only a part of it,
 * so the decoder keeps it between them. */
typedef struct {
    float    stick[4];      /* lx ly rx ry, 0-255 scale, centre 128, y grows downwards */
    uint16_t trigger[2];    /* 0-65535 */
    uint32_t buttons;       /* enum ready_input_button */
    int16_t  gyro[3], accel[3];
    uint32_t sensor_time;   /* microseconds */
    uint32_t touch[2];
    uint8_t  battery, charging;
} ready_raw;

typedef struct {
    float gyro_bias[3];               /* Switch only: the Sony pads take it away themselves */
    float gyro_scale[3];              /* raw unit -> 1/16 degree per second */
    float accel_bias[3], accel_scale[3]; /* raw unit -> 1/8192 g */
} ready_motion_calibration;

typedef struct { uint16_t centre, below, above; } ready_stick_range; /* travel under and over the centre */

/* One value of a HID report, resolved once from the descriptor. */
typedef enum {
    READY_FIELD_STICK0, READY_FIELD_STICK1, READY_FIELD_STICK2, READY_FIELD_STICK3,
    READY_FIELD_TRIGGER0, READY_FIELD_TRIGGER1,
    READY_FIELD_COMBINED_TRIGGER, /* one centred axis: above left, below right */
    READY_FIELD_BUTTON, READY_FIELD_HAT, READY_FIELD_BUTTON_ARRAY,
    READY_FIELD_DIGITAL_TRIGGER0, READY_FIELD_DIGITAL_TRIGGER1,
    READY_FIELD_BATTERY, READY_FIELD_PADDLES, READY_FIELD_PADDLE_PROFILE,
} ready_field_role;

typedef struct {
    uint8_t  role, report_id, size;
    bool     is_signed;
    uint16_t bit;                 /* after the report ID */
    int32_t  minimum, maximum;
    uint32_t buttons;             /* bus bit; for an array the first usage */
} ready_field;

#define READY_FIELDS 96

typedef struct {
    bool usable;                  /* at least X and Y */
    bool numbered;                /* reports start with their ID */
    uint8_t axis_bits;
    uint16_t input_size;          /* largest input report, with ID */
    int  count;
    uint32_t button_map[33];      /* HID button usage 1-32 -> bus bit, for arrays */
    ready_field fields[READY_FIELDS];
} ready_hid_plan;

typedef struct {
    ready_controller_family    family;
    ready_controller_transport transport;
    uint16_t vendor, product;
    bool full_reports;            /* Sony over Bluetooth: the full report was seen */
    bool guide_report;            /* Xbox: Guide comes in a report of its own */
    uint32_t sensor_ticks;        /* Sony: last time stamp in the pad's unit */
    uint8_t  sensor_rest;
    ready_raw raw;
    ready_motion_calibration motion;
    ready_hid_plan plan;
    bool     described;           /* a descriptor came with the device */
    bool     switch_pro;          /* Nintendo Switch protocol, family stays generic */
    bool     host_clock;          /* no sensor clock in the reports: the caller sets sensor_time */
    ready_stick_range range[4];   /* Switch: raw centre and ends of lx ly rx ry */
    /* Pads that send spurious first trigger values and one-report button glitches. */
    bool     debounce, trigger_neutral_seen;
    uint32_t stable_buttons, pending_buttons;
    int      stable_zone, pending_zone, pending_zone_count;
} ready_decoder;

typedef enum {
    READY_REPORT_CORRUPT = -1,   /* wrong checksum or size */
    READY_REPORT_IGNORED = 0,
    READY_REPORT_INPUT = 1,
    READY_REPORT_ABSENT = 2,     /* wireless adapter with no controller behind it */
} ready_report_result;

void ready_decoder_init(ready_decoder *decoder, uint16_t vendor, uint16_t product,
                        ready_controller_transport transport, const uint8_t *descriptor, size_t size);
ready_report_result ready_decoder_input(ready_decoder *decoder, const uint8_t *report, size_t size);
uint32_t ready_decoder_capabilities(const ready_decoder *decoder);
int      ready_decoder_axis_bits(const ready_decoder *decoder);

/* Is this device a pad that the service should open? `gamepad`: the system lists the
 * Game Pad usage for it, for devices whose descriptor cannot be read. */
bool ready_claims_pad(uint16_t vendor, uint16_t product, bool gamepad, const uint8_t *descriptor, size_t size);
/* Joystick usage with two sticks of the same kind, a d-pad and buttons, and nothing of a wheel. */
bool ready_hid_two_sticks(const uint8_t *descriptor, size_t size, bool *gamepad_usage);

bool ready_is_dualsense_edge(uint16_t vendor, uint16_t product);
ready_controller_family ready_controller_family_of(uint16_t vendor, uint16_t product);

/* Feature reports of the Sony pads. The caller reads them from the device. */
void ready_motion_default(ready_motion_calibration *motion);
bool ready_motion_parse(ready_controller_family family, bool bluetooth, const uint8_t *report, size_t size,
                        ready_motion_calibration *motion);
uint32_t ready_crc32(uint8_t seed, const uint8_t *data, size_t size);
bool ready_crc32_valid(uint8_t seed, const uint8_t *report, size_t size); /* last 4 bytes */
#define READY_CRC_INPUT   0xa1
#define READY_CRC_OUTPUT  0xa2
#define READY_CRC_FEATURE 0xa3

bool ready_is_switch_pro(uint16_t vendor, uint16_t product);
void ready_switch_default(ready_decoder *decoder);
/* 9 bytes as they are in the pad's memory. False, and the safe default, when they make no sense. */
bool ready_switch_stick_calibration(ready_decoder *decoder, int stick, const uint8_t data[9]);
bool ready_switch_motion_calibration(ready_decoder *decoder, const uint8_t data[24]);

bool ready_hid_plan_parse(ready_hid_plan *plan, const uint8_t *descriptor, size_t size, bool xbox);
bool ready_hid_plan_decode(const ready_hid_plan *plan, const uint8_t *report, size_t size, ready_raw *raw,
                           int *combined_trigger);

/* Output. `setup` is true in the first report after the controller is opened. */
typedef struct {
    uint8_t sequence;
    bool    vibration_v2;         /* DualSense firmware 2.21 and later */
    bool    setup;
    uint8_t poll_interval;        /* DualShock 4 over Bluetooth, ms, 0-62 */
    uint8_t player_lights;        /* Switch: they need another report than rumble */
} ready_output_state;

#define READY_OUTPUT_SIZE 80
bool ready_output_takes(const ready_decoder *decoder);
/* Returns the report size, 0 when the controller takes no output. */
size_t ready_output_report(const ready_decoder *decoder, ready_output_state *state,
                           const struct ready_input_feedback *feedback, uint8_t out[READY_OUTPUT_SIZE]);

static inline uint16_t ready_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline int16_t  ready_les16(const uint8_t *p) { return (int16_t)ready_le16(p); }
static inline uint32_t ready_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void ready_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* 8-bit values stay as they are; finer ones use the same scale with fractions,
 * symmetric around 128 as in the mapper. */
static inline float ready_axis(int32_t value, int32_t minimum, int32_t maximum) {
    if (value < minimum) value = minimum;
    if (value > maximum) value = maximum;
    if (minimum == 0 && maximum == 255) return (float)value;
    float centre = (float)(((int64_t)minimum + maximum + 1) / 2);
    float offset = (float)value - centre;
    float span = offset >= 0 ? (float)maximum - centre : centre - (float)minimum;
    return span > 0 ? 128.0f + offset / span * 127.0f : 128.0f;
}

static const uint32_t ready_hat_buttons[8] = {
    READY_BUTTON_UP, READY_BUTTON_UP | READY_BUTTON_RIGHT, READY_BUTTON_RIGHT,
    READY_BUTTON_RIGHT | READY_BUTTON_DOWN, READY_BUTTON_DOWN, READY_BUTTON_DOWN | READY_BUTTON_LEFT,
    READY_BUTTON_LEFT, READY_BUTTON_LEFT | READY_BUTTON_UP,
};

#endif
