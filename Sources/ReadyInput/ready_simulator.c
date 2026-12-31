// SPDX-License-Identifier: GPL-3.0-only
/* See ready_input_simulator.h. The encoders are written from the same public
 * references as the decoders and share only the checksum with them. */
#include "ready_input_simulator.h"
#include "ready_service_private.h"

#include <errno.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

/* ---- Models ---- */

typedef enum { SIM_DUALSENSE, SIM_DUALSHOCK4, SIM_XBOX_BT, SIM_XBOX_GIP, SIM_XBOX_360, SIM_HID8, SIM_HID16, SIM_COMBINED, SIM_SWITCH } sim_layout;

/* Xbox Series X|S over Bluetooth, as published in xpadneo's docs/descriptors. */
static const uint8_t xbox_descriptor[] = {
    0x05,0x01,0x09,0x05,0xa1,0x01,0x85,0x01,0x09,0x01,0xa1,0x00,0x09,0x30,0x09,0x31,0x15,0x00,0x27,0xff,0xff,0x00,0x00,
    0x95,0x02,0x75,0x10,0x81,0x02,0xc0,0x09,0x01,0xa1,0x00,0x09,0x32,0x09,0x35,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x95,
    0x02,0x75,0x10,0x81,0x02,0xc0,0x05,0x02,0x09,0xc5,0x15,0x00,0x26,0xff,0x03,0x95,0x01,0x75,0x0a,0x81,0x02,0x15,0x00,
    0x25,0x00,0x75,0x06,0x95,0x01,0x81,0x03,0x05,0x02,0x09,0xc4,0x15,0x00,0x26,0xff,0x03,0x95,0x01,0x75,0x0a,0x81,0x02,
    0x15,0x00,0x25,0x00,0x75,0x06,0x95,0x01,0x81,0x03,0x05,0x01,0x09,0x39,0x15,0x01,0x25,0x08,0x35,0x00,0x46,0x3b,0x01,
    0x66,0x14,0x00,0x75,0x04,0x95,0x01,0x81,0x42,0x75,0x04,0x95,0x01,0x15,0x00,0x25,0x00,0x35,0x00,0x45,0x00,0x65,0x00,
    0x81,0x03,0x05,0x09,0x19,0x01,0x29,0x0f,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x0f,0x81,0x02,0x15,0x00,0x25,0x00,0x75,
    0x01,0x95,0x01,0x81,0x03,0x05,0x0c,0x0a,0xb2,0x00,0x15,0x00,0x25,0x01,0x95,0x01,0x75,0x01,0x81,0x02,0x15,0x00,0x25,
    0x00,0x75,0x07,0x95,0x01,0x81,0x03,0x05,0x0f,0x09,0x21,0x85,0x03,0xa1,0x02,0x09,0x97,0x15,0x00,0x25,0x01,0x75,0x04,
    0x95,0x01,0x91,0x02,0x15,0x00,0x25,0x00,0x75,0x04,0x95,0x01,0x91,0x03,0x09,0x70,0x15,0x00,0x25,0x64,0x75,0x08,0x95,
    0x04,0x91,0x02,0x09,0x50,0x66,0x01,0x10,0x55,0x0e,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x01,0x91,0x02,0x09,0xa7,
    0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x01,0x91,0x02,0x65,0x00,0x55,0x00,0x09,0x7c,0x15,0x00,0x26,0xff,0x00,0x75,
    0x08,0x95,0x01,0x91,0x02,0xc0,0xc0,
};
/* A common DirectInput pad: X Y Z Rz in 8 bits, hat, 12 buttons, no report ID. */
static const uint8_t generic8_descriptor[] = {
    0x05,0x01,0x09,0x04,0xa1,0x01,0x15,0x00,0x26,0xff,0x00,0x75,0x08,0x95,0x04,0x09,0x30,0x09,0x31,0x09,0x32,0x09,0x35,
    0x81,0x02,0x25,0x07,0x75,0x04,0x95,0x01,0x09,0x39,0x81,0x42,0x25,0x01,0x75,0x01,0x95,0x0c,0x05,0x09,0x19,0x01,0x29,
    0x0c,0x81,0x02,0xc0,
};
/* 16-bit sticks, 8-bit triggers on Z/Rz, hat, 11 buttons in XInput order, report ID 1. */
static const uint8_t generic16_descriptor[] = {
    0x05,0x01,0x09,0x05,0xa1,0x01,0x85,0x01,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x04,0x09,0x30,0x09,0x31,
    0x09,0x33,0x09,0x34,0x81,0x02,0x26,0xff,0x00,0x75,0x08,0x95,0x02,0x09,0x32,0x09,0x35,0x81,0x02,0x25,0x07,0x75,0x04,
    0x95,0x01,0x09,0x39,0x81,0x42,0x25,0x01,0x75,0x01,0x95,0x0b,0x05,0x09,0x19,0x01,0x29,0x0b,0x81,0x02,0x95,0x01,0x81,
    0x03,0xc0,
};
/* The surface Windows gives an XInput pad: one 16-bit axis for both triggers, 10 buttons, hat 1-8. */
static const uint8_t combined_descriptor[] = {
    0x05,0x01,0x09,0x05,0xa1,0x01,0x15,0x00,0x27,0xff,0xff,0x00,0x00,0x75,0x10,0x95,0x05,0x09,0x30,0x09,0x31,0x09,0x33,
    0x09,0x34,0x09,0x32,0x81,0x02,0x25,0x01,0x75,0x01,0x95,0x0a,0x05,0x09,0x19,0x01,0x29,0x0a,0x81,0x02,0x05,0x01,0x15,
    0x01,0x25,0x08,0x75,0x04,0x95,0x01,0x09,0x39,0x81,0x42,0x75,0x02,0x81,0x03,0xc0,
};

typedef struct {
    const char *name;
    sim_layout layout;
    uint16_t vendor, product;
    ready_controller_transport transport;
    float rate, jitter;                  /* jitter: share of the interval */
    const uint8_t *descriptor; size_t descriptor_size;
} sim_model;

#define USB READY_TRANSPORT_USB
#define BT  READY_TRANSPORT_BLUETOOTH
static const sim_model models[] = {
    { "dualsense-usb",    SIM_DUALSENSE,  0x054c, 0x0ce6, USB, 250, 0.01f, NULL, 0 },
    { "dualsense-bt",     SIM_DUALSENSE,  0x054c, 0x0ce6, BT,  800, 0.60f, NULL, 0 },
    { "edge-usb",         SIM_DUALSENSE,  0x054c, 0x0df2, USB, 250, 0.01f, NULL, 0 },
    { "edge-bt",          SIM_DUALSENSE,  0x054c, 0x0df2, BT,  800, 0.60f, NULL, 0 },
    { "ds4-usb",          SIM_DUALSHOCK4, 0x054c, 0x09cc, USB, 250, 0.01f, NULL, 0 },
    { "ds4-bt",           SIM_DUALSHOCK4, 0x054c, 0x05c4, BT,  800, 0.60f, NULL, 0 },
    { "ds4-dongle",       SIM_DUALSHOCK4, 0x054c, 0x0ba0, USB, 250, 0.01f, NULL, 0 },
    { "xbox-bt",          SIM_XBOX_BT,    0x045e, 0x0b13, BT,  125, 0.30f, xbox_descriptor, sizeof(xbox_descriptor) },
    { "elite-bt",         SIM_XBOX_BT,    0x045e, 0x0b22, BT,  125, 0.30f, NULL, 0 },
    { "xboxone-bt",       SIM_XBOX_BT,    0x045e, 0x02e0, BT,  125, 0.30f, NULL, 0 },
    { "xbox-usb",         SIM_XBOX_GIP,   0x045e, 0x0b12, USB, 250, 0.01f, NULL, 0 },
    { "xbox360-usb",      SIM_XBOX_360,   0x045e, 0x028e, USB, 250, 0.01f, NULL, 0 },
    { "switchpro-usb",    SIM_SWITCH,     0x057e, 0x2009, USB, 67,  0.01f, NULL, 0 },
    { "switchpro-bt",     SIM_SWITCH,     0x057e, 0x2009, BT,  120, 0.30f, NULL, 0 },
    { "generic",          SIM_HID8,       0x0079, 0x0006, USB, 125, 0.01f, generic8_descriptor, sizeof(generic8_descriptor) },
    { "generic-1000",     SIM_HID16,      0x3537, 0x1001, USB, 1000, 0.01f, generic16_descriptor, sizeof(generic16_descriptor) },
    { "generic-xinput",   SIM_HID16,      0x0e6f, 0x0001, USB, 125, 0.01f, generic16_descriptor, sizeof(generic16_descriptor) },
    { "generic-combined", SIM_COMBINED,   0x3537, 0x1093, USB, 1000, 0.01f, combined_descriptor, sizeof(combined_descriptor) },
};

