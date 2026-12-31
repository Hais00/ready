// SPDX-License-Identifier: GPL-3.0-only
/* What happens around the link of a physical pad when it closes, is refused or
 * fails. Built with every source of the service except ready_link.c, whose
 * functions are replaced here: no device is touched. */
#include "ready_service_private.h"

#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition, ...) do { checks++; if (!(condition)) { failures++; \
    printf("FAIL %s:%d %s  ", __func__, __LINE__, #condition); printf("" __VA_ARGS__); printf("\n"); } } while (0)
#define UNTIL(condition, ms) ({ bool ok_ = false; for (int t_ = 0; t_ < (ms) && !(ok_ = (condition)); t_++) usleep(1000); ok_ || (condition); })

/* ---- The link ---- */

static _Atomic int open_result, output_result, outputs, opens;
static _Atomic bool scheduled, opened;
static _Atomic uint8_t last_output[96];
static _Atomic int pressed_at_close;             /* buttons the game still saw when the link went away */
static struct ready_input_bus *bus;

IOReturn ready_link_open(ready_hid_link *link, io_service_t service, bool exclusive, ready_hid_path path, ready_hid_clients *clients) {
    (void)service; (void)exclusive; (void)path;
    memset(link, 0, sizeof(*link));
    memset(clients, 0, sizeof(*clients));
    opens++;
    if (open_result) return open_result;
    link->path = READY_PATH_DEVICE;
    opened = true;
    return kIOReturnSuccess;
}
void ready_link_close(ready_hid_link *link) {
    if (link->path) {
        struct ready_input_state s;
        if (bus && ready_input_latest(&bus->pads[0], &s)) pressed_at_close = s.buttons || s.lx || s.ly || s.lt;
        opened = false;
    }
    memset(link, 0, sizeof(*link));
}
void ready_link_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) { (void)link; (void)device; (void)loop; scheduled = true; }
void ready_link_unschedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) { (void)link; (void)device; (void)loop; scheduled = false; }
IOReturn ready_link_output(ready_hid_link *link, const uint8_t *data, size_t size) {
    (void)link;
    outputs++;
    for (size_t i = 0; i < size && !output_result; i++) last_output[i] = data[i];
    return output_result;
}
size_t ready_link_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size) { (void)link; (void)id; (void)data; (void)size; return 0; }
ready_hid_clients ready_link_clients(io_service_t service) { (void)service; return (ready_hid_clients){0}; }

/* ---- Helpers ---- */

static _Atomic uint32_t interface_buttons;
static _Atomic int interface_events;
static void on_event(void *context, ready_service_event event, uint64_t controller, const struct ready_input_state *state) {
    (void)context; (void)controller;
    if (event == READY_EVENT_INPUT) { interface_buttons = state->buttons; interface_events++; }
}

typedef struct { ready_device *device; const uint8_t *data; size_t size; } report_call;
static void hid_one(void *argument) { report_call *call = argument; ready_hid_report(call->device, call->data, call->size, 0); }
static void report(ready_input_service *service, const uint8_t *data, size_t size) {
    ready_device *device = NULL;
    for (int i = 0; i < READY_DEVICES; i++) if (service->devices[i]) device = service->devices[i];
    report_call call = { device, data, size };
    if (device && scheduled) ready_hid_call(service, hid_one, &call);
}
static struct ready_input_state game(void) { struct ready_input_state s = {0}; ready_input_latest(&bus->pads[0], &s); return s; }

