/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Threads of the controller service:
 *  - HID: real-time, one run loop. Report in, state out on the bus. It owns the
 *    decoders, the sticks, the slots and every store to the bus. In the report
 *    path it takes no lock and allocates nothing.
 *  - control: finds, opens and closes devices (slow calls).
 *  - output: rumble, lights and trigger effects, at most one report in flight.
 *  - events: the launcher's callback.
 * Other threads reach the HID thread with ready_hid_call, which runs between
 * two reports.
 */
#ifndef READY_SERVICE_PRIVATE_H
#define READY_SERVICE_PRIVATE_H

#include "ready_reports.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/hid/IOHIDLibObsolete.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#define READY_DEVICES        16
#define READY_REPORT_SIZE    512
#define READY_SYNTHETIC_RING 256u
#define READY_EVENT_RING     256u

/* How the service talks back to a device. The simulator implements it too. */
typedef struct {
    /* Fills `data`, report ID first. Returns the size, 0 on failure. */
    size_t (*feature)(void *context, uint8_t id, uint8_t *data, size_t size);
    int    (*output)(void *context, const uint8_t *data, size_t size); /* IOReturn */
    /* Before anything else: the identifier for ready_input_service_synthetic_report,
     * so that a pad can answer while it is being added. May be NULL. */
    void   (*identified)(void *context, uint64_t controller);
} ready_device_operations;

/* Answers to the commands of the Switch protocol, from the HID thread to the one
 * that waits for them. */
#define READY_REPLIES 8u
typedef struct {
    _Atomic uint32_t head, waiting;
    struct { uint8_t size, data[64]; } ring[READY_REPLIES];
} ready_replies;

/* How a physical device is open. macOS puts a plug-in of the GameController
 * framework (GCHIDLib) behind IOHIDDevice for the pads it supports. If the kernel
 * does not show our request for exclusive access after opening that way, the
 * legacy interface of IOHIDLibObsolete.h is used: its plug-in type always belongs
 * to the kernel-backed IOHIDLib. READY_PATH_USB: the root helper holds the whole
 * USB device of a Sony pad and passes its reports through shared memory (ready_usb.c). */
typedef enum { READY_PATH_NONE, READY_PATH_DEVICE, READY_PATH_LEGACY, READY_PATH_USB } ready_hid_path;

typedef struct ready_usb_link ready_usb_link;

/* What the kernel says about the clients of a device (registry, DebugState). */
typedef struct {
    bool known;            /* the property is there */
    bool ours_open, ours_exclusive, ours_silenced;
    int  others, others_silenced;
} ready_hid_clients;

typedef struct {
    ready_hid_path path;
    io_service_t   service;
    IOHIDDeviceRef device;
    IOCFPlugInInterface **plugin;
    IOHIDDeviceInterface122 **legacy;
    CFRunLoopSourceRef legacy_source;
    IOOptionBits options;
    ready_usb_link *usb;              /* READY_PATH_USB */
} ready_hid_link;

/* Words copied with a sequence: one writer, any reader in this process. */
typedef struct {
    _Atomic uint32_t sequence;
    _Atomic uint64_t words[10]; /* ready_input_state, then raw[4] as floats */
} ready_latest;

typedef struct {
    _Atomic uint64_t count, hid_sum, hid_peak, process_sum, process_peak;
    _Atomic uint64_t interval_count, interval_sum, interval_peak;
    _Atomic uint64_t consume_count, consume_sum, consume_peak;
    _Atomic uint64_t rate_bits;       /* float, Hz */
} ready_statistics;

typedef struct { uint16_t size; uint64_t time; uint8_t data[READY_REPORT_SIZE]; } ready_synthetic_report;

typedef struct {
    pthread_mutex_t producers;
    _Atomic uint32_t head, tail;
    ready_synthetic_report ring[READY_SYNTHETIC_RING];
} ready_synthetic;

