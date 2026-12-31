// SPDX-License-Identifier: GPL-3.0-only
/*
 * What only a real controller can tell. Build from the repository root:
 *   clang -std=gnu11 -O2 -ISources/ReadyInput/include -ISources/ReadyInput Sources/ReadyInput/ready_*.c \
 *     Tests/ReadyInputTests/ready_input_probe.c -framework IOKit -framework CoreFoundation -lobjc -o ready_input_probe
 *
 *   ready_input_probe list [-d]     controllers, who has them open, permission; -d adds the HID descriptor
 *   ready_input_probe seize [S]     keep moving the sticks: S seconds shared, S exclusive, S shared. A second
 *                                   process watches GCController: does it keep changing while we are exclusive?
 *   ready_input_probe rate [S]      report rate, jitter and latency from the kernel's time stamp
 *   ready_input_probe rumble [S]    the same while rumble changes 60 times a second: does output delay input?
 *   ready_input_probe interval US   asks macOS for another report interval and measures again
 *   READY_INPUT_DS4_POLL_MS=N       DualShock 4 over Bluetooth: interval asked to the pad (default 1)
 * "rumble" makes the pad vibrate, the others only read it. Quit Ready first: it would hold the pad.
 */
#include "ready_service_private.h"

#include <IOKit/hidsystem/IOHIDLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/os_sync_wait_on_address.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static double us(uint64_t ticks) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (double)ticks * base.numer / base.denom / 1000.0;
}

static const char *yes(bool value) { return value ? "yes" : "no"; }

static void print_property(io_service_t service, const char *key) {
    CFStringRef name = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, name, kCFAllocatorDefault, 0);
    if (value) {
        CFStringRef text = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@"), value);
        char buffer[1024];
        if (CFStringGetCString(text, buffer, sizeof(buffer), kCFStringEncodingUTF8)) printf("  %s: %s\n", key, buffer);
        CFRelease(text); CFRelease(value);
    }
    CFRelease(name);
}

static void print_clients(io_service_t service) {
    io_iterator_t children;
    if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &children)) return;
    for (io_registry_entry_t child; (child = IOIteratorNext(children)); IOObjectRelease(child)) {
        io_name_t class_name;
        IOObjectGetClass(child, class_name);
        printf("  client %s", class_name);
        CFTypeRef creator = IORegistryEntryCreateCFProperty(child, CFSTR("IOUserClientCreator"), NULL, 0);
        CFTypeRef state = IORegistryEntryCreateCFProperty(child, CFSTR("DebugState"), NULL, 0);
        if (creator) { CFStringRef t = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@"), creator); char b[256] = "";
                       CFStringGetCString(t, b, sizeof(b), kCFStringEncodingUTF8); printf(" [%s]", b); CFRelease(t); CFRelease(creator); }
        if (state && CFGetTypeID(state) == CFDictionaryGetTypeID()) {
            const CFStringRef keys[] = { CFSTR("ClientOpened"), CFSTR("ClientSeized"), CFSTR("ClientOptions") };
            const char *labels[] = { "open", "silenced by an exclusive client", "options" };
            for (int i = 0; i < 3; i++) {
                CFTypeRef v = CFDictionaryGetValue(state, keys[i]);
                int n = 0;
                if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) printf(", %s %s", labels[i], yes(CFBooleanGetValue(v)));
                else if (v && CFNumberGetValue(v, kCFNumberIntType, &n)) printf(", %s 0x%x", labels[i], n);
            }
        }
        if (state) CFRelease(state);
        printf("\n");
    }
    IOObjectRelease(children);
}

