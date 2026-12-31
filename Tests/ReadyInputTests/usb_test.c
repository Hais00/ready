// SPDX-License-Identifier: GPL-3.0-only
/* The access modes of a physical pad and the USB path, with no device and no helper:
 * ready_link.c's HID functions are replaced here as in link_test.c (the USB path goes
 * to the real ready_usb.c), and the provider of ready_input_usb.h is a helper in this
 * process that writes the rings of ready_pad_ring.h at 1000 Hz.
 *
 *   clang -std=gnu11 -O1 -Wall -Wextra -ISources/ReadyInput/include -ISources/ReadyInput \
 *     -ISources/ReadyPadRing/include Tests/ReadyInputTests/usb_test.c \
 *     $(ls Sources/ReadyInput/ready_*.c | grep -v ready_link.c) \
 *     -framework IOKit -framework CoreFoundation -framework Foundation -o usb_test
 */
#include "ready_service_private.h"
#include "ready_pad_ring.h"

#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition, ...) do { checks++; if (!(condition)) { failures++; \
    printf("FAIL %s:%d %s  ", __func__, __LINE__, #condition); printf("" __VA_ARGS__); printf("\n"); } } while (0)
#define UNTIL(condition, ms) ({ bool ok_ = false; for (int t_ = 0; t_ < (ms) && !(ok_ = (condition)); t_++) usleep(1000); ok_ || (condition); })

/* ---- The HID link, as in link_test.c ---- */

static _Atomic int hid_opens, hid_exclusive;
static _Atomic bool hid_open;

IOReturn ready_link_open(ready_hid_link *link, io_service_t service, bool exclusive, ready_hid_path path, ready_hid_clients *clients) {
    (void)service; (void)path;
    memset(link, 0, sizeof(*link));
    memset(clients, 0, sizeof(*clients));
    hid_opens++;
    hid_exclusive = exclusive;
    link->path = READY_PATH_DEVICE;
    hid_open = true;
    return kIOReturnSuccess;
}
void ready_link_close(ready_hid_link *link) {
    if (link->usb) ready_usb_close(link);
    if (link->path == READY_PATH_DEVICE) hid_open = false;
    memset(link, 0, sizeof(*link));
}
void ready_link_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) {
    if (link->path == READY_PATH_USB) ready_usb_schedule(link, device, loop);
}
void ready_link_unschedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) {
    (void)device;
    if (link->path == READY_PATH_USB) ready_usb_unschedule(link, loop);
}
IOReturn ready_link_output(ready_hid_link *link, const uint8_t *data, size_t size) {
    return link->path == READY_PATH_USB ? ready_usb_output(link, data, size) : kIOReturnSuccess;
}
size_t ready_link_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size) {
    return link->path == READY_PATH_USB ? ready_usb_feature(link, id, data, size) : 0;
}
ready_hid_clients ready_link_clients(io_service_t service) { (void)service; return (ready_hid_clients){0}; }

/* ---- A helper in this process ---- */

typedef enum { HELPER_WORKS, HELPER_REFUSES, HELPER_OLD, HELPER_OTHER_PAD } helper_kind;
static _Atomic int helper_kind_now = HELPER_WORKS;
static _Atomic uint16_t helper_product = 0x0ce6;      /* of the pad that is plugged in */
static _Atomic int captures, releases, controls;
static _Atomic uint32_t last_location;
static uint8_t last_setup[8];

typedef struct {
    struct ready_pad_shared *shared;
    int wake_ready, wake_helper;          /* the helper's ends */
    pthread_t thread;
    _Atomic bool stop;
    _Atomic uint8_t buttons, lx;          /* what the pad reports */
    _Atomic uint64_t sent, last_time;
    _Atomic uint8_t output[64];
    _Atomic int outputs;
} helper_session;
static helper_session *_Atomic session;