/* ---- Script ---- */

typedef enum {
    OP_WAIT, OP_PRESS, OP_RELEASE, OP_TRIGGER, OP_STICK, OP_MOVE, OP_CIRCLE, OP_TOUCH, OP_UNTOUCH,
    OP_GYRO, OP_ACCEL, OP_BATTERY, OP_CHARGING, OP_DISCONNECT, OP_CONNECT, OP_LOOP,
    OP_FLICKS, OP_CIRCLES,               /* built-in scripts only: without end */
} sim_op;
typedef struct { sim_op op; int which; float value[3]; } sim_command;
typedef struct { sim_command *list; int count; } sim_script;

typedef struct {
    float stick[4];
    float trigger[2];
    uint32_t buttons;
    struct { bool active; int x, y, id; } touch[2];
    float gyro[3], accel[3];
    int battery; bool charging, connected;
} sim_pose;

typedef struct { double start, duration; float from[2], to[2], radius; bool active, circle; } sim_motion;

typedef struct {
    const sim_model *model;
    uint64_t seed;
    float rate, wear, noise, center[2];
    uint32_t limit;
    int      serial;
    bool     mute, changes;
    char script_name[512];
    sim_script script;

    uint32_t index;                      /* next report */
    double   now, next;                  /* ms of the script */
    int      position;
    sim_pose pose;
    sim_motion motion[2];
    sim_op   endless;
    double   endless_start;
    uint8_t  sequence, touch_id;
    bool     full;                       /* Sony over Bluetooth: calibration was read; Switch: full reports asked */
    uint32_t guide_sent;
} sim_pad;

static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ x >> 30) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ x >> 27) * 0x94d049bb133111ebull;
    return x ^ x >> 31;
}
/* -1..1, the same for the same report. */
static float noise(const sim_pad *pad, uint32_t index, unsigned channel) {
    uint64_t value = mix(mix(pad->seed * 131 + channel) ^ index);
    return (float)((double)(value >> 11) / 4503599627370496.0 - 1.0);
}

static bool append(sim_script *script, sim_command command) {
    sim_command *grown = realloc(script->list, sizeof(command) * (size_t)(script->count + 1));
    if (!grown) return false;
    script->list = grown;
    script->list[script->count++] = command;
    return true;
}
static void say(sim_script *script, sim_op op, int which, float a, float b, float c) {
    append(script, (sim_command){ op, which, { a, b, c } });
}

static const struct { const char *name; uint32_t bit; } button_names[] = {
    { "up", READY_BUTTON_UP }, { "down", READY_BUTTON_DOWN }, { "left", READY_BUTTON_LEFT }, { "right", READY_BUTTON_RIGHT },
    { "start", READY_BUTTON_START }, { "back", READY_BUTTON_BACK }, { "l3", READY_BUTTON_L3 }, { "r3", READY_BUTTON_R3 },
    { "l1", READY_BUTTON_L1 }, { "r1", READY_BUTTON_R1 }, { "guide", READY_BUTTON_GUIDE }, { "touchpad", READY_BUTTON_TOUCHPAD },
    { "south", READY_BUTTON_SOUTH }, { "east", READY_BUTTON_EAST }, { "west", READY_BUTTON_WEST }, { "north", READY_BUTTON_NORTH },
    { "mute", READY_BUTTON_MUTE }, { "share", READY_BUTTON_SHARE }, { "paddle1", READY_BUTTON_PADDLE1 },
    { "paddle2", READY_BUTTON_PADDLE2 }, { "paddle3", READY_BUTTON_PADDLE3 }, { "paddle4", READY_BUTTON_PADDLE4 },
};
#define BUTTONS (int)(sizeof(button_names) / sizeof(*button_names))

static void tap(sim_script *script, int button, float down, float up) {
    say(script, OP_PRESS, button, 0, 0, 0); say(script, OP_WAIT, 0, down, 0, 0);
    say(script, OP_RELEASE, button, 0, 0, 0); say(script, OP_WAIT, 0, up, 0, 0);
}

static int button_index(const char *name) {
    for (int i = 0; i < BUTTONS; i++) if (!strcasecmp(name, button_names[i].name)) return i;
    return -1;
}

static bool builtin(sim_script *script, const char *name) {
    if (!strcmp(name, "idle")) return true;
    if (!strcmp(name, "circle") || !strcmp(name, "worn")) { say(script, OP_CIRCLES, 0, 0, 0, 0); return true; }
    if (!strcmp(name, "flick")) { say(script, OP_FLICKS, 0, 0, 0, 0); return true; }
    if (!strcmp(name, "buttons")) {
        for (int i = 0; i < BUTTONS; i++) tap(script, i, 200, 100);
        for (int side = 0; side < 2; side++) {
            for (int step = 1; step <= 10; step++) { say(script, OP_TRIGGER, side, (float)step / 10, 0, 0); say(script, OP_WAIT, 0, 20, 0, 0); }
            say(script, OP_TRIGGER, side, 0, 0, 0); say(script, OP_WAIT, 0, 100, 0, 0);
        }
        for (int step = 0; step <= 10; step++) { say(script, OP_TOUCH, 0, (float)(step * 190), (float)(step * 100), 0); say(script, OP_WAIT, 0, 20, 0, 0); }
        say(script, OP_UNTOUCH, 0, 0, 0, 0);
        say(script, OP_WAIT, 0, 300, 0, 0);
        say(script, OP_LOOP, 0, 0, 0, 0);
        return true;
    }
    if (!strcmp(name, "reconnect")) {
        say(script, OP_WAIT, 0, 1500, 0, 0); say(script, OP_PRESS, button_index("south"), 0, 0, 0);
        say(script, OP_WAIT, 0, 1500, 0, 0);
        say(script, OP_DISCONNECT, 0, 0, 0, 0);      /* with a button held, as when a battery runs out */
        say(script, OP_WAIT, 0, 1000, 0, 0);
        say(script, OP_RELEASE, button_index("south"), 0, 0, 0); say(script, OP_CONNECT, 0, 0, 0, 0);
        say(script, OP_LOOP, 0, 0, 0, 0);
        return true;
    }
    if (!strcmp(name, "navigation")) {
        static const char *const path[] = { "right", "right", "down", "left", "south", "down", "down", "up", "east", "right", "l1", "r1" };
        say(script, OP_WAIT, 0, 1000, 0, 0);
        for (size_t i = 0; i < sizeof(path) / sizeof(*path); i++) tap(script, button_index(path[i]), 120, 780);
        say(script, OP_LOOP, 0, 0, 0, 0);
        return true;
    }
    return false;
}