static int list(bool descriptors) {
    static const char *const access[] = { "granted", "denied", "not asked yet" };
    printf("input monitoring permission: %s (needed only by devices marked RequiresTCCAuthorization)\n", access[IOHIDCheckAccess(kIOHIDRequestTypeListenEvent)]);
    io_iterator_t iterator;
    int count = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(kIOHIDDeviceKey), &iterator)) return 1;
    for (io_service_t service; (service = IOIteratorNext(iterator)); IOObjectRelease(service)) {
        IOHIDDeviceRef device = IOHIDDeviceCreate(NULL, service);      /* not opened */
        bool pad = device && (IOHIDDeviceConformsTo(device, 1, 5) || IOHIDDeviceConformsTo(device, 1, 4) || IOHIDDeviceConformsTo(device, 1, 8));
        if (device) CFRelease(device);
        if (!pad) continue;
        io_name_t name, class_name;
        IORegistryEntryGetName(service, name);
        IOObjectGetClass(service, class_name);
        printf("\n%d: %s (%s)\n", ++count, name, class_name);
        const char *const keys[] = { "Product", "VendorID", "ProductID", "VersionNumber", "Transport", "ReportInterval", "MaxInputReportSize",
            "MaxOutputReportSize", "HIDVirtualDevice", "RequiresTCCAuthorization", "GameControllerCategory", "IOCFPlugInTypes", "DeviceUsagePairs" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) print_property(service, keys[i]);
        print_clients(service);
        CFTypeRef descriptor = descriptors ? IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDReportDescriptorKey), NULL, 0) : NULL;
        if (descriptor && CFGetTypeID(descriptor) == CFDataGetTypeID()) {
            printf("  descriptor:");
            for (CFIndex i = 0; i < CFDataGetLength(descriptor); i++) printf("%s%02x", i % 32 ? " " : "\n    ", CFDataGetBytePtr(descriptor)[i]);
            printf("\n");
        }
        if (descriptor) CFRelease(descriptor);
    }
    IOObjectRelease(iterator);
    if (!count) printf("no controller connected\n");
    return 0;
}

/* ---- GCController in another process ---- */

typedef struct { _Atomic int controllers; _Atomic uint64_t changes; } watch_data;

#define SEND(type, object, name) ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_getUid(name))

static int watch(const char *path) {
    int fd = open(path, O_RDWR);
    watch_data *data = mmap(NULL, sizeof(*data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED || !dlopen("/System/Library/Frameworks/GameController.framework/GameController", RTLD_NOW)) return 1;
    Class class = objc_getClass("GCController");
    ((void (*)(Class, SEL, BOOL))objc_msgSend)(class, sel_getUid("setShouldMonitorBackgroundEvents:"), YES);
    float last[8][6] = {{0}};
    pid_t parent = getppid();
    while (getppid() == parent) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
        void *pool = SEND(void *, objc_getClass("NSAutoreleasePool"), "new");
        id all = SEND(id, class, "controllers");
        unsigned long count = SEND(unsigned long, all, "count");
        atomic_store(&data->controllers, (int)count);
        for (unsigned long i = 0; i < count && i < 8; i++) {
            id pad = SEND(id, ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel_getUid("objectAtIndex:"), i), "extendedGamepad");
            if (!pad) continue;
            id left = SEND(id, pad, "leftThumbstick"), right = SEND(id, pad, "rightThumbstick");
            float now[6] = { SEND(float, SEND(id, left, "xAxis"), "value"), SEND(float, SEND(id, left, "yAxis"), "value"),
                             SEND(float, SEND(id, right, "xAxis"), "value"), SEND(float, SEND(id, right, "yAxis"), "value"),
                             SEND(float, SEND(id, pad, "leftTrigger"), "value"), SEND(float, SEND(id, pad, "rightTrigger"), "value") };
            if (memcmp(now, last[i], sizeof(now))) atomic_fetch_add(&data->changes, 1);
            memcpy(last[i], now, sizeof(now));
        }
        ((void (*)(void *, SEL))objc_msgSend)(pool, sel_getUid("drain"));
    }
    return 0;
}

/* ---- Measures through the service, as Ready uses it ---- */

typedef struct { uint32_t count; float latency[1 << 16], interval[1 << 16]; } samples;