static void *helper_main(void *context) {
    helper_session *h = context;
    uint64_t out_tail = 0;
    uint8_t counter = 0;
    while (!atomic_load(&h->stop)) {
        if (atomic_load(&h->shared->state) == READY_PAD_RING_HELD) {
            uint8_t report[64] = { 0x01, atomic_load(&h->lx), 128, 128, 128, 0, 0, counter++, (uint8_t)(0x08 | atomic_load(&h->buttons)) };
            uint64_t now = mach_absolute_time();
            atomic_store(&h->last_time, now);
            if (ready_pad_ring_put(&h->shared->input, report, sizeof(report), now)) { uint8_t one = 1; write(h->wake_ready, &one, 1); }
            atomic_fetch_add(&h->sent, 1);
        }
        struct ready_pad_slot slot;
        uint8_t sink[64];
        while (read(h->wake_helper, sink, sizeof(sink)) > 0) {}
        while (ready_pad_ring_get(&h->shared->output, &out_tail, &slot)) {
            for (uint32_t i = 0; i < slot.length; i++) atomic_store(&h->output[i], slot.data[i]);
            atomic_fetch_add(&h->outputs, 1);
        }
        nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);   /* 1000 Hz, more or less */
    }
    return NULL;
}

static void helper_end(helper_session *h) {
    if (!h) return;
    atomic_store(&h->stop, true);
    pthread_join(h->thread, NULL);
    munmap(h->shared, sizeof(*h->shared));
    close(h->wake_ready);
    close(h->wake_helper);
    free(h);
}