static bool parse_line(sim_script *script, char *line) {
    char *comment = strchr(line, '#'), word[6][32] = {{0}};
    if (comment) *comment = 0;
    int count = sscanf(line, "%31s %31s %31s %31s %31s %31s", word[0], word[1], word[2], word[3], word[4], word[5]);
    if (count <= 0) return true;
    float n[4];
    for (int i = 0; i < 4; i++) { n[i] = strtof(word[i + 1], NULL); if (!isfinite(n[i])) return false; }
    const char *op = word[0];
    int side = !strcmp(word[1], "left") ? 0 : !strcmp(word[1], "right") ? 1 : -1;
    if (!strcmp(op, "wait") && count == 2 && n[0] >= 0) say(script, OP_WAIT, 0, n[0], 0, 0);
    else if ((!strcmp(op, "press") || !strcmp(op, "release")) && count == 2 && button_index(word[1]) >= 0)
        say(script, op[0] == 'p' ? OP_PRESS : OP_RELEASE, button_index(word[1]), 0, 0, 0);
    else if (!strcmp(op, "trigger") && count == 3 && side >= 0) say(script, OP_TRIGGER, side, n[1], 0, 0);
    else if (!strcmp(op, "stick") && count == 4 && side >= 0) say(script, OP_STICK, side, n[1], n[2], 0);
    else if (!strcmp(op, "move") && count == 5 && side >= 0) say(script, OP_MOVE, side, n[1], n[2], n[3]);
    else if (!strcmp(op, "circle") && count == 4 && side >= 0) say(script, OP_CIRCLE, side, n[1], n[2], 0);
    else if (!strcmp(op, "touch") && count == 4) say(script, OP_TOUCH, n[0] != 0, n[1], n[2], 0);
    else if (!strcmp(op, "untouch") && count == 2) say(script, OP_UNTOUCH, n[0] != 0, 0, 0, 0);
    else if (!strcmp(op, "gyro") && count == 4) say(script, OP_GYRO, 0, n[0], n[1], n[2]);
    else if (!strcmp(op, "accel") && count == 4) say(script, OP_ACCEL, 0, n[0], n[1], n[2]);
    else if (!strcmp(op, "battery") && count == 2) say(script, OP_BATTERY, 0, n[0], 0, 0);
    else if (!strcmp(op, "charging") && count == 2) say(script, OP_CHARGING, 0, n[0], 0, 0);
    else if (!strcmp(op, "disconnect") && count == 1) say(script, OP_DISCONNECT, 0, 0, 0, 0);
    else if (!strcmp(op, "connect") && count == 1) say(script, OP_CONNECT, 0, 0, 0, 0);
    else if (!strcmp(op, "loop") && count == 1) say(script, OP_LOOP, 0, 0, 0, 0);
    else return false;
    return true;
}

static bool load_script(sim_script *script, const char *name) {
    memset(script, 0, sizeof(*script));
    if (builtin(script, name)) return true;
    FILE *file = fopen(name, "r");
    if (!file) return false;
    char line[512];
    bool valid = true;
    while (valid && fgets(line, sizeof(line), file)) valid = parse_line(script, line);
    fclose(file);
    if (!valid) { free(script->list); memset(script, 0, sizeof(*script)); errno = EINVAL; }
    return valid;
}

static void restart(sim_pad *pad) {
    pad->position = 0;
    pad->next = pad->now;
    pad->endless = OP_WAIT;
    memset(pad->motion, 0, sizeof(pad->motion));
    int battery = pad->pose.battery;
    pad->pose = (sim_pose){ .accel = { 0, 1, 0 }, .battery = battery ? battery : 80, .connected = true };
}

static void run_command(sim_pad *pad, const sim_command *c) {
    sim_pose *pose = &pad->pose;
    switch (c->op) {
    case OP_WAIT: pad->next += c->value[0]; break;
    case OP_PRESS: pose->buttons |= button_names[c->which].bit; break;
    case OP_RELEASE: pose->buttons &= ~button_names[c->which].bit; break;
    case OP_TRIGGER: pose->trigger[c->which] = fminf(fmaxf(c->value[0], 0), 1); break;
    case OP_STICK:
        pad->motion[c->which].active = false;
        pose->stick[2 * c->which] = c->value[0]; pose->stick[2 * c->which + 1] = c->value[1];
        break;
    case OP_MOVE: case OP_CIRCLE: {
        sim_motion *m = &pad->motion[c->which];
        *m = (sim_motion){ .start = pad->next, .active = true, .circle = c->op == OP_CIRCLE };
        if (m->circle) { m->radius = c->value[0]; m->duration = c->value[1]; }
        else {
            m->duration = c->value[2];
            memcpy(m->from, pose->stick + 2 * c->which, sizeof(m->from));
            m->to[0] = c->value[0]; m->to[1] = c->value[1];
        }
        break;
    }
    case OP_TOUCH:
        if (!pose->touch[c->which].active) pose->touch[c->which].id = pad->touch_id++ & 0x7f;
        pose->touch[c->which].active = true;
        pose->touch[c->which].x = (int)fminf(fmaxf(c->value[0], 0), 1919);
        pose->touch[c->which].y = (int)fminf(fmaxf(c->value[1], 0), 1079);
        break;
    case OP_UNTOUCH: pose->touch[c->which].active = false; break;
    case OP_GYRO: memcpy(pose->gyro, c->value, sizeof(pose->gyro)); break;
    case OP_ACCEL: memcpy(pose->accel, c->value, sizeof(pose->accel)); break;
    case OP_BATTERY: pose->battery = (int)fminf(fmaxf(c->value[0], 0), 100); break;
    case OP_CHARGING: pose->charging = c->value[0] != 0; break;
    case OP_DISCONNECT: pose->connected = false; break;
    case OP_CONNECT: pose->connected = true; break;
    case OP_CIRCLES: case OP_FLICKS: pad->endless = c->op; pad->endless_start = pad->next; break;
    case OP_LOOP: break;
    }
}

/* Out fast, back slower, as a thumb that lets the spring pull: the two ways
 * differ in speed, which is what the flick calibration measures. */
static float flick(double phase) {
    if (phase < 0.18) return (float)sin(phase / 0.18 * M_PI_2);
    if (phase < 0.30) return 1;
    if (phase < 0.62) { double back = (phase - 0.30) / 0.32; return (float)(1 - back * back * (3 - 2 * back)); }
    return 0;
}

static void advance(sim_pad *pad) {
    for (int guard = 0; pad->position < pad->script.count && pad->next <= pad->now && guard < 10000; guard++) {
        const sim_command *command = &pad->script.list[pad->position++];
        if (command->op == OP_LOOP) { pad->position = 0; continue; }
        run_command(pad, command);
    }
    for (int side = 0; side < 2; side++) {
        sim_motion *m = &pad->motion[side];
        if (!m->active) continue;
        double t = m->duration > 0 ? (pad->now - m->start) / m->duration : 1;
        float *stick = pad->pose.stick + 2 * side;
        if (m->circle) {
            stick[0] = m->radius * (float)cos(t * 2 * M_PI); stick[1] = m->radius * (float)sin(t * 2 * M_PI);
            if (t >= 1) { m->active = false; stick[0] = stick[1] = 0; }
        } else {
            if (t >= 1) { t = 1; m->active = false; }
            for (int i = 0; i < 2; i++) stick[i] = m->from[i] + (m->to[i] - m->from[i]) * (float)t;
        }
    }
    double elapsed = pad->now - pad->endless_start;
    if (pad->endless == OP_CIRCLES) {
        double angle = elapsed / 1300 * 2 * M_PI;    /* one turn every 1.3 s */
        pad->pose.stick[0] = (float)cos(angle); pad->pose.stick[1] = (float)sin(angle);
        pad->pose.stick[2] = (float)cos(-angle * 1.07); pad->pose.stick[3] = (float)sin(-angle * 1.07);
    } else if (pad->endless == OP_FLICKS) {
        double count = floor(elapsed / 260), size = flick(elapsed / 260 - count);
        double angle = count * 2.39996322972865332;  /* golden angle: every direction in few flicks */
        for (int side = 0; side < 2; side++) {
            pad->pose.stick[2 * side] = (float)(cos(angle + side) * size);
            pad->pose.stick[2 * side + 1] = (float)(sin(angle + side) * size);
        }
    }
}