int main(void) {
    ready_input_service *service = ready_input_service_start_isolated(NULL, on_event, NULL);
    if (!service) { perror("service"); return 1; }
    int fd = shm_open(ready_input_service_bus(service) + 4, O_RDWR);
    bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    io_service_t entry = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    ready_controller_info info;
    CHECK(ready_input_service_controllers(service, &info, 1) == 1 && info.access == READY_ACCESS_EXCLUSIVE && info.pad == 0 && opened && scheduled);
    uint64_t id = info.id;
    CHECK(UNTIL(outputs > 0, 300));

    /* Stick up, L2 and Cross held while the link is opened in another way, for the game and for the interface. */
    uint8_t held[64] = { 1, 128, 0, 128, 128, 255, 0, 0, 0x28 }, still[64] = { 1, 128, 128, 128, 128, 0, 0, 0, 0x08 };
    ready_controller_config *config = malloc(sizeof(*config));
    ready_input_service_configuration(service, id, config);
    config->left.smoothing = true; config->left.smoothing_factor = 1; config->left.deadzone = 0;
    ready_input_service_configure(service, id, config);
    for (int interface = 0; interface < 2; interface++) {
        ready_input_service_set_interface(service, interface);
        for (int i = 0; i < 400; i++) report(service, held, 64);
        CHECK(interface ? UNTIL(interface_buttons == READY_BUTTON_SOUTH, 300) : game().buttons == READY_BUTTON_SOUTH && game().ly > 30000, "%d", game().ly);
        uint32_t generation = atomic_load(&bus->pads[0].generation);
        int before = outputs, opened_before = opens;
        pressed_at_close = -1;
        ready_input_service_set_exclusive(service, interface);
        CHECK(UNTIL(opens > opened_before && scheduled, 1000));
        CHECK(pressed_at_close == 0, "closed with the pad still pressed");
        struct ready_input_state s = game(), own;
        CHECK(!s.buttons && !s.lx && !s.ly && !s.lt && atomic_load(&bus->pads[0].connected) && atomic_load(&bus->pads[0].generation) == generation);
        CHECK(ready_input_service_latest(service, id, &own, NULL) && !own.buttons && !own.ly);
        if (interface) CHECK(UNTIL(interface_buttons == 0, 300));
        /* Its lights may have been changed by macOS: they are sent again, with the first-time part. */
        CHECK(UNTIL(outputs > before, 500) && last_output[39] & 2);
        /* The filter forgot the old position as well. */
        report(service, still, 64);
        ready_input_service_latest(service, id, &own, NULL);
        CHECK(abs(own.ly) < 200, "%d", own.ly);
    }
    ready_input_service_set_interface(service, false);

    /* Refused: the game gets a disconnection, the launcher a pad it has to help, and it comes back by itself. */
    for (int i = 0; i < 400; i++) report(service, held, 64);
    open_result = kIOReturnExclusiveAccess;
    ready_input_service_set_exclusive(service, false);
    CHECK(UNTIL(ready_input_service_controllers(service, &info, 1) == 1 && info.access == READY_ACCESS_DENIED, 1000));
    CHECK(info.error == (int)kIOReturnExclusiveAccess && info.pad == -1 && !atomic_load(&bus->pads[0].connected) && !game().buttons && !game().ly && !opened);
    usleep(2500000);
    CHECK(ready_input_service_controllers(service, &info, 1) == 1 && info.access == READY_ACCESS_DENIED && info.id == id);
    open_result = 0;
    CHECK(UNTIL(ready_input_service_controllers(service, &info, 1) == 1 && info.access == READY_ACCESS_SHARED && info.pad == 0, 4000));
    CHECK(info.id == id);
    CHECK(atomic_load(&bus->pads[0].connected) && opened && UNTIL(scheduled, 100));
    ready_controller_config *again = malloc(sizeof(*again));
    ready_input_service_configuration(service, id, again);
    CHECK(again->left.smoothing);                       /* with its settings */

    /* A failed write is written again. */
    struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535 };
    ready_input_service_feedback(service, id, &f);
    CHECK(UNTIL(last_output[4] == 255, 300));
    output_result = kIOReturnTimeout;
    f.low_motor = 0;
    ready_input_service_feedback(service, id, &f);
    usleep(50000);
    CHECK(last_output[4] == 255);
    output_result = 0;
    CHECK(UNTIL(last_output[4] == 0, 300));

    /* Unplugged: nothing is written to it any more. */
    uint64_t identifier;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    int before = outputs;
    ready_devices_remove(service, identifier);
    CHECK(!atomic_load(&bus->pads[0].connected) && !opened && !scheduled && outputs == before);
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    f.low_motor = 65535;
    ready_input_service_controllers(service, &info, 1);
    ready_input_service_feedback(service, info.id, &f);
    CHECK(UNTIL(last_output[4] == 255, 300));
    ready_input_service_stop(service);
    CHECK(last_output[4] == 0 && !opened && !scheduled);
    IOObjectRelease(entry);
    free(config); free(again);
    printf("link_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
