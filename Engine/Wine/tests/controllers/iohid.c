// SPDX-License-Identifier: LGPL-2.1-or-later
/* winebus.sys/bus_iohid.c with Ready's device list, against a made-up IOKit:
 * which registry entries it looks up and opens, without any hardware.
 *
 * Built from a configured Wine tree (SRC, OBJ) by the native clang:
 * clang -fblocks -D__WINESRC__ -DWINE_UNIX_LIB -I$OBJ/include -I$SRC/include -I$SRC/dlls/winebus.sys iohid.c \
 *     $OBJ/dlls/winebus.sys/{bus_iohid,unixlib,hid}.o -framework CoreFoundation -o iohid
 * The other symbols of winebus.so are replaced below.
 */
#include "config.h"
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ntstatus.h"
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "wine/unixlib.h"
#include "unix_private.h"

#define WHEEL  0x1001 /* joystick usage */
#define STICK  0x1002
#define PAD    0x1003 /* a pad that Ready owns: never in a list */
#define MOUSE  0x1004 /* listed by mistake */
#define XBOX   0x1005 /* listed, with the numbers of an Xbox pad */

/* ---- IOKit. A device is a CFNumber that holds its entry ID. */
typedef void (*report_callback)(void *, int, void *, int, uint32_t, uint8_t *, CFIndex);
typedef void (*plain_callback)(void *, int, void *);
static int lookups[8], opens[8], closes[8];
static report_callback reports[8];
static void *report_contexts[8];
static plain_callback removals[8];
static CFTypeRef removal_devices[8];
static _Atomic int plugged = 0xff;

static int slot(CFTypeRef device) { int64_t id; CFNumberGetValue(device, kCFNumberSInt64Type, &id); return id & 7; }

CFMutableDictionaryRef IORegistryEntryIDMatching(uint64_t id)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    CFDictionarySetValue(d, (void *)1, (void *)(uintptr_t)id);
    return d;
}
unsigned IOServiceGetMatchingService(unsigned port, CFDictionaryRef d)
{
    const uintptr_t id = (uintptr_t)CFDictionaryGetValue(d, (void *)1);
    CFRelease(d);
    if (id < WHEEL || id > XBOX) return 0;
    lookups[id & 7]++;
    return plugged & 1 << (id & 7) ? id : 0;
}
CFTypeRef IOHIDDeviceCreate(CFAllocatorRef a, unsigned service) { const int64_t id = service; return CFNumberCreate(NULL, kCFNumberSInt64Type, &id); }
int IOObjectRelease(unsigned o) { return 0; }
int IOHIDDeviceOpen(CFTypeRef d, int o) { opens[slot(d)]++; return 0; }
int IOHIDDeviceClose(CFTypeRef d, int o) { closes[slot(d)]++; return 0; }
void IOHIDDeviceScheduleWithRunLoop(CFTypeRef d, CFRunLoopRef l, CFStringRef m) {}
void IOHIDDeviceUnscheduleFromRunLoop(CFTypeRef d, CFRunLoopRef l, CFStringRef m) {}
void IOHIDDeviceRegisterInputReportCallback(CFTypeRef d, uint8_t *b, CFIndex n, report_callback c, void *x) { reports[slot(d)] = c; report_contexts[slot(d)] = x; }
void IOHIDDeviceRegisterRemovalCallback(CFTypeRef d, plain_callback c, void *x) { removals[slot(d)] = c; removal_devices[slot(d)] = d; }
Boolean IOHIDDeviceConformsTo(CFTypeRef d, uint32_t p, uint32_t u) { return slot(d) != (MOUSE & 7); }
CFTypeRef IOHIDDeviceGetProperty(CFTypeRef d, CFStringRef key)
{
    static const uint8_t bytes[4] = {5, 1, 9, 4};
    const int s = slot(d);
    int value = -1;
    if (CFEqual(key, CFSTR("PrimaryUsagePage"))) value = 1;
    if (CFEqual(key, CFSTR("PrimaryUsage"))) value = s == (MOUSE & 7) ? 2 : 4;
    if (CFEqual(key, CFSTR("VendorID"))) value = s == (XBOX & 7) ? 0x045e : 0x046d;
    if (CFEqual(key, CFSTR("ProductID"))) value = s == (XBOX & 7) ? 0x028e : 0xc260 + s;
    if (CFEqual(key, CFSTR("MaxInputReportSize"))) value = 8;
    if (CFEqual(key, CFSTR("ReportDescriptor"))) return CFDataCreate(NULL, bytes, sizeof(bytes));
    return value < 0 ? NULL : CFNumberCreate(NULL, kCFNumberIntType, &value);
}
unsigned IOHIDDeviceGetService(CFTypeRef d) { return 0; }
int IOHIDDeviceSetReport(CFTypeRef d, int t, CFIndex i, const uint8_t *r, CFIndex n) { return 0; }
int IOHIDDeviceGetReport(CFTypeRef d, int t, CFIndex i, uint8_t *r, CFIndex *n) { return 0; }
static void no_manager(const char *what) { printf("FAIL %s was called\n", what); exit(1); }
#define MANAGER(name) void name(void) { no_manager(#name); }
MANAGER(IOHIDManagerCreate) MANAGER(IOHIDManagerSetDeviceMatching) MANAGER(IOHIDManagerRegisterDeviceMatchingCallback)
MANAGER(IOHIDManagerRegisterDeviceRemovalCallback) MANAGER(IOHIDManagerScheduleWithRunLoop) MANAGER(IOHIDManagerUnscheduleFromRunLoop)
MANAGER(IOObjectConformsTo) MANAGER(IORegistryEntryGetParentEntry) MANAGER(IORegistryEntryGetChildIterator)
MANAGER(IORegistryEntryCreateCFProperty) MANAGER(IOIteratorNext)