/* The potentiometers: thumb position -> axis, -1..1, y down. */
static void sense(const sim_pad *pad, float out[4]) {
    for (int side = 0; side < 2; side++) {
        float x = pad->pose.stick[2 * side], y = -pad->pose.stick[2 * side + 1];
        float size = hypotf(x, y), angle = atan2f(y, x), mirror = side ? -1.0f : 1.0f;
        /* A new stick goes a little past the circle; a worn one loses travel unevenly. */
        float reach = 0.97f - pad->wear * (0.10f + 0.07f * cosf(2 * angle + (float)side) + 0.05f * sinf(3 * angle));
        float play = 1 - fminf(size, 1);             /* off centre at rest, not at the end of travel */
        out[2 * side] = x * reach + mirror * pad->center[0] * play;
        out[2 * side + 1] = y * reach - mirror * pad->center[1] * play;
        for (int i = 0; i < 2; i++) out[2 * side + i] += pad->noise / 127.0f * noise(pad, pad->index, (unsigned)(2 * side + i));
    }
}

static uint8_t axis8(float v) { return (uint8_t)fminf(fmaxf(roundf(128 + v * 127), 0), 255); }
static uint16_t axis16(float v) { return (uint16_t)fminf(fmaxf(roundf(32768 + v * 32767), 0), 65535); }
static void put16(uint8_t *p, int v) { p[0] = (uint8_t)v; p[1] = (uint8_t)((unsigned)v >> 8); }

static uint8_t hat(uint32_t b) {                 /* 0 up, clockwise, 8 released */
    static const uint8_t table[16] = { 8, 0, 4, 8, 6, 7, 5, 6, 2, 1, 3, 2, 8, 0, 4, 8 };
    return table[b & 15];
}

static void sony_buttons(const sim_pad *pad, uint8_t *p) {
    uint32_t b = pad->pose.buttons;
    const float *t = pad->pose.trigger;
    p[0] = (uint8_t)(hat(b) | !!(b & READY_BUTTON_WEST) << 4 | !!(b & READY_BUTTON_SOUTH) << 5 |
                     !!(b & READY_BUTTON_EAST) << 6 | !!(b & READY_BUTTON_NORTH) << 7);
    p[1] = (uint8_t)(!!(b & READY_BUTTON_L1) | !!(b & READY_BUTTON_R1) << 1 | (t[0] > 0) << 2 | (t[1] > 0) << 3 |
                     !!(b & READY_BUTTON_BACK) << 4 | !!(b & READY_BUTTON_START) << 5 | !!(b & READY_BUTTON_L3) << 6 | !!(b & READY_BUTTON_R3) << 7);
    p[2] = (uint8_t)(!!(b & READY_BUTTON_GUIDE) | !!(b & READY_BUTTON_TOUCHPAD) << 1);
}

/* Motion as the calibration below declares it: units per degree/s, 8192 per g plus an offset. */
#define GYRO_UNITS 14
static const int accel_offset[3] = { 40, -25, 60 };
static int limit16(double v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int)lrint(v); }
static void sony_motion(const sim_pad *pad, uint8_t *p) {
    for (int i = 0; i < 3; i++) {
        put16(p + 2 * i, limit16(pad->pose.gyro[i] * GYRO_UNITS + 2 * noise(pad, pad->index, 8u + (unsigned)i)));
        put16(p + 6 + 2 * i, limit16(pad->pose.accel[i] * 8192 + accel_offset[i] + 8 * noise(pad, pad->index, 11u + (unsigned)i)));
    }
}

static void sony_touch(const sim_pad *pad, int finger, int height, uint8_t *p) {
    int x = pad->pose.touch[finger].x, y = pad->pose.touch[finger].y * (height - 1) / 1079;
    p[0] = (uint8_t)(pad->pose.touch[finger].id | (pad->pose.touch[finger].active ? 0 : 0x80));
    p[1] = (uint8_t)x; p[2] = (uint8_t)(x >> 8 | (y & 15) << 4); p[3] = (uint8_t)(y >> 4);
}

/* What the memory of the simulated Switch pad says about its sticks: over, centre, under. */
static const int switch_stick[2][3][2] = { { { 1450, 1380 }, { 2080, 1960 }, { 1500, 1420 } }, { { 1400, 1500 }, { 2010, 2110 }, { 1380, 1460 } } };
static void pack12(uint8_t *p, const int v[2]) { p[0] = (uint8_t)v[0]; p[1] = (uint8_t)(v[0] >> 8 | (v[1] & 15) << 4); p[2] = (uint8_t)(v[1] >> 4); }

/* State at the start of reports 0x21 and 0x30. */
static void switch_state(const sim_pad *pad, const float axis[4], uint8_t counter, uint8_t *out) {
    uint32_t b = pad->pose.buttons;
    const float *t = pad->pose.trigger;
    out[1] = counter;
    out[2] = (uint8_t)((pad->pose.battery >= 100 ? 4 : pad->pose.battery / 25) << 5 | (pad->pose.charging ? 0x10 : 0) | (pad->model->transport == USB));
    out[3] = (uint8_t)(!!(b & READY_BUTTON_WEST) | !!(b & READY_BUTTON_NORTH) << 1 | !!(b & READY_BUTTON_SOUTH) << 2 | !!(b & READY_BUTTON_EAST) << 3 |
                       !!(b & READY_BUTTON_R1) << 6 | (t[1] > 0.5f) << 7);
    out[4] = (uint8_t)(!!(b & READY_BUTTON_BACK) | !!(b & READY_BUTTON_START) << 1 | !!(b & READY_BUTTON_R3) << 2 | !!(b & READY_BUTTON_L3) << 3 |
                       !!(b & READY_BUTTON_GUIDE) << 4 | !!(b & READY_BUTTON_SHARE) << 5 | 0x80);
    out[5] = (uint8_t)(!!(b & READY_BUTTON_DOWN) | !!(b & READY_BUTTON_UP) << 1 | !!(b & READY_BUTTON_RIGHT) << 2 | !!(b & READY_BUTTON_LEFT) << 3 |
                       !!(b & READY_BUTTON_L1) << 6 | (t[0] > 0.5f) << 7);
    for (int side = 0; side < 2; side++) {
        int value[2];
        for (int i = 0; i < 2; i++) {
            float v = i ? -axis[2 * side + i] : axis[2 * side + i];
            value[i] = switch_stick[side][1][i] + (int)lrintf(v * (float)switch_stick[side][v > 0 ? 0 : 2][i]);
            value[i] = value[i] < 0 ? 0 : value[i] > 4095 ? 4095 : value[i];
        }
        pack12(out + 6 + 3 * side, value);
    }
    out[12] = 0x09;
}