typedef struct ready_device {
    struct ready_input_service *service;
    /* `id` names the controller, `link` this way to reach it: the same pad on USB
     * and on Bluetooth is one controller, and the id follows the link in use. */
    uint64_t id, link_id;             /* id under service->lock */
    char     key[64], name[96];
    bool     unique_key;              /* made from the pad's own address */
    uint16_t vendor, product;
    _Atomic int references;

    /* Hardware, or NULL for a synthetic controller. */
    ready_hid_link link;
    uint64_t entry;                   /* registry entry ID, 0 synthetic */
    uint32_t location;                /* kIOHIDLocationIDKey, read before the link opens */
    char     serial[128];             /* kIOHIDSerialNumberKey, likewise */
    bool     scheduled;               /* HID thread only */
    const ready_device_operations *operations;
    void    *operations_context;
    ready_synthetic *synthetic;
    pthread_mutex_t io;               /* output and feature calls against close */

    /* Guarded by service->lock. */
    ready_controller_access access;
    bool confirmed;                   /* the kernel lists us as the exclusive client */
    int      error;
    ready_controller_mode mode;
    char     fallback[128];           /* why the USB path was not taken or was lost */
    bool     standby;                 /* another link of the same pad is in use */
    ready_controller_config config;   /* last one asked */
    struct ready_input_feedback local_feedback;

    /* Set once before the HID thread sees the device. */
    ready_decoder decoder;            /* then HID thread only */

    /* Topology held. */
    bool     given_up;                /* denied because its reports make no sense */
    bool     usb_refused;             /* the helper failed: HID until exclusive access is asked again */
    bool     entry_gone;              /* `entry` went away with the USB capture, not with the pad */
    bool     awaiting;                /* USB given back, macOS's HID entry not there yet: no link */
    uint64_t awaiting_since;
    bool     handshake_failed;
    uint64_t handshake_time;

    /* HID thread only. */
    ready_stick *sticks[2];
    ready_controller_config active;
    bool     identity_remap, capturing[2];
    uint32_t held;                    /* pressed while the interface closed: hidden from games */
    uint32_t interface_buttons;
    int16_t  interface_axes[4];
    /* A filter goes on moving after the last report of a pad that reports only
     * changes: a timer repeats that report until the output rests. */
    bool     filtered, moving, timer_set;
    float    output[4];
    CFRunLoopTimerRef timer;
    float    usual_interval;          /* mach ticks between reports while it moves */
    uint64_t last_time;
    /* The previous sample the sticks processed: its report time, the pad's own sensor
     * clock (microseconds, 0 when the pad has none) and when it was processed. */
    uint64_t stick_arrival, stick_time;
    uint32_t stick_sensor;
    uint32_t window_count; uint64_t window_start;
    uint32_t consumed_seen;
    struct ready_input_state state;
    uint8_t  buffer[READY_REPORT_SIZE];

    /* Written by the HID thread, read anywhere. */
    _Atomic int pad;                  /* -1 none */
    _Atomic bool ready;               /* attached to the HID thread */
    _Atomic bool absent;              /* adapter with no controller */
    _Atomic bool quiet;               /* being released: no more output */
    _Atomic bool settings_changed;
    _Atomic bool handshaking;         /* reports are only answers for now */
    _Atomic bool decoded;             /* at least one report made sense */
    _Atomic uint32_t undecoded;       /* those before it that did not */
    _Atomic uint64_t undecoded_since;
    _Atomic bool forget;              /* the pad may have lost what was sent to it */
    ready_replies replies;
    _Atomic uint32_t battery;         /* percent | charging << 8 */
    _Atomic uint64_t corrupt;
    ready_latest latest;
    ready_statistics statistics;

    /* Output thread only. */
    ready_output_state output_state;
    struct ready_input_feedback sent;
    bool     sent_valid;
    uint64_t sent_time, retry_time;
    uint32_t retry_ms;
    uint32_t watched_consumed, watched_head, watched_feedback;
    uint64_t watched_time;
    bool     watched_stale;
} ready_device;

typedef struct ready_call {
    struct ready_call *next;
    void (*function)(void *);
    void *argument;
    dispatch_semaphore_t done;
} ready_call;

typedef struct { uint64_t controller; struct ready_input_state state; } ready_event;

struct ready_input_service {
    struct ready_input_bus *bus;
    char bus_path[1024];
    int  bus_lock;                    /* open file that holds the lock, -1 */
    ready_input_callback callback;
    void *context;

    _Atomic bool stopping, control_stopping, interface_active, exclusive;
    _Atomic bool retry_all;           /* exclusive changed: the control thread looks at every pad */
    _Atomic bool usb_check;           /* a USB link stopped: the control thread finds out why */
    bool has_usb;                     /* set before the threads start */
    ready_usb_provider usb;
    pthread_mutex_t topology;         /* one attach, detach, assign or reopen at a time */
    pthread_mutex_t lock;             /* short: device list and configurations */
    ready_device *devices[READY_DEVICES];
    uint64_t next_id;
    struct { char key[64]; ready_controller_config config; } saved[READY_DEVICES];
    unsigned saved_next;

    pthread_t hid_thread, control_thread, output_thread, event_thread;
    CFRunLoopRef hid_loop, control_loop;
    CFRunLoopSourceRef hid_source, control_source;
    _Atomic(ready_call *) calls;
    ready_device *hid_devices[READY_DEVICES]; /* HID thread only */

    _Atomic uint32_t event_word, event_waiters;
    _Atomic bool controllers_changed, events_lost;
    _Atomic uint32_t event_head, event_tail;
    ready_event events[READY_EVENT_RING];

    void *activity;                   /* NSProcessInfo token */
    dispatch_semaphore_t started;
};

/* ready_bus.c */
struct ready_input_bus *ready_bus_create(const char *path, char *name, size_t name_size, int *lock);
void ready_bus_destroy(struct ready_input_bus *bus, const char *name, int lock);
void ready_bus_wake(_Atomic uint32_t *word);          /* waiters in any process */
void ready_wake(_Atomic uint32_t *word);              /* waiters in this one */
/* Waits while *word == value, 0 nanoseconds without limit. May return early. */
void ready_wait(_Atomic uint32_t *word, uint32_t value, uint64_t nanoseconds, bool shared);
void ready_bus_signal(struct ready_input_bus *bus); /* activity, after a topology change */

