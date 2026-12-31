/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Simulated controllers: each one feeds the service the bytes the real one
 * sends (checksums, counters, sensor clock, touch, battery), at its real rate,
 * answers its feature reports and records the output reports it receives.
 *
 * spec: controllers separated by ';', each "model[,option=value...]".
 *   model   dualsense-usb dualsense-bt edge-usb edge-bt ds4-usb ds4-bt ds4-dongle
 *           xbox-bt elite-bt xboxone-bt xbox-usb xbox360-usb
 *           switchpro-usb switchpro-bt
 *           generic generic-1000 generic-xinput generic-combined
 *   script  idle circle flick buttons worn reconnect navigation, or a file path
 *   seed    number, default 1. Same model, script and seed: same bytes.
 *   rate    reports per second, default that of the model
 *   wear    0-1, how far from round the sticks are; default 0, 1 for "worn"
 *   center  x:y rest position of the left stick, -1 to 1 (the right one is mirrored)
 *   noise   steps of an 8-bit axis, default 0.6
 *   limit   stop sending after this many reports
 *   serial  number: controllers with the same one are the same pad on two links
 *   mute    1: never answers a command, as a pad in a mode that the service does not know
 *   changes 1: sends only the reports that differ from the one before, use noise=0
 *
 * Script file, one command per line, '#' starts a comment:
 *   wait MS | press NAME | release NAME | trigger left|right 0-1
 *   stick left|right X Y | move left|right X Y MS | circle left|right RADIUS MS
 *   touch 0|1 X Y | untouch 0|1 | gyro X Y Z (degrees/s) | accel X Y Z (g)
 *   battery PERCENT | charging 0|1 | disconnect | connect | loop
 *   NAME: up down left right start back l1 r1 l3 r3 guide touchpad south east
 *         west north mute share paddle1-4. X to the right, Y up.
 */
#ifndef READY_INPUT_SIMULATOR_H
#define READY_INPUT_SIMULATOR_H

#include "ready_input_service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define READY_INPUT_SIMULATE_ENV "READY_INPUT_SIMULATE"

typedef struct ready_input_simulator ready_input_simulator;

/* NULL and errno EINVAL when the spec cannot be read. */
ready_input_simulator *ready_input_simulator_start(ready_input_service *service, const char *spec);
/* Before ready_input_service_stop. */
void ready_input_simulator_stop(ready_input_simulator *simulator);

int ready_input_simulator_count(const ready_input_simulator *simulator);
/* Identifier in the service, 0 while disconnected. It changes at each connection. */
uint64_t ready_input_simulator_controller(ready_input_simulator *simulator, int index);
/* Starts another script, from its beginning. */
bool ready_input_simulator_script(ready_input_simulator *simulator, int index, const char *script);

typedef struct {
    uint32_t reports;                    /* output reports received */
    uint32_t corrupt;                    /* wrong checksum, size or header */
    uint64_t time;                       /* mach time of the last one */
    size_t   size;
    uint8_t  bytes[96];                  /* the last one, as received */
    struct ready_input_feedback feedback;/* what it asks the pad to do */
    uint8_t  poll_interval;              /* DualShock 4 over Bluetooth */
} ready_simulated_output;

bool ready_input_simulator_output(ready_input_simulator *simulator, int index, ready_simulated_output *output);

typedef struct {
    uint64_t sent;                       /* input reports */
    float    stick[4];                   /* where the player's thumbs are: lx ly rx ry, up positive */
    uint32_t buttons;
} ready_simulated_input;

bool ready_input_simulator_input(ready_input_simulator *simulator, int index, ready_simulated_input *input);

/* The first `count` reports of one controller, without a service or a clock:
 * calls `report` with each. Returns false when the spec cannot be read. */
bool ready_input_simulator_generate(const char *spec, uint32_t count,
                                    void (*report)(void *context, uint32_t index, const uint8_t *data, size_t size), void *context);

#ifdef __cplusplus
}
#endif
#endif