static size_t encode(sim_pad *pad, uint8_t *out) {
    const sim_pose *pose = &pad->pose;
    uint32_t b = pose->buttons;
    float axis[4];
    sense(pad, axis);
    memset(out, 0, 96);
    uint8_t lt = (uint8_t)lrintf(pose->trigger[0] * 255), rt = (uint8_t)lrintf(pose->trigger[1] * 255);
    int lt10 = (int)lrintf(pose->trigger[0] * 1023), rt10 = (int)lrintf(pose->trigger[1] * 1023);
    uint8_t counter = pad->sequence++;

    switch (pad->model->layout) {
    case SIM_DUALSENSE: case SIM_DUALSHOCK4: {
        bool sense5 = pad->model->layout == SIM_DUALSENSE, bluetooth = pad->model->transport == BT;
        if (bluetooth && !pad->full) {               /* what the pad sends before it is asked for more */
            out[0] = 0x01;
            for (int i = 0; i < 4; i++) out[1 + i] = axis8(axis[i]);
            sony_buttons(pad, out + 5);
            out[7] |= (uint8_t)(counter << 2);
            out[8] = lt; out[9] = rt;
            return 10;
        }
        uint8_t *p = out + (bluetooth ? sense5 ? 2 : 3 : 1);
        for (int i = 0; i < 4; i++) p[i] = axis8(axis[i]);
        if (sense5) {
            out[0] = bluetooth ? 0x31 : 0x01;
            if (bluetooth) out[1] = (uint8_t)(counter << 4 | 1);
            p[4] = lt; p[5] = rt; p[6] = counter;
            sony_buttons(pad, p + 7);
            p[9] |= (uint8_t)(!!(b & READY_BUTTON_MUTE) << 2);
            if (pad->model->product == 0x0df2)
                p[9] |= (uint8_t)(!!(b & READY_BUTTON_PADDLE4) << 4 | !!(b & READY_BUTTON_PADDLE3) << 5 |
                                  !!(b & READY_BUTTON_PADDLE2) << 6 | !!(b & READY_BUTTON_PADDLE1) << 7);
            sony_motion(pad, p + 15);
            ready_put32(p + 27, (uint32_t)(uint64_t)(pad->now * 3000.0));
            sony_touch(pad, 0, 1080, p + 32); sony_touch(pad, 1, 1080, p + 36);
            p[52] = (uint8_t)((pose->battery >= 100 ? 10 : pose->battery / 10) | (pose->charging ? 0x10 : 0));
        } else {
            out[0] = bluetooth ? 0x11 : 0x01;
            if (bluetooth) out[1] = 0xc0;
            sony_buttons(pad, p + 4);
            p[6] |= (uint8_t)(counter << 2);
            p[7] = lt; p[8] = rt;
            put16(p + 9, (int)((uint64_t)(pad->now * 187.5) & 0xffff));
            p[11] = 0x1b;
            sony_motion(pad, p + 12);
            p[29] = (uint8_t)((pose->battery >= 100 ? 10 : pose->battery / 10) | (pose->charging ? 0x10 : 0));
            if (pad->model->product == 0x0ba0 && !pose->connected) p[30] |= 0x04;
            p[32] = 1;                               /* one touch sample */
            p[33] = counter;
            sony_touch(pad, 0, 942, p + 34); sony_touch(pad, 1, 942, p + 38);
        }
        if (!bluetooth) return 64;
        ready_put32(out + 74, ready_crc32(READY_CRC_INPUT, out, 74));
        return 78;
    }
    case SIM_XBOX_BT: {
        bool first = pad->model->product == 0x02e0;
        uint32_t guide = b & READY_BUTTON_GUIDE;
        if (first && guide != pad->guide_sent) {     /* old firmware: Guide in report 2 */
            pad->guide_sent = guide;
            out[0] = 0x02; out[1] = guide != 0;
            return 2;
        }
        out[0] = 0x01;
        for (int i = 0; i < 4; i++) put16(out + 1 + 2 * i, axis16(axis[i]));
        put16(out + 9, lt10); put16(out + 11, rt10);
        out[13] = hat(b) == 8 ? 0 : (uint8_t)(hat(b) + 1);
        if (first) {
            out[14] = (uint8_t)((b >> 12 & 15) | !!(b & READY_BUTTON_L1) << 4 | !!(b & READY_BUTTON_R1) << 5 |
                                !!(b & READY_BUTTON_BACK) << 6 | !!(b & READY_BUTTON_START) << 7);
            out[15] = (uint8_t)(!!(b & READY_BUTTON_L3) | !!(b & READY_BUTTON_R3) << 1);
            return 16;
        }
        out[14] = (uint8_t)(!!(b & READY_BUTTON_SOUTH) | !!(b & READY_BUTTON_EAST) << 1 | !!(b & READY_BUTTON_WEST) << 3 |
                            !!(b & READY_BUTTON_NORTH) << 4 | !!(b & READY_BUTTON_L1) << 6 | !!(b & READY_BUTTON_R1) << 7);
        out[15] = (uint8_t)(!!(b & READY_BUTTON_BACK) << 2 | !!(b & READY_BUTTON_START) << 3 | (guide != 0) << 4 |
                            !!(b & READY_BUTTON_L3) << 5 | !!(b & READY_BUTTON_R3) << 6);
        if (pad->model->product == 0x0b22) { out[19] = (uint8_t)(b / READY_BUTTON_PADDLE1 & 15); return 20; }
        out[16] = !!(b & READY_BUTTON_SHARE);
        return 17;
    }
    case SIM_XBOX_GIP: case SIM_XBOX_360: {
        int s[4];
        for (int i = 0; i < 4; i++) s[i] = limit16((i & 1 ? -axis[i] : axis[i]) * 32767);
        if (pad->model->layout == SIM_XBOX_360) {
            out[1] = 0x14;
            put16(out + 2, (int)(b & 0xf7ff));
            out[4] = lt; out[5] = rt;
            for (int i = 0; i < 4; i++) put16(out + 6 + 2 * i, s[i]);
            return 20;
        }
        uint32_t guide = b & READY_BUTTON_GUIDE;
        if (guide != pad->guide_sent) {
            pad->guide_sent = guide;
            out[0] = 0x07; out[1] = 0x20; out[2] = counter; out[3] = 2; out[4] = guide != 0; out[5] = 0x5b;
            return 6;
        }
        out[0] = 0x20; out[2] = counter; out[3] = 15;
        out[4] = (uint8_t)(!!(b & READY_BUTTON_START) << 2 | !!(b & READY_BUTTON_BACK) << 3 | (b >> 12 & 15) << 4);
        out[5] = (uint8_t)((b & 15) | !!(b & READY_BUTTON_L1) << 4 | !!(b & READY_BUTTON_R1) << 5 |
                           !!(b & READY_BUTTON_L3) << 6 | !!(b & READY_BUTTON_R3) << 7);
        put16(out + 6, lt10); put16(out + 8, rt10);
        for (int i = 0; i < 4; i++) put16(out + 10 + 2 * i, s[i]);
        out[18] = !!(b & READY_BUTTON_SHARE);
        return 19;
    }
    case SIM_SWITCH: {
        if (!pad->full) {
            if (pad->model->transport == USB) return 0;  /* silent until the handshake */
            out[0] = 0x3f;
            out[1] = (uint8_t)(!!(b & READY_BUTTON_SOUTH) | !!(b & READY_BUTTON_EAST) << 1 | !!(b & READY_BUTTON_WEST) << 2 | !!(b & READY_BUTTON_NORTH) << 3 |
                               !!(b & READY_BUTTON_L1) << 4 | !!(b & READY_BUTTON_R1) << 5 | (pose->trigger[0] > 0.5f) << 6 | (pose->trigger[1] > 0.5f) << 7);
            out[2] = (uint8_t)(!!(b & READY_BUTTON_BACK) | !!(b & READY_BUTTON_START) << 1 | !!(b & READY_BUTTON_L3) << 2 | !!(b & READY_BUTTON_R3) << 3 |
                               (b & READY_BUTTON_GUIDE ? 1 : 0) << 4 | !!(b & READY_BUTTON_SHARE) << 5);
            out[3] = hat(b);
            for (int i = 0; i < 4; i++) put16(out + 4 + 2 * i, axis16(axis[i]));
            return 12;
        }
        out[0] = 0x30;
        switch_state(pad, axis, counter, out);
        /* Three samples, newest first. Axes: x to the triggers, y to the left, z up. 14.2 units for a degree/s, 4096 for 1 g. */
        for (int sample = 0; sample < 3; sample++) {
            uint8_t *p = out + 13 + 12 * sample;
            const float accel[3] = { -pose->accel[2], -pose->accel[0], pose->accel[1] }, gyro[3] = { -pose->gyro[2], -pose->gyro[0], pose->gyro[1] };
            for (int i = 0; i < 3; i++) {
                put16(p + 2 * i, limit16(accel[i] * 4096));
                put16(p + 6 + 2 * i, limit16(gyro[i] * 13371 / 936 + (i - 1) * 7));
            }
        }
        return 49;
    }
    case SIM_HID8: {
        for (int i = 0; i < 4; i++) out[i] = axis8(axis[i]);
        uint32_t buttons = !!(b & READY_BUTTON_WEST) | !!(b & READY_BUTTON_SOUTH) << 1 | !!(b & READY_BUTTON_EAST) << 2 |
                           !!(b & READY_BUTTON_NORTH) << 3 | !!(b & READY_BUTTON_L1) << 4 | !!(b & READY_BUTTON_R1) << 5 |
                           (pose->trigger[0] > 0.5f) << 6 | (pose->trigger[1] > 0.5f) << 7 | !!(b & READY_BUTTON_BACK) << 8 |
                           !!(b & READY_BUTTON_START) << 9 | !!(b & READY_BUTTON_L3) << 10 | !!(b & READY_BUTTON_R3) << 11;
        put16(out + 4, (int)((hat(b) == 8 ? 15u : hat(b)) | buttons << 4));
        return 6;
    }
    case SIM_HID16: case SIM_COMBINED: {
        uint32_t buttons = (b >> 12 & 15) | !!(b & READY_BUTTON_L1) << 4 | !!(b & READY_BUTTON_R1) << 5 |
                           !!(b & READY_BUTTON_BACK) << 6 | !!(b & READY_BUTTON_START) << 7 | !!(b & READY_BUTTON_L3) << 8 |
                           !!(b & READY_BUTTON_R3) << 9;
        if (pad->model->layout == SIM_COMBINED) {
            for (int i = 0; i < 4; i++) put16(out + 2 * i, axis16(axis[i]));
            put16(out + 8, axis16(pose->trigger[0] - pose->trigger[1]));
            put16(out + 10, (int)(buttons | (hat(b) == 8 ? 0u : hat(b) + 1u) << 10));
            return 12;
        }
        out[0] = 0x01;
        for (int i = 0; i < 4; i++) put16(out + 1 + 2 * i, axis16(axis[i]));
        out[9] = lt; out[10] = rt;
        buttons |= !!(b & READY_BUTTON_GUIDE) << 10;
        put16(out + 11, (int)((hat(b) == 8 ? 15u : hat(b)) | buttons << 4));
        return 13;
    }
    }
    return 0;
}