static int ascending(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

static void collect(struct ready_input_bus *bus, int pad, double seconds, samples *s, void (*tick)(void *), void *context) {
    uint64_t start = mach_absolute_time(), before = 0, next = start;
    uint32_t last = atomic_load(&bus->pads[pad].head);
    s->count = 0;
    while (us(mach_absolute_time() - start) < seconds * 1e6) {
        if (tick && mach_absolute_time() >= next) { tick(context); next += (uint64_t)(16666.0 / us(1)); }
        uint32_t word = atomic_load(&bus->activity), head = atomic_load(&bus->pads[pad].head);
        if (head == last) {
            atomic_fetch_add(&bus->activity_waiters, 1);
            os_sync_wait_on_address_with_timeout(&bus->activity, word, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME, 5000000);
            atomic_fetch_sub(&bus->activity_waiters, 1);
            continue;
        }
        while (last != head) {
            struct ready_input_state state;
            if (!ready_input_read(&bus->pads[pad], ++last, &state)) continue;
            if (before && state.arrival_time > before && s->count < 1 << 16) {
                s->latency[s->count] = (float)us(state.publish_time - state.arrival_time);
                s->interval[s->count++] = (float)us(state.arrival_time - before);
            }
            before = state.arrival_time;
        }
    }
}

static void show(const char *label, samples *s) {
    if (s->count < 10) { printf("%s: only %u reports. Is the pad still, or silenced?\n", label, s->count); return; }
    double sum = 0;
    for (uint32_t i = 0; i < s->count; i++) sum += s->interval[i];
    qsort(s->latency, s->count, sizeof(float), ascending);
    qsort(s->interval, s->count, sizeof(float), ascending);
#define P(array, p) (double)s->array[(uint32_t)((s->count - 1) * (p))]
    printf("%s: %u reports, %.1f Hz; interval p1 %.0f p50 %.0f p99 %.0f max %.0f us; kernel -> published p50 %.1f p99 %.1f max %.1f us\n", label, s->count,
           s->count * 1e6 / sum, P(interval, 0.01), P(interval, 0.5), P(interval, 0.99), P(interval, 1), P(latency, 0.5), P(latency, 0.99), P(latency, 1));
}

static struct ready_input_bus *open_bus(const char *path) {
    int fd = shm_open(path + 4, O_RDWR);
    void *bus = fd < 0 ? MAP_FAILED : mmap(NULL, sizeof(struct ready_input_bus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return bus == MAP_FAILED ? NULL : bus;
}

static void describe(ready_input_service *service, uint64_t id) {
    static const char *const access[] = { "exclusive", "shared", "denied" }, *const path[] = { "none", "IOHIDDevice", "legacy IOHIDDeviceInterface122" };
    static const char *const transport[] = { "USB", "Bluetooth", "other" };
    ready_controller_info info[16];
    int count = ready_input_service_controllers(service, info, 16);
    for (int i = 0; i < count; i++) {
        if (info[i].id != id) continue;
        ready_device *device = ready_device_find(service, id);
        io_service_t entry = device->link.service;
        printf("%s over %s: access %s, error 0x%08x, opened through %s, %d-bit sticks, battery %d\n", info[i].name, transport[info[i].transport],
               access[info[i].access], (unsigned)info[i].error, path[device->link.path], info[i].axis_bits, info[i].battery);
        if (entry) {
            ready_hid_clients c = ready_link_clients(entry);
            printf("kernel: state known %s, we are exclusive %s, we are silenced %s, %d other clients of which %d silenced\n", yes(c.known),
                   yes(c.ours_exclusive), yes(c.ours_silenced), c.others, c.others_silenced);
            print_clients(entry);
        }
        ready_device_release(device);
    }
}

typedef struct { ready_input_service *service; uint64_t id; int n; } rumble_context;
static void rumble(void *context) {
    rumble_context *r = context;
    struct ready_input_feedback f = { .valid = READY_FEEDBACK_RUMBLE, .low_motor = (uint16_t)(0x3000 + (r->n++ & 1) * 0x1000) };
    ready_input_service_feedback(r->service, r->id, &f);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "list";
    if (!strcmp(mode, "--watch") && argc > 2) return watch(argv[2]);
    if (!strcmp(mode, "list")) return list(argc > 2 && !strcmp(argv[2], "-d"));
    double seconds = argc > 2 ? atof(argv[2]) : 5;

    ready_input_service *service = ready_input_service_start(NULL, NULL, NULL);
    if (!service) { perror("service"); return 1; }
    struct ready_input_bus *bus = open_bus(ready_input_service_bus(service));
    ready_controller_info info[16];
    printf("looking for a controller (30 s)\n");
    int count = 0, chosen = -1;
    for (int i = 0; i < 300 && chosen < 0; i++) {
        usleep(100000);
        count = ready_input_service_controllers(service, info, 16);
        for (int k = 0; k < count; k++) if (chosen < 0 && (info[k].pad >= 0 || i > 20)) chosen = k;
    }
    if (chosen < 0) { printf("no controller connected\n"); ready_input_service_stop(service); return 1; }
    uint64_t id = info[chosen].id;
    int pad = info[chosen].pad;
    samples *s = calloc(1, sizeof(*s));
    describe(service, id);
    if (pad < 0) { ready_input_service_stop(service); return 1; }

    if (!strcmp(mode, "seize")) {
        char path[] = "/tmp/ready-probe-XXXXXX", self[1024];
        uint32_t size = sizeof(self);
        int fd = mkstemp(path);
        if (fd < 0 || ftruncate(fd, sizeof(watch_data)) || _NSGetExecutablePath(self, &size)) return 1;
        watch_data *data = mmap(NULL, sizeof(*data), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        pid_t child;
        char *arguments[] = { self, "--watch", path, NULL };
        if (posix_spawn(&child, self, NULL, NULL, arguments, environ)) return 1;
        printf("\nMove both sticks in circles until the end.\n");
        uint64_t changes[3];
        for (int phase = 0; phase < 3; phase++) {
            ready_input_service_set_exclusive(service, phase == 1);
            usleep(1500000);
            printf("\n-- %s\n", phase == 1 ? "exclusive" : "shared");
            describe(service, id);
            uint64_t before = atomic_load(&data->changes);
            collect(bus, pad, seconds, s, NULL, NULL);
            changes[phase] = atomic_load(&data->changes) - before;
            show("Ready", s);
            printf("GCController in another process: %d controllers, %llu changes\n", atomic_load(&data->controllers), changes[phase]);
        }
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        unlink(path);
        printf("\nresult: %s\n", !changes[0] ? "inconclusive, GCController saw nothing even before" :
               !changes[1] && changes[2] ? "exclusive access works: GCController stops and then comes back" :
               !changes[1] ? "GCController stops, but does not come back after the release" :
               "exclusive access does NOT stop GCController");
    } else if (!strcmp(mode, "rate") || !strcmp(mode, "rumble") || !strcmp(mode, "interval")) {
        if (!strcmp(mode, "interval")) {
            seconds = 5;
            collect(bus, pad, seconds, s, NULL, NULL);
            show("before", s);
            int wanted = argc > 2 ? atoi(argv[2]) : 1000;
            ready_device *device = ready_device_find(service, id);
            CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &wanted);
            if (device->link.device) printf("set ReportInterval %d: %s\n", wanted, yes(IOHIDDeviceSetProperty(device->link.device, CFSTR(kIOHIDReportIntervalKey), number)));
            if (device->link.service) print_property(device->link.service, kIOHIDReportIntervalKey);
            CFRelease(number);
            ready_device_release(device);
        }
        ready_input_service_set_interface(service, false);
        rumble_context context = { service, id, 0 };
        bool shake = !strcmp(mode, "rumble");
        if (shake) { collect(bus, pad, seconds, s, NULL, NULL); show("no output", s); }
        collect(bus, pad, seconds, s, shake ? rumble : NULL, &context);
        show(shake ? "with rumble" : "after", s);
        ready_input_service_feedback(service, id, NULL);
        ready_controller_latency l;
        ready_input_service_latency(service, id, &l);
        printf("kernel time stamp -> callback %.1f us average, %.1f peak; processing %.2f us average\n", (double)l.hid_average, (double)l.hid_peak, (double)l.process_average);
    } else printf("unknown mode %s\n", mode);
    free(s);
    ready_input_service_stop(service);
    return 0;
}
