/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Ready's controller service: opens the physical controllers (shared with macOS,
 * or exclusively: see ready_controller_mode), processes every report on one real-time thread and publishes it on the bus of
 * ready_input_protocol.h. It lives in the launcher process, one instance.
 *
 * Every function may be called from any thread. Callbacks arrive on a service
 * thread that is never the HID thread.
 */
#ifndef READY_INPUT_SERVICE_H
#define READY_INPUT_SERVICE_H

#include "ready_input_protocol.h"
#include "ready_input_stick.h"
#include "ready_input_usb.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { READY_FAMILY_GENERIC, READY_FAMILY_DUALSENSE, READY_FAMILY_DUALSHOCK4, READY_FAMILY_XBOX } ready_controller_family;
typedef enum { READY_TRANSPORT_USB, READY_TRANSPORT_BLUETOOTH, READY_TRANSPORT_OTHER } ready_controller_transport;

typedef enum {
    READY_ACCESS_EXCLUSIVE, /* seized: no other process receives its reports */
    READY_ACCESS_SHARED,    /* open, but the system refused exclusivity */
    READY_ACCESS_DENIED,    /* not readable: see ready_controller_info.error */
} ready_controller_access;

/* How a pad is read, decided by ready_input_mode_for. */
typedef enum {
    READY_MODE_SHARED, /* raw reports beside macOS: its driver, the pad's audio and native rate stay */
    READY_MODE_HID,    /* HID seize: no other process receives the reports */
    READY_MODE_USB,    /* the root helper holds the whole USB device: 1000 Hz, no pad audio (ready_input_usb.h) */
} ready_controller_mode;

/* Shared without exclusive access. With it, the Sony pads of ready_pad_capturable on
 * USB go to the helper when it is there (`usb_available`), every other pad is seized. */
ready_controller_mode ready_input_mode_for(bool exclusive, uint16_t vendor, uint16_t product,
                                           ready_controller_transport transport, bool usb_available);

typedef struct {
    uint64_t id;                 /* stable while connected */
    char     key[64];            /* stable across connections: serial or location, for saved settings */
    char     name[96];
    uint16_t vendor, product;
    ready_controller_family    family;
    ready_controller_transport transport;
    ready_controller_access    access;
    bool     confirmed;          /* with exclusive access: the kernel lists us as the one exclusive client */
    int      error;              /* IOReturn behind a shared or denied access */
    ready_controller_mode mode;  /* how it is read now */
    char     fallback[128];      /* why a pad meant for READY_MODE_USB is seized through HID; empty otherwise */
    int      pad;                /* bus slot 0-3, -1 none */
    uint32_t capabilities;       /* enum ready_input_capability */
    uint8_t  battery, charging;  /* percent, 255 unknown */
    float    report_rate;        /* measured Hz */
    int      axis_bits;          /* stick resolution */
} ready_controller_info;

/* Everything a profile decides. Both sticks have the full mapper settings. */
typedef struct {
    uint32_t identity;                /* enum ready_input_identity */
    bool     raw;                     /* skip calibration and dead zones, as the mapper's raw mode */
    ready_stick_settings left, right;
    float    trigger_deadzone[2];     /* 0-1 of the travel, left and right; default 0 */
    float    trigger_range[2];        /* travel that counts as fully pressed, default 1 */
    /* remap[i] = bus button bit index that physical button i drives, 255 = none. Default identity. */
    uint8_t  remap[32];
    float    rumble;                  /* 0-1, default 1 */
    bool     adaptive_triggers, lightbar_from_game, motion, touchpad;
    uint8_t  lightbar[3];             /* colour when the game sets none */
} ready_controller_config;

void ready_controller_config_default(ready_controller_config *config);

typedef struct {
    uint32_t count;
    /* Microseconds. HID: report timestamp -> callback. Process: callback -> published.
     * Consume: published -> read by the game (winebus or xinput). */
    float hid_average, hid_peak, process_average, process_peak, consume_average, consume_peak;
    float interval_average, interval_peak, report_rate;
} ready_controller_latency;

typedef enum {
    READY_EVENT_CONTROLLERS,  /* connected, disconnected, access or slot changed */
    READY_EVENT_INPUT,        /* navigation input, only while ready_input_service_set_interface(true) */
    READY_EVENT_SETTINGS,     /* auto-expand learned a new range: export and save */
} ready_service_event;