/* ---- the rest of winebus.so and ntdll.so */
#define NONE(name) NTSTATUS name(void *a) { return STATUS_SUCCESS; }
NONE(sdl_bus_init) NONE(sdl_bus_wait) NONE(sdl_bus_stop) NONE(udev_bus_init) NONE(udev_bus_wait) NONE(udev_bus_stop)
NONE(ready_bus_init) NONE(ready_bus_wait) NONE(ready_bus_stop)
unsigned char __cdecl __wine_dbg_get_channel_flags(struct __wine_debug_channel *channel) { return 0; }
const char *__cdecl __wine_dbg_strdup(const char *text) { return text; }
int __cdecl __wine_dbg_output(const char *text) { return 0; }
int __cdecl __wine_dbg_header(enum __wine_debug_class class, struct __wine_debug_channel *channel, const char *function) { return -1; }

/* ---- the test */
static struct bus_event *event;
static uint64_t devices[8];
static int created, removed, inputs, gamepads;
static _Atomic int running = 1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static CFRunLoopRef loop;
static struct bus_options options = {.ready_bus = TRUE};

static void *bus(void *arg)
{
    loop = CFRunLoopGetCurrent();
    iohid_bus_init(&options);
    while (iohid_bus_wait(event) == STATUS_PENDING) {
        pthread_mutex_lock(&lock);
        if (event->type == BUS_EVENT_TYPE_DEVICE_REMOVED) { removed++; for (int i = 0; i < 8; i++) if (devices[i] == event->device) devices[i] = 0; }
        if (event->type == BUS_EVENT_TYPE_DEVICE_CREATED) { created++; gamepads += event->device_created.desc.is_gamepad; devices[event->device_created.desc.pid == 0x28e ? XBOX & 7 : event->device_created.desc.pid & 7] = event->device; }
        if (event->type == BUS_EVENT_TYPE_INPUT_REPORT) inputs++;
        pthread_mutex_unlock(&lock);
    }
    running = 0;
    return NULL;
}

static int failures;
static void expect(const char *what, int condition)
{
    printf("%s %s (created %d removed %d; lookups %d %d %d %d %d; opens %d %d %d %d %d; closes %d %d %d %d %d)\n", condition ? "PASS" : "FAIL", what,
           created, removed, lookups[1], lookups[2], lookups[3], lookups[4], lookups[5], opens[1], opens[2], opens[3], opens[4], opens[5],
           closes[1], closes[2], closes[3], closes[4], closes[5]);
    failures += !condition;
}
static void allow(int count, ...)
{
    UINT64 ids[16];
    va_list list;
    va_start(list, count);
    for (int i = 0; i < count; i++) ids[i] = va_arg(list, int);
    va_end(list);
    iohid_bus_set_allowed(ids, count);
    usleep(50000);
}
/* From a source, as IOKit does: the run loop returns after it. */
static void perform(void *block) { ((void (^)(void))block)(); }
static void on_loop(void (^block)(void))
{
    CFRunLoopSourceContext context = {.info = (void *)block, .perform = perform};
    CFRunLoopSourceRef source = CFRunLoopSourceCreate(NULL, 0, &context);
    CFRunLoopAddSource(loop, source, kCFRunLoopDefaultMode);
    CFRunLoopSourceSignal(source);
    CFRunLoopWakeUp(loop);
    usleep(50000);
    CFRunLoopSourceInvalidate(source);
    CFRelease(source);
}

int main(void)
{
    pthread_t thread;
    event = calloc(1, 0x11000);
    pthread_create(&thread, NULL, bus, NULL);
    usleep(100000);
    expect("nothing without a list", !created && !lookups[1] && !lookups[3]);
    allow(1, 0x7777);
    expect("an unknown entry", !created);
    allow(2, WHEEL, MOUSE);
    expect("the wheel is opened, a mouse in the list is not", created == 1 && opens[1] == 1 && !opens[4] && devices[1]);

    struct device_start_params start = {devices[1]};
    __wine_unix_call_funcs[device_start](&start);
    on_loop(^{ uint8_t r[8] = {1}; reports[1](report_contexts[1], 0, NULL, 0, 1, r, 8); });
    expect("its reports arrive", inputs == 1);

    allow(3, WHEEL, STICK, XBOX);
    expect("the list grows: the wheel stays", created == 3 && opens[1] == 1 && opens[2] == 1 && !removed);
    expect("nothing listed becomes an XInput pad", !gamepads);
    start.device = devices[2];
    const uint64_t wheel = devices[1];
    allow(1, STICK);
    expect("the list shrinks: the others are closed", removed == 2 && closes[1] == 1 && closes[5] == 1 && !closes[2]);
    const CFAbsoluteTime before = CFAbsoluteTimeGetCurrent();
    struct device_remove_params gone = {wheel};
    __wine_unix_call_funcs[device_remove](&gone);
    expect("the PnP thread does not wait for the run loop", CFAbsoluteTimeGetCurrent() - before < 0.1);

    plugged &= ~(1 << 2);
    on_loop(^{ removals[2](NULL, 0, (void *)removal_devices[2]); });
    expect("an unplugged stick goes away", removed == 3 && closes[2] == 1);
    allow(2, STICK, WHEEL);
    expect("a device that comes back to the list is opened again", opens[1] == 2 && opens[2] == 1 && created == 4);
    allow(0);
    expect("no owner, no device", removed == 4 && closes[1] == 2 && closes[2] == 1);
    expect("the pad of the owner was never looked up", !lookups[3] && !opens[3]);
    iohid_bus_stop(NULL);
    usleep(200000);
    expect("the bus stops at once", !running);
    return failures;
}