/* ready_service.c */
bool ready_thread_realtime(void);
void ready_hid_call(ready_input_service *service, void (*function)(void *), void *argument);
void ready_hid_report(ready_device *device, const uint8_t *report, size_t size, uint64_t time);
ready_device *ready_device_create(ready_input_service *service, uint16_t vendor, uint16_t product,
                                  ready_controller_transport transport, const uint8_t *descriptor, size_t size);
void ready_device_release(ready_device *device);
/* These hold the topology lock. */
bool ready_device_attach(ready_device *device);
void ready_device_detach(ready_device *device);
void ready_device_deny(ready_device *device, int error, bool give_up); /* stays in the list, denied */
void ready_device_withdraw(ready_device *device);    /* off the list, to be attached again */
void ready_device_rekey(ready_device *device, const char *key);        /* its address is known now */
void ready_device_appear(ready_device *device);      /* takes a slot, after a handshake */
void ready_device_pause(ready_device *device);       /* everything at rest and no reports: the link can change */
void ready_device_resume(ready_device *device);
void ready_device_set_decoder(ready_device *device, const ready_decoder *from); /* calibration only */
ready_device *ready_device_find(ready_input_service *service, uint64_t id); /* retained */
ready_device *ready_device_find_link(ready_input_service *service, uint64_t link); /* retained */
void ready_event_signal(ready_input_service *service);
void ready_controllers_changed(ready_input_service *service);
/* Same as the public function, with a device that answers. `key` may be NULL. */
uint64_t ready_synthetic_add(ready_input_service *service, uint16_t vendor, uint16_t product,
                             ready_controller_transport transport, const uint8_t *descriptor, size_t size,
                             const char *key, const ready_device_operations *operations, void *context);

/* ready_link.c */
IOReturn ready_link_open(ready_hid_link *link, io_service_t service, bool exclusive, ready_hid_path path,
                         ready_hid_clients *clients);
void ready_link_close(ready_hid_link *link);
/* HID thread, with the buffer and the context that the callback gets. */
void ready_link_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop);
void ready_link_unschedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop);
IOReturn ready_link_output(ready_hid_link *link, const uint8_t *data, size_t size);
size_t ready_link_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size);
ready_hid_clients ready_link_clients(io_service_t service);

/* ready_usb.c: READY_PATH_USB, called by the functions of ready_link.c. */
/* Asks the provider for the device and checks the shared memory. On failure the link
 * stays closed and `reason` says why, for the user. */
IOReturn ready_usb_open(ready_hid_link *link, const ready_usb_provider *provider, uint32_t location,
                        uint16_t vendor, uint16_t product, char *reason, size_t reason_size);
void ready_usb_close(ready_hid_link *link);           /* gives the device back */
void ready_usb_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop);
void ready_usb_unschedule(ready_hid_link *link, CFRunLoopRef loop);
IOReturn ready_usb_output(ready_hid_link *link, const uint8_t *data, size_t size);
size_t ready_usb_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size);
/* READY_PAD_RING_HELD while it works; otherwise why it stopped, with the IOReturn. */
uint32_t ready_usb_state(ready_hid_link *link, int *error);

/* ready_devices.c */
bool ready_devices_start(ready_input_service *service, bool discover);
void ready_devices_stop(ready_input_service *service);
/* Opens the pads, and lists the other game devices on the bus without opening them. */
void ready_devices_add(ready_input_service *service, io_service_t entry);
void ready_devices_open(ready_input_service *service, io_service_t entry, uint16_t vendor, uint16_t product,
                        ready_controller_transport transport, const uint8_t *descriptor, size_t size);
void ready_devices_check(ready_input_service *service); /* releases the pads nobody understands */
void ready_devices_update_awake(ready_input_service *service); /* topology held */
void ready_devices_remove(ready_input_service *service, uint64_t identifier);
/* A pad that gave its USB device back gets the HID entry macOS makes for it again.
 * false: no pad waits for this one. */
bool ready_devices_adopt(ready_input_service *service, io_service_t entry, uint16_t vendor, uint16_t product,
                         ready_controller_transport transport, uint32_t location);
void ready_devices_usb_stopped(ready_input_service *service); /* any thread: a USB link needs a look */
void ready_device_prepare(ready_device *device);     /* calibration and firmware, after attach */

/* ready_switch.c */
typedef struct { bool answered, has_address; uint8_t address[6]; } ready_switch_result;
/* Commands of the Switch protocol: calibration into `decoder`, full reports, rumble. */
ready_switch_result ready_switch_handshake(ready_device *device, ready_decoder *decoder);
void ready_switch_reply(ready_device *device, const uint8_t *report, size_t size); /* HID thread */
IOReturn ready_device_output(ready_device *device, const uint8_t *data, size_t size); /* io held */

/* ready_output.c */
void *ready_output_main(void *service);
void ready_output_wake(ready_input_service *service);
void ready_output_quiet(ready_device *device);       /* everything off, before it is released */


#endif