static bool fake_capture(void *context, uint32_t location, int *memory, int *wake_read, int *wake_write, char *reason, size_t reason_size) {
    (void)context;
    captures++;
    last_location = location;
    if (helper_kind_now == HELPER_REFUSES) { snprintf(reason, reason_size, "helper not installed"); return false; }
    char name[64];
    snprintf(name, sizeof(name), "/rdy-usbtest-%d-%d", getpid(), captures);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    shm_unlink(name);
    if (fd < 0 || ftruncate(fd, sizeof(struct ready_pad_shared))) { snprintf(reason, reason_size, "shm"); return false; }
    helper_session *h = calloc(1, sizeof(*h));
    h->shared = mmap(NULL, sizeof(*h->shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    h->shared->magic = READY_PAD_RING_MAGIC;
    h->shared->version = helper_kind_now == HELPER_OLD ? 99 : READY_PAD_RING_VERSION;
    h->shared->size = sizeof(*h->shared);
    h->shared->vendor = 0x054c;
    h->shared->product = helper_kind_now == HELPER_OTHER_PAD ? 0x09cc : helper_product;
    h->shared->interface_number = 3;
    h->shared->interval = 1;
    h->shared->original_interval = 4;
    int in[2], out[2];
    pipe(in); pipe(out);
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    h->wake_ready = in[1];
    h->wake_helper = out[0];
    atomic_store(&h->lx, 128);
    atomic_store(&h->shared->output.waiting, 1);
    pthread_create(&h->thread, NULL, helper_main, h);
    helper_end(atomic_exchange(&session, h));
    *memory = fd;
    *wake_read = in[0];
    *wake_write = out[1];
    return true;
}

static void fake_release(void *context, uint32_t location) {
    (void)context; (void)location;
    releases++;
    helper_session *h = atomic_load(&session);
    if (h) atomic_store(&h->shared->state, READY_PAD_RING_RELEASED);
}

static void le16(uint8_t *p, int v) { p[0] = (uint8_t)v; p[1] = (uint8_t)((unsigned)v >> 8); }

static long fake_control(void *context, uint32_t location, const uint8_t setup[8], const uint8_t *data, size_t size,
                         uint8_t *in, size_t in_size) {
    (void)context; (void)location; (void)data; (void)size;
    controls++;
    memcpy(last_setup, setup, 8);
    if (setup[0] != 0xa1 || setup[1] != 0x01 || setup[3] != 0x03 || (size_t)(setup[6] | setup[7] << 8) != in_size) return -1;
    memset(in, 0, in_size);
    in[0] = setup[2];
    if (setup[2] == 0x05 && in_size >= 41) {             /* DualSense motion calibration, as in service_test.c */
        const int values[17] = { 2, -1, 0, 8842, -8838, 8839, -8841, 8840, -8840, 540, 540, 8192 + 40, -8192 + 40, 8000, -8300, 8100, -8100 };
        for (int i = 0; i < 17; i++) le16(in + 1 + 2 * i, values[i]);
        return 41;
    }
    if (setup[2] == 0x20 && in_size >= 64) { le16(in + 44, 0x0300); return 64; }
    return -1;
}

static const ready_usb_provider provider = { .capture = fake_capture, .release = fake_release, .control = fake_control };

/* ---- Helpers ---- */

static struct ready_input_bus *bus;
static struct ready_input_state game(void) { struct ready_input_state s = {0}; ready_input_latest(&bus->pads[0], &s); return s; }
static bool info_of(ready_input_service *service, ready_controller_info *info) {
    return ready_input_service_controllers(service, info, 1) == 1;
}
static bool mode_is(ready_input_service *service, ready_controller_mode mode) {
    ready_controller_info info;
    return info_of(service, &info) && info.mode == mode;
}
static ready_device *only(ready_input_service *service) {
    ready_controller_info info;
    return info_of(service, &info) ? ready_device_find(service, info.id) : NULL;
}

static void test_choice(void) {
    static const struct { uint16_t vendor, product; } sony[] = { { 0x054c, 0x0ce6 }, { 0x054c, 0x0df2 }, { 0x054c, 0x05c4 }, { 0x054c, 0x09cc } };
    static const struct { uint16_t vendor, product; } others[] = { { 0x045e, 0x0b13 }, { 0x057e, 0x2009 }, { 0x054c, 0x0ba0 }, { 0x3537, 0x1093 } };
    for (int t = 0; t < 3; t++)
        for (int u = 0; u < 2; u++) {
            for (int i = 0; i < 4; i++) {
                CHECK(ready_input_mode_for(false, sony[i].vendor, sony[i].product, t, u) == READY_MODE_SHARED);
                CHECK(ready_input_mode_for(true, sony[i].vendor, sony[i].product, t, u) ==
                      (t == READY_TRANSPORT_USB && u ? READY_MODE_USB : READY_MODE_HID), "%04x transport %d usb %d", sony[i].product, t, u);
                CHECK(ready_input_mode_for(false, others[i].vendor, others[i].product, t, u) == READY_MODE_SHARED);
                CHECK(ready_input_mode_for(true, others[i].vendor, others[i].product, t, u) == READY_MODE_HID);
            }
        }
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_choice();
    printf("choice: shared without exclusivity; USB only for Sony pads on USB with a helper; HID otherwise\n");

    ready_input_options options = { .exclusive = true, .isolated = true, .usb = &provider };
    ready_input_service *service = ready_input_service_start_with(NULL, NULL, NULL, &options);
    if (!service) { perror("service"); return 1; }
    int fd = shm_open(ready_input_service_bus(service) + 4, O_RDWR);
    bus = mmap(NULL, sizeof(*bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    io_service_t entry = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    io_service_t other = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOResources"));
    ready_controller_info info;

    /* No helper: seized through HID, with the reason. */
    helper_kind_now = HELPER_REFUSES;
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_HID && info.access == READY_ACCESS_EXCLUSIVE && hid_open && hid_exclusive);
    CHECK(captures == 1 && strstr(info.fallback, "helper not installed"), "%d '%s'", captures, info.fallback);
    usleep(2500000);                                       /* the periodic retry leaves it alone */
    CHECK(captures == 1 && mode_is(service, READY_MODE_HID));
    uint64_t identifier;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    ready_devices_remove(service, identifier);
    CHECK(ready_input_service_controllers(service, &info, 1) == 0 && !hid_open);

    /* A helper of another version, or holding another pad: refused, given back, seized. */
    helper_kind_now = HELPER_OLD;
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_HID && strstr(info.fallback, "versione 99") && releases == 1,
          "'%s' %d", info.fallback, releases);
    ready_devices_remove(service, identifier);
    helper_kind_now = HELPER_OTHER_PAD;
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_HID && strstr(info.fallback, "09cc") && releases == 2, "'%s'", info.fallback);
    ready_devices_remove(service, identifier);

    /* Not a Sony pad on USB: never asked. Bluetooth Sony neither. */
    int before = captures;
    ready_devices_open(service, entry, 0x045e, 0x0b13, READY_TRANSPORT_USB, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_HID && !info.fallback[0] && captures == before);
    ready_devices_remove(service, identifier);
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_BLUETOOTH, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_HID && captures == before);
    ready_devices_remove(service, identifier);

    /* The helper holds it: 1000 Hz with the helper's times, calibration from its feature reports. */
    helper_kind_now = HELPER_WORKS;
    ready_devices_open(service, entry, 0x054c, 0x0ce6, READY_TRANSPORT_USB, NULL, 0);
    CHECK(info_of(service, &info) && info.mode == READY_MODE_USB && info.access == READY_ACCESS_EXCLUSIVE && info.confirmed && !info.fallback[0]);
    CHECK(!hid_open && info.pad == 0 && captures == before + 1);
    uint64_t id = info.id;
    char key[64];
    strlcpy(key, info.key, sizeof(key));
    uint32_t generation = atomic_load(&bus->pads[0].generation);
    helper_session *h = atomic_load(&session);
    atomic_store(&h->buttons, 0x20);                      /* Cross */
    CHECK(UNTIL(game().buttons == READY_BUTTON_SOUTH, 500));
    struct ready_input_state s = game();
    CHECK(s.arrival_time && s.arrival_time <= atomic_load(&h->last_time) && atomic_load(&h->last_time) - s.arrival_time < 50000000,
          "the time of the transfer, not of the arrival");
    CHECK(UNTIL(info_of(service, &info) && info.report_rate > 600, 2000), "%.0f Hz", (double)info.report_rate);
    printf("usb: %.0f Hz through the ring\n", (double)info.report_rate);
    ready_device *device = only(service);
    CHECK(device && fabsf(device->decoder.motion.gyro_scale[0] - 1080.0f * 16 / 17680) < 1e-5f, "motion calibration through the helper");
    CHECK(device && device->output_state.vibration_v2, "firmware through the helper");
    CHECK(last_setup[4] == 3, "wIndex from the shared memory");
    ready_device_release(device);
    struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = 65535 };
    ready_input_service_feedback(service, id, &f);
    CHECK(UNTIL(atomic_load(&h->output[0]) == 0x02 && atomic_load(&h->output[4]) == 255, 500), "rumble through the output ring");

    /* Calibration of the centre works the same at 1000 Hz: 160 ms of rest for a session. */
    atomic_store(&h->buttons, 0);
    atomic_store(&h->lx, 140);
    usleep(50000);
    ready_input_service_capture_begin(service, id, 0, READY_CAPTURE_CENTER);
    int sessions = 0;
    for (int i = 0; i < 40 && sessions < 6; i++) { usleep(200000); sessions += ready_input_service_capture_center_session(service, id, 0); }
    ready_flick_result flick;
    CHECK(sessions == 6 && ready_input_service_capture_finish(service, id, 0, &flick));
    ready_controller_config *config = malloc(sizeof(*config));
    ready_input_service_configuration(service, id, config);
    CHECK(config->left.center_calibrated && config->left.center_x == 140, "%f", (double)config->left.center_x);
    atomic_store(&h->lx, 128);

    /* Shared and back, without a disconnection, with the same id and key. */
    atomic_store(&h->buttons, 0x20);
    CHECK(UNTIL(game().buttons == READY_BUTTON_SOUTH, 500));
    int released = releases;
    ready_input_service_set_exclusive(service, false);
    CHECK(UNTIL(mode_is(service, READY_MODE_SHARED), 2000) && releases == released + 1 && hid_open && !hid_exclusive);
    CHECK(info_of(service, &info) && info.id == id && !strcmp(info.key, key) && info.access == READY_ACCESS_SHARED);
    CHECK(atomic_load(&bus->pads[0].connected) && atomic_load(&bus->pads[0].generation) == generation && !game().buttons);
    ready_input_service_set_exclusive(service, true);
    CHECK(UNTIL(mode_is(service, READY_MODE_USB), 2000) && !hid_open);
    CHECK(info_of(service, &info) && info.id == id && !strcmp(info.key, key) && atomic_load(&bus->pads[0].generation) == generation);
    ready_input_service_configuration(service, id, config);
    CHECK(config->left.center_x == 140, "the calibration stays");
    h = atomic_load(&session);
    atomic_store(&h->buttons, 0x20);
    CHECK(UNTIL(game().buttons == READY_BUTTON_SOUTH, 500));

    /* macOS's HID entry went away with the capture: given back, the pad waits for the new one. */
    device = only(service);
    device->entry = 0xffffffff0ull;
    ready_input_service_set_exclusive(service, false);
    CHECK(UNTIL(device->awaiting, 2000) && info_of(service, &info) && info.id == id && atomic_load(&bus->pads[0].connected));
    CHECK(!game().buttons && atomic_load(&bus->pads[0].generation) == generation);
    CHECK(!ready_devices_adopt(service, other, 0x054c, 0x0ce6, READY_TRANSPORT_USB, 0x1234), "another place");
    CHECK(ready_devices_adopt(service, other, 0x054c, 0x0ce6, READY_TRANSPORT_USB, 0));
    uint64_t other_id;
    IORegistryEntryGetRegistryEntryID(other, &other_id);
    CHECK(!device->awaiting && device->entry == other_id && mode_is(service, READY_MODE_SHARED) && hid_open);
    CHECK(info_of(service, &info) && info.id == id && !strcmp(info.key, key) && atomic_load(&bus->pads[0].generation) == generation);
    ready_device_release(device);

    /* The helper lets go by itself: HID with the reason, and the helper again once asked. */
    ready_input_service_set_exclusive(service, true);
    CHECK(UNTIL(mode_is(service, READY_MODE_USB), 2000));
    h = atomic_load(&session);
    atomic_store(&h->shared->state, READY_PAD_RING_RELEASED);
    CHECK(UNTIL(mode_is(service, READY_MODE_HID), 2000) && hid_open && hid_exclusive);
    CHECK(info_of(service, &info) && info.id == id && strstr(info.fallback, "lasciato") && atomic_load(&bus->pads[0].generation) == generation,
          "'%s'", info.fallback);
    before = captures;
    usleep(2500000);
    CHECK(captures == before && mode_is(service, READY_MODE_HID), "not every two seconds");
    ready_input_service_set_exclusive(service, false);
    CHECK(UNTIL(mode_is(service, READY_MODE_SHARED), 2000));
    ready_input_service_set_exclusive(service, true);
    CHECK(UNTIL(mode_is(service, READY_MODE_USB), 2000) && info_of(service, &info) && !info.fallback[0]);

    /* Unplugged while held: the game sees it go. */
    h = atomic_load(&session);
    atomic_store(&h->shared->state, READY_PAD_RING_GONE);
    CHECK(UNTIL(ready_input_service_controllers(service, &info, 1) == 0, 2000) && !atomic_load(&bus->pads[0].connected));
    CHECK(UNTIL(releases > 0 && !hid_open, 100));

    /* Stopping with a held pad gives it back. */
    helper_product = 0x05c4;
    ready_devices_open(service, entry, 0x054c, 0x05c4, READY_TRANSPORT_USB, NULL, 0);
    CHECK(mode_is(service, READY_MODE_USB), "DualShock 4");
    released = releases;
    ready_input_service_stop(service);
    CHECK(releases > released);
    helper_end(atomic_exchange(&session, NULL));
    free(config);
    IOObjectRelease(entry);
    IOObjectRelease(other);
    printf("usb_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