/* One report and the time of the script moves on. */
static size_t step(sim_pad *pad, uint8_t *out) {
    advance(pad);
    size_t size = encode(pad, out);
    pad->index++;
    pad->now += 1000.0 / pad->rate;
    return size;
}

/* ---- Spec ---- */

static bool parse_pad(sim_pad *pad, char *text) {
    memset(pad, 0, sizeof(*pad));
    char *rest = text, *model = strsep(&rest, ",");
    for (size_t i = 0; i < sizeof(models) / sizeof(*models); i++) if (!strcmp(model, models[i].name)) pad->model = &models[i];
    if (!pad->model) return false;
    pad->seed = 1;
    pad->rate = pad->model->rate;
    pad->noise = 0.6f;
    pad->wear = -1;
    pad->center[0] = 0.025f; pad->center[1] = -0.016f;
    strlcpy(pad->script_name, "idle", sizeof(pad->script_name));
    for (char *option; (option = strsep(&rest, ","));) {
        char *value = strchr(option, '=');
        if (!value) return false;
        *value++ = 0;
        if (!strcmp(option, "script")) strlcpy(pad->script_name, value, sizeof(pad->script_name));
        else if (!strcmp(option, "seed")) pad->seed = strtoull(value, NULL, 0);
        else if (!strcmp(option, "rate")) pad->rate = strtof(value, NULL);
        else if (!strcmp(option, "wear")) pad->wear = strtof(value, NULL);
        else if (!strcmp(option, "noise")) pad->noise = strtof(value, NULL);
        else if (!strcmp(option, "limit")) pad->limit = (uint32_t)strtoul(value, NULL, 0);
        else if (!strcmp(option, "serial")) pad->serial = atoi(value);
        else if (!strcmp(option, "mute")) pad->mute = atoi(value) != 0;
        else if (!strcmp(option, "changes")) pad->changes = atoi(value) != 0;
        else if (!strcmp(option, "center")) { if (sscanf(value, "%f:%f", &pad->center[0], &pad->center[1]) != 2) return false; }
        else return false;
    }
    if (!(pad->rate >= 1 && pad->rate <= 8000) || !(pad->noise >= 0 && pad->noise <= 32) || !(pad->wear <= 1) ||
        !(fabsf(pad->center[0]) < 0.5f && fabsf(pad->center[1]) < 0.5f)) return false;
    if (pad->wear < 0) pad->wear = strcmp(pad->script_name, "worn") ? 0 : 1;
    if (!load_script(&pad->script, pad->script_name)) return false;
    restart(pad);
    return true;
}

bool ready_input_simulator_generate(const char *spec, uint32_t count,
                                    void (*report)(void *, uint32_t, const uint8_t *, size_t), void *context) {
    char text[1024];
    sim_pad pad;
    if (!spec || strlcpy(text, spec, sizeof(text)) >= sizeof(text) || !parse_pad(&pad, text)) return false;
    pad.full = true;                     /* as after the first exchanges with the host */
    uint8_t data[96];
    for (uint32_t i = 0; i < count; i++) { size_t size = step(&pad, data); report(context, i, data, size); }
    free(pad.script.list);
    return true;
}

/* ---- Live ---- */

typedef struct {
    ready_input_simulator *owner;
    int number;
    sim_pad pad;                         /* simulator thread, under the lock when the script changes */
    uint64_t deadline;
    double   delay;                      /* the part of the deadline that is jitter */
    pthread_mutex_t lock;
    _Atomic uint64_t controller;
    _Atomic bool full;
    ready_simulated_output output;
    ready_simulated_input input;
    uint8_t  last[96];                   /* option "changes" */
    size_t   last_size;
} sim_live;

static void pad_address(const sim_live *live, uint8_t out[6]) {
    int number = live->pad.serial ? 100 + live->pad.serial : live->number;
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)(0x10 + number * 7 + i);
}

struct ready_input_simulator {
    ready_input_service *service;
    int count;
    sim_live *pads;
    pthread_t thread;
    _Atomic bool stopping;
};