typedef struct ready_input_service ready_input_service;
typedef void (*ready_input_callback)(void *context, ready_service_event event, uint64_t controller,
                                     const struct ready_input_state *state);

/* bus_path: where to create the bus; NULL picks a private shared memory name.
 * Returns NULL and sets errno when the bus or the threads cannot be created. */
ready_input_service *ready_input_service_start(const char *bus_path, ready_input_callback callback, void *context);
/* For software fixtures. Everything runs as usual, the periodic checks included, without
 * discovering or opening physical HID devices. */
ready_input_service *ready_input_service_start_isolated(const char *bus_path, ready_input_callback callback, void *context);
typedef struct {
    bool exclusive;                 /* first value of ready_input_service_set_exclusive (true for the two above) */
    bool isolated;                  /* as ready_input_service_start_isolated */
    const ready_usb_provider *usb;  /* copied; NULL: Sony pads on USB are seized like the others */
} ready_input_options;
ready_input_service *ready_input_service_start_with(const char *bus_path, ready_input_callback callback, void *context,
                                                    const ready_input_options *options);
void ready_input_service_stop(ready_input_service *service);
/* Value for READY_INPUT_BUS_ENV in a game's environment. Owned by the service. */
const char *ready_input_service_bus(const ready_input_service *service);

int  ready_input_service_controllers(ready_input_service *service, ready_controller_info *infos, int capacity);
bool ready_input_service_latest(ready_input_service *service, uint64_t controller,
                                struct ready_input_state *processed, float raw[4] /* 0-255 lx ly rx ry */);
void ready_input_service_configure(ready_input_service *service, uint64_t controller, const ready_controller_config *config);
bool ready_input_service_configuration(ready_input_service *service, uint64_t controller, ready_controller_config *config);
/* Moves a controller to a slot, swapping with whoever holds it. */
bool ready_input_service_assign(ready_input_service *service, uint64_t controller, int pad);

/* true: Ready's interface receives input and games read neutral pads.
 * false: games receive input; only the Guide button still reaches the interface. */
void ready_input_service_set_interface(ready_input_service *service, bool active);
/* Off reads every controller beside macOS (READY_MODE_SHARED); on takes them again,
 * through the helper or HID as ready_input_mode_for says. The game sees no
 * disconnection and each pad keeps its id and key. Turning it on tries the helper
 * again for pads that fell back to HID. */
void ready_input_service_set_exclusive(ready_input_service *service, bool exclusive);

void ready_input_service_feedback(ready_input_service *service, uint64_t controller, const struct ready_input_feedback *feedback);
/* Forgets what games asked of every pad. A game that crashed cannot take its
 * rumble back, and the next one would inherit it. */
void ready_input_service_clear_feedback(ready_input_service *service);
void ready_input_service_latency(ready_input_service *service, uint64_t controller, ready_controller_latency *latency);
void ready_input_service_latency_reset(ready_input_service *service, uint64_t controller);

/* Calibration, forwarded to the HID thread. stick: 0 left, 1 right. */
void ready_input_service_capture_begin(ready_input_service *service, uint64_t controller, int stick, ready_capture_step step);
bool ready_input_service_capture_snapshot(ready_input_service *service, uint64_t controller, int stick, ready_capture_snapshot *snapshot);
bool ready_input_service_capture_center_session(ready_input_service *service, uint64_t controller, int stick);
bool ready_input_service_capture_finish(ready_input_service *service, uint64_t controller, int stick, ready_flick_result *flick);
void ready_input_service_capture_cancel(ready_input_service *service, uint64_t controller, int stick);

/* Test input without hardware: a synthetic controller fed report by report with
 * the bytes a real one sends. Same path as a physical device after IOKit. */
uint64_t ready_input_service_synthetic_add(ready_input_service *service, uint16_t vendor, uint16_t product,
                                           ready_controller_transport transport, const uint8_t *descriptor, size_t descriptor_size);
bool ready_input_service_synthetic_report(ready_input_service *service, uint64_t controller, const uint8_t *report, size_t size, uint64_t time);
void ready_input_service_synthetic_remove(ready_input_service *service, uint64_t controller);

#ifdef __cplusplus
}
#endif
#endif