static size_t feature(void *context, uint8_t id, uint8_t *data, size_t size) {
    sim_live *live = context;
    const sim_model *model = live->pad.model;
    bool bluetooth = model->transport == BT, sense5 = model->layout == SIM_DUALSENSE;
    if ((!sense5 && model->layout != SIM_DUALSHOCK4) || live->pad.mute) return 0;
    uint8_t r[64] = { id };
    size_t length = 0;
    if (id == (sense5 || bluetooth ? 0x05 : 0x02)) {
        bool grouped = !sense5 && bluetooth;
        for (int i = 0; i < 3; i++) {
            put16(r + 1 + 2 * i, (i - 1) * 3);       /* bias */
            /* 540 degrees/s up and down, GYRO_UNITS for each */
            put16(r + (grouped ? 7 + 2 * i : 7 + 4 * i), 540 * GYRO_UNITS + (i - 1) * 3);
            put16(r + (grouped ? 13 + 2 * i : 9 + 4 * i), -540 * GYRO_UNITS + (i - 1) * 3);
            put16(r + 23 + 4 * i, 8192 + accel_offset[i]);
            put16(r + 25 + 4 * i, -8192 + accel_offset[i]);
        }
        put16(r + 19, 540); put16(r + 21, 540);
        length = id == 0x02 ? 37 : 41;
        atomic_store(&live->full, true);             /* this read is also the switch to full reports */
    } else if (id == (sense5 ? 0x09 : 0x12)) {
        uint8_t address[6];
        pad_address(live, address);
        for (int i = 0; i < 6; i++) r[1 + i] = address[5 - i];
        length = sense5 ? 20 : 16;
    } else if (sense5 && id == 0x20) {
        put16(r + 44, 0x0230);
        length = 64;
    }
    if (!length || length > size) return 0;
    if (bluetooth) ready_put32(r + length - 4, ready_crc32(READY_CRC_FEATURE, r, length - 4));
    memcpy(data, r, length);
    return length;
}

static uint16_t widen(uint8_t v, unsigned full) { return (uint16_t)((v > full ? full : v) * 65535u / full); }

static bool understand(const sim_model *model, const uint8_t *d, size_t size, ready_simulated_output *o) {
    struct ready_input_feedback *f = &o->feedback;
    bool bluetooth = model->transport == BT;
    if (model->layout == SIM_DUALSENSE) {
        if (bluetooth ? size != 78 || d[0] != 0x31 || d[2] != 0x10 || ready_crc32(READY_CRC_OUTPUT, d, 74) != ready_le32(d + 74)
                      : size != 48 || d[0] != 0x02) return false;
        const uint8_t *p = d + (bluetooth ? 3 : 1);
        if (p[0] & 0x02 && (p[0] & 0x01 || p[38] & 0x04)) {
            f->high_motor = widen(p[2], 255); f->low_motor = widen(p[3], 255); f->valid |= READY_FEEDBACK_RUMBLE;
        }
        if (p[0] & 0x04) { memcpy(f->right_trigger, p + 10, 11); f->valid |= READY_FEEDBACK_RIGHT_TRIGGER; }
        if (p[0] & 0x08) { memcpy(f->left_trigger, p + 21, 11); f->valid |= READY_FEEDBACK_LEFT_TRIGGER; }
        if (p[1] & 0x04) { f->red = p[44]; f->green = p[45]; f->blue = p[46]; f->valid |= READY_FEEDBACK_LIGHTBAR; }
        if (p[1] & 0x10) { f->player_leds = p[43]; f->valid |= READY_FEEDBACK_PLAYER_LEDS; }
        if (p[1] & 0x01) { f->mute_led = p[8]; f->valid |= READY_FEEDBACK_MUTE_LED; }
        return true;
    }
    if (model->layout == SIM_DUALSHOCK4) {
        if (bluetooth ? size != 78 || d[0] != 0x11 || (d[1] & 0xc0) != 0xc0 || ready_crc32(READY_CRC_OUTPUT, d, 74) != ready_le32(d + 74)
                      : size != 32 || d[0] != 0x05) return false;
        const uint8_t *p = d + (bluetooth ? 3 : 1);
        if (bluetooth) o->poll_interval = d[1] & 0x3f;
        if (p[0] & 1) { f->high_motor = widen(p[3], 255); f->low_motor = widen(p[4], 255); f->valid |= READY_FEEDBACK_RUMBLE; }
        if (p[0] & 2) { f->red = p[5]; f->green = p[6]; f->blue = p[7]; f->valid |= READY_FEEDBACK_LIGHTBAR; }
        return true;
    }
    if (model->layout == SIM_SWITCH) {
        if (size != (bluetooth ? 49u : 64u) || (d[0] != 0x01 && d[0] != 0x10)) return false;
        for (int side = 0; side < 2; side++) {
            const uint8_t *p = d + 2 + 4 * side;
            int high = p[1] >> 1, low = (p[3] - 0x40) * 2 + (p[2] >> 7);
            if (p[0] != 0 || !(p[1] & 1) || (p[2] & 0x7f) != 0x40 || high > 100 || low < 0 || low > 100) return false;
            /* Not a linear scale: kept as steps of 1 in 100. */
            f->high_motor = widen((uint8_t)high, 100); f->low_motor = widen((uint8_t)low, 100);
        }
        f->valid |= READY_FEEDBACK_RUMBLE;
        if (d[0] == 0x01 && d[10] == 0x30) { f->player_leds = d[11]; f->valid |= READY_FEEDBACK_PLAYER_LEDS; }
        return true;
    }
    if (model->layout == SIM_XBOX_BT) {
        if (size != 9 || d[0] != 0x03 || d[2] > 100 || d[3] > 100 || d[4] > 100 || d[5] > 100) return false;
        if (d[1] & 0x0c) { f->left_trigger_motor = widen(d[2], 100); f->right_trigger_motor = widen(d[3], 100); f->valid |= READY_FEEDBACK_TRIGGER_RUMBLE; }
        if (d[1] & 0x03) { f->low_motor = widen(d[4], 100); f->high_motor = widen(d[5], 100); f->valid |= READY_FEEDBACK_RUMBLE; }
        return true;
    }
    return false;
}

/* Answers of the Switch pad, from its own protocol notes. Lock held; 0 = none. */
static size_t switch_answer(sim_live *live, const uint8_t *d, uint8_t *r) {
    memset(r, 0, 64);
    if (d[0] == 0x80) {
        if (d[1] == 0x04) return 0;
        r[0] = 0x81; r[1] = d[1];
        if (d[1] == 0x01) { r[3] = 3; pad_address(live, r + 4); }
        return 64;
    }
    if (d[0] != 0x01) return 0;
    float axis[4];
    sense(&live->pad, axis);
    r[0] = 0x21;
    switch_state(&live->pad, axis, live->pad.sequence, r);
    r[13] = 0x80; r[14] = d[10];
    if (d[10] == 0x02) {
        r[13] = 0x82; r[15] = 4; r[16] = 0x21; r[17] = 3; r[18] = 2;
        pad_address(live, r + 19);
    } else if (d[10] == 0x10) {
        uint8_t memory[0x40];
        unsigned address = d[11] | (unsigned)d[12] << 8;
        memset(memory, 0xff, sizeof(memory));            /* no calibration by the user */
        if (address == 0x603d) {
            for (int i = 0; i < 3; i++) { pack12(memory + 3 * i, switch_stick[0][i]); pack12(memory + 9 + 3 * ((i + 2) % 3), switch_stick[1][i]); }
        } else if (address == 0x6020) {
            for (int i = 0; i < 3; i++) {
                put16(memory + 2 * i, 0); put16(memory + 6 + 2 * i, 16384);
                put16(memory + 12 + 2 * i, (i - 1) * 7); put16(memory + 18 + 2 * i, 13371 + (i - 1) * 7);
            }
        }
        r[13] = 0x90;
        memcpy(r + 15, d + 11, 5);
        memcpy(r + 20, memory, d[15] < 0x1d ? d[15] : 0x1d);
    } else if (d[10] == 0x03 && d[11] == 0x30) atomic_store(&live->full, true);
    return 64;
}

static int output(void *context, const uint8_t *data, size_t size) {
    sim_live *live = context;
    if (live->pad.model->layout == SIM_SWITCH && size >= 49 && (data[0] == 0x80 || (data[0] == 0x01 && data[10] != 0x30))) {
        uint8_t answer[64];
        if (live->pad.mute) return 0;
        pthread_mutex_lock(&live->lock);
        size_t length = switch_answer(live, data, answer);
        pthread_mutex_unlock(&live->lock);
        if (length) ready_input_service_synthetic_report(live->owner->service, atomic_load(&live->controller), answer, length, 0);
        return 0;
    }
    pthread_mutex_lock(&live->lock);
    ready_simulated_output *o = &live->output;
    o->reports++;
    o->time = mach_absolute_time();
    o->size = size < sizeof(o->bytes) ? size : sizeof(o->bytes);
    memcpy(o->bytes, data, o->size);
    if (!understand(live->pad.model, data, size, o)) o->corrupt++;
    pthread_mutex_unlock(&live->lock);
    return 0;
}

static void identified(void *context, uint64_t controller) { atomic_store(&((sim_live *)context)->controller, controller); }

static const ready_device_operations operations = { feature, output, identified };

static void connect(sim_live *live) {
    char key[64];
    if (live->pad.serial) snprintf(key, sizeof(key), "serial-%d", live->pad.serial);
    else snprintf(key, sizeof(key), "%s-%d", live->pad.model->name, live->number);
    atomic_store(&live->full, false);
    atomic_store(&live->controller, ready_synthetic_add(live->owner->service, live->pad.model->vendor, live->pad.model->product,
                 live->pad.model->transport, live->pad.model->descriptor, live->pad.model->descriptor_size,
                 /* A Switch pad tells its address only when asked. */
                 live->pad.model->layout == SIM_SWITCH ? NULL : key, &operations, live));
}
static void disconnect(sim_live *live) {
    uint64_t controller = atomic_exchange(&live->controller, 0);
    if (controller) ready_input_service_synthetic_remove(live->owner->service, controller);
}

static void *simulator_main(void *context) {
    ready_input_simulator *simulator = context;
    pthread_setname_np("ready.input.simulator");
    ready_thread_realtime();
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    double ticks_per_ms = 1e6 * base.denom / base.numer;
    while (!atomic_load(&simulator->stopping)) {
        sim_live *live = &simulator->pads[0];
        for (int i = 1; i < simulator->count; i++) if (simulator->pads[i].deadline < live->deadline) live = &simulator->pads[i];
        uint64_t now = mach_absolute_time();
        if (live->deadline > now) {
            /* Short sleeps, so that stopping does not wait for a slow pad. */
            uint64_t most = now + (uint64_t)(20 * ticks_per_ms);
            mach_wait_until(live->deadline < most ? live->deadline : most);
            if (live->deadline > most) continue;
        }
        uint8_t data[96];
        pthread_mutex_lock(&live->lock);
        sim_pad *pad = &live->pad;
        pad->full = atomic_load(&live->full);
        bool ended = pad->limit && pad->index >= pad->limit;
        double interval = 1000.0 / pad->rate * ticks_per_ms;
        /* Bluetooth packets wait for a slot of the radio: late by a random part of the interval, never early. */
        double late = (noise(pad, pad->index + 1, 20) + 1) / 2 * pad->model->jitter * interval;
        size_t size = ended ? 0 : step(pad, data);
        bool present = pad->pose.connected || pad->model->product == 0x0ba0;
        memcpy(live->input.stick, pad->pose.stick, sizeof(live->input.stick));
        live->input.buttons = pad->pose.buttons;
        if (present && size) live->input.sent++;
        pthread_mutex_unlock(&live->lock);

        uint64_t controller = atomic_load(&live->controller);
        if (present && !controller) { connect(live); controller = atomic_load(&live->controller); }
        else if (!present && controller) { disconnect(live); controller = 0; }
        if (size && pad->changes) {
            if (size == live->last_size && !memcmp(data, live->last, size)) size = 0;
            else { memcpy(live->last, data, size); live->last_size = size; }
        }
        if (controller && size) ready_input_service_synthetic_report(simulator->service, controller, data, size, mach_absolute_time());

        /* The nominal clock does not drift with the jitter. */
        double nominal = (double)live->deadline - live->delay + interval;
        live->delay = late;
        live->deadline = (uint64_t)(nominal + late);
        if (live->deadline + (uint64_t)(50 * ticks_per_ms) < mach_absolute_time()) { live->deadline = mach_absolute_time(); live->delay = 0; }
        if (ended) live->deadline = mach_absolute_time() + (uint64_t)(20 * ticks_per_ms);
    }
    for (int i = 0; i < simulator->count; i++) disconnect(&simulator->pads[i]);
    return NULL;
}

ready_input_simulator *ready_input_simulator_start(ready_input_service *service, const char *spec) {
    if (!service || !spec || !*spec) { errno = EINVAL; return NULL; }
    char *text = strdup(spec), *rest = text;
    ready_input_simulator *simulator = calloc(1, sizeof(*simulator));
    sim_live *pads = calloc(READY_DEVICES, sizeof(*pads));
    bool valid = text && simulator && pads;
    int count = 0;
    for (char *one; valid && (one = strsep(&rest, ";"));) {
        if (!*one) continue;
        if (count == READY_DEVICES || !parse_pad(&pads[count].pad, one)) { valid = false; break; }
        count++;
    }
    free(text);
    if (!valid || !count) {
        for (int i = 0; pads && i < count; i++) free(pads[i].pad.script.list);
        free(pads);
        free(simulator);
        errno = EINVAL;
        return NULL;
    }
    simulator->service = service;
    simulator->count = count;
    simulator->pads = pads;
    for (int i = 0; i < count; i++) {
        pads[i].owner = simulator;
        pads[i].number = i + 1;
        pads[i].deadline = mach_absolute_time();
        pthread_mutex_init(&pads[i].lock, NULL);
        connect(&pads[i]);                           /* in order, so that the first takes slot 0 */
    }
    if (pthread_create(&simulator->thread, NULL, simulator_main, simulator)) {
        for (int i = 0; i < count; i++) { disconnect(&pads[i]); free(pads[i].pad.script.list); }
        free(pads);
        free(simulator);
        errno = EAGAIN;
        return NULL;
    }
    return simulator;
}

void ready_input_simulator_stop(ready_input_simulator *simulator) {
    if (!simulator) return;
    atomic_store(&simulator->stopping, true);
    pthread_join(simulator->thread, NULL);
    for (int i = 0; i < simulator->count; i++) {
        pthread_mutex_destroy(&simulator->pads[i].lock);
        free(simulator->pads[i].pad.script.list);
    }
    free(simulator->pads);
    free(simulator);
}

int ready_input_simulator_count(const ready_input_simulator *simulator) { return simulator->count; }

uint64_t ready_input_simulator_controller(ready_input_simulator *simulator, int index) {
    return index >= 0 && index < simulator->count ? atomic_load(&simulator->pads[index].controller) : 0;
}

bool ready_input_simulator_script(ready_input_simulator *simulator, int index, const char *name) {
    sim_script script;
    if (index < 0 || index >= simulator->count || !load_script(&script, name)) return false;
    sim_live *live = &simulator->pads[index];
    pthread_mutex_lock(&live->lock);
    free(live->pad.script.list);
    live->pad.script = script;
    restart(&live->pad);
    pthread_mutex_unlock(&live->lock);
    return true;
}

bool ready_input_simulator_output(ready_input_simulator *simulator, int index, ready_simulated_output *out) {
    if (index < 0 || index >= simulator->count) return false;
    pthread_mutex_lock(&simulator->pads[index].lock);
    *out = simulator->pads[index].output;
    pthread_mutex_unlock(&simulator->pads[index].lock);
    return true;
}

bool ready_input_simulator_input(ready_input_simulator *simulator, int index, ready_simulated_input *input) {
    if (index < 0 || index >= simulator->count) return false;
    pthread_mutex_lock(&simulator->pads[index].lock);
    *input = simulator->pads[index].input;
    pthread_mutex_unlock(&simulator->pads[index].lock);
    return true;
}
