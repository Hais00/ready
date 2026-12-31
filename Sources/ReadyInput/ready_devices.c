// SPDX-License-Identifier: GPL-3.0-only
/* Physical controllers: discovery, access modes, first reports. Everything
 * here may be slow (Bluetooth feature reports take tens of milliseconds, the
 * helper's capture of a USB device longer), so it has its own thread. */
#include "ready_service_private.h"
#include "ready_pad_ring.h"

#include <IOKit/IOKitLib.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct {
    ready_input_service *service;
    unsigned tick;
    IONotificationPortRef port;
    io_iterator_t matched[3], terminated[3];
    bool discover;             /* false: only the pads that software adds */
} ready_finder;

/* ---- Registry ---- */

static long number(io_service_t service, CFStringRef key) {
    long value = 0;
    CFTypeRef property = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (property && CFGetTypeID(property) == CFNumberGetTypeID()) CFNumberGetValue(property, kCFNumberLongType, &value);
    if (property) CFRelease(property);
    return value;
}

static bool boolean(io_service_t service, CFStringRef key) {
    CFTypeRef property = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool value = property && CFGetTypeID(property) == CFBooleanGetTypeID() && CFBooleanGetValue(property);
    if (property) CFRelease(property);
    return value;
}

static void string(io_service_t service, CFStringRef key, char *out, CFIndex size) {
    out[0] = 0;
    CFTypeRef property = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (property && CFGetTypeID(property) == CFStringGetTypeID()) CFStringGetCString(property, out, size, kCFStringEncodingUTF8);
    if (property) CFRelease(property);
}

/* Other programs' software controllers, never ours to take. */
static bool is_virtual(io_service_t service, const char *transport, long vendor, long product) {
    return boolean(service, CFSTR("HIDVirtualDevice")) || !strcasecmp(transport, kIOHIDTransportVirtualValue) ||
           IOObjectConformsTo(service, "AppleSyntheticGameController") ||
           (vendor == 0x28de && product == 0x11ff);       /* Steam's virtual gamepad */
}

/* FNV-1a: the saved key tells pads apart without storing their address. */
static uint64_t hash(const void *data, size_t size) {
    uint64_t value = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++) value = (value ^ ((const uint8_t *)data)[i]) * 0x100000001b3ull;
    return value;
}

static size_t feature(ready_device *device, uint8_t id, uint8_t *data, size_t size) {
    size_t length = 0;
    pthread_mutex_lock(&device->io);
    if (device->link.path) length = ready_link_feature(&device->link, id, data, size);
    else if (device->operations && device->operations->feature)
        length = device->operations->feature(device->operations_context, id, data, size);
    pthread_mutex_unlock(&device->io);
    return length > size ? 0 : length;
}

/* The Bluetooth address, which the Sony pads tell on both transports, so a pad
 * keeps its settings when the cable is plugged in. */
static bool address(ready_device *device, const char *serial, uint8_t out[6]) {
    unsigned b[6];
    if (sscanf(serial, "%2x%*[:-]%2x%*[:-]%2x%*[:-]%2x%*[:-]%2x%*[:-]%2x", b, b + 1, b + 2, b + 3, b + 4, b + 5) == 6) {
        for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
        return true;
    }
    if (device->decoder.transport == READY_TRANSPORT_BLUETOOTH) return false;
    uint8_t report[64];
    uint8_t id = device->decoder.family == READY_FAMILY_DUALSENSE ? 0x09 :
                 device->decoder.family == READY_FAMILY_DUALSHOCK4 ? 0x12 : 0;
    if (!id || feature(device, id, report, id == 0x09 ? 20 : 16) < 7) return false;
    for (int i = 0; i < 6; i++) out[i] = report[6 - i];
    return true;
}

static void address_key(const ready_device *device, const uint8_t mac[6], char key[64]) {
    snprintf(key, 64, "%04x%04x-%016llx", device->vendor, device->product, hash(mac, 6));
}

/* Before the link opens: with the USB path the entry goes away. */
static void read_registry(ready_device *device, io_service_t service) {
    device->location = (uint32_t)number(service, CFSTR(kIOHIDLocationIDKey));
    string(service, CFSTR(kIOHIDSerialNumberKey), device->serial, sizeof(device->serial));
}

/* The same in every mode: the address comes through whichever link is open. */
static void make_key(ready_device *device) {
    const char *serial = device->serial;
    uint8_t mac[6] = {0};
    device->unique_key = address(device, serial, mac) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
    if (device->unique_key) address_key(device, mac, device->key);
    else if (serial[0])
        snprintf(device->key, sizeof(device->key), "%04x%04x-%016llx", device->vendor, device->product, hash(serial, strlen(serial)));
    else
        snprintf(device->key, sizeof(device->key), "%04x%04x-at-%08lx", device->vendor, device->product,
                 (unsigned long)device->location);
}

/* Calibration of the motion sensors, which also makes a DualSense or a DualShock 4
 * leave the short Bluetooth report for the full one, and the firmware version. */
static void prepare_switch(ready_device *device) {
    atomic_store(&device->handshaking, true);        /* its reports are answers, not input */
    ready_decoder calibrated = {0};
    ready_switch_result result = ready_switch_handshake(device, &calibrated);
    ready_device_set_decoder(device, &calibrated);
    atomic_store(&device->forget, true);
    atomic_store(&device->handshaking, false);
    device->handshake_failed = !result.answered;
    device->handshake_time = mach_absolute_time();
    if (!result.answered) return;                    /* if it sends reports anyway, the first one shows the pad */
    char key[64];
    address_key(device, result.address, key);
    /* Over USB every one of these pads has the same serial number. */
    if (result.has_address && !device->unique_key) ready_device_rekey(device, key);
    else ready_device_appear(device);
    ready_output_wake(device->service);
}

void ready_device_prepare(ready_device *device) {
    ready_controller_family family = device->decoder.family;
    if (device->access == READY_ACCESS_DENIED || device->standby) return;
    if (device->decoder.switch_pro) { prepare_switch(device); return; }
    if (family != READY_FAMILY_DUALSENSE && family != READY_FAMILY_DUALSHOCK4) return;
    bool bluetooth = device->decoder.transport == READY_TRANSPORT_BLUETOOTH;
    uint8_t id = family == READY_FAMILY_DUALSHOCK4 && !bluetooth ? 0x02 : 0x05;
    uint8_t report[64];
    for (int attempt = 0; attempt < 3; attempt++) {
        size_t size = feature(device, id, report, id == 0x02 ? 37 : 41);
        ready_decoder calibrated = {0};
        if (size && ready_motion_parse(family, bluetooth, report, size, &calibrated.motion)) {
            ready_device_set_decoder(device, &calibrated);
            break;
        }
    }
    if (family == READY_FAMILY_DUALSENSE) {
        bool v2 = ready_is_dualsense_edge(device->vendor, device->product);
        if (!v2 && feature(device, 0x20, report, 64) >= 46) v2 = ready_le16(report + 44) >= 0x0215;
        pthread_mutex_lock(&device->io);
        device->output_state.vibration_v2 = v2;
        pthread_mutex_unlock(&device->io);
    }
}

/* ---- App Nap ---- */

/* A launcher behind a full-screen game would be napped. The activity asks only
 * for that (the display and the system may sleep), and only with a pad in use. */
static void set_awake(ready_input_service *service, bool awake) {
    if (awake == (service->activity != NULL)) return;
    Class process_class = objc_getClass("NSProcessInfo"), string_class = objc_getClass("NSString");
    if (!process_class || !string_class) return;
    void *pool = ((void *(*)(Class, SEL))objc_msgSend)(objc_getClass("NSAutoreleasePool"), sel_getUid("new"));
    id info = ((id (*)(Class, SEL))objc_msgSend)(process_class, sel_getUid("processInfo"));
    if (awake) {
        const uint64_t options = (0x00ffffffull & ~(1ull << 20)) | 0xff00000000ull; /* user initiated, idle sleep allowed, latency critical */
        id reason = ((id (*)(Class, SEL, const char *))objc_msgSend)(string_class, sel_getUid("stringWithUTF8String:"), "Controller in use");
        id token = ((id (*)(id, SEL, uint64_t, id))objc_msgSend)(info, sel_getUid("beginActivityWithOptions:reason:"), options, reason);
        service->activity = ((void *(*)(id, SEL))objc_msgSend)(token, sel_getUid("retain"));
    } else {
        ((void (*)(id, SEL, id))objc_msgSend)(info, sel_getUid("endActivity:"), (id)service->activity);
        ((void (*)(id, SEL))objc_msgSend)((id)service->activity, sel_getUid("release"));
        service->activity = NULL;
    }
    ((void (*)(void *, SEL))objc_msgSend)(pool, sel_getUid("drain"));
}

/* Topology held. */
void ready_devices_update_awake(ready_input_service *service) {
    bool used = false;
    pthread_mutex_lock(&service->lock);
    for (int i = 0; i < READY_DEVICES; i++)
        if (service->devices[i] && service->devices[i]->access != READY_ACCESS_DENIED) used = true;
    pthread_mutex_unlock(&service->lock);
    set_awake(service, used);
}

/* ---- Opening ---- */

/* macOS asks the user before a program may read a device that is also a keyboard
 * (some pads declare one). Asking once is right; asking every second is not. */
static bool may_open(io_service_t service) {
    return !boolean(service, CFSTR("RequiresTCCAuthorization")) ||
           IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) != kIOHIDAccessTypeDenied;
}

static bool permitted(io_service_t service) {
    return !boolean(service, CFSTR("RequiresTCCAuthorization")) ||
           IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) == kIOHIDAccessTypeGranted;
}

ready_controller_mode ready_input_mode_for(bool exclusive, uint16_t vendor, uint16_t product,
                                           ready_controller_transport transport, bool usb_available) {
    if (!exclusive) return READY_MODE_SHARED;
    if (usb_available && transport == READY_TRANSPORT_USB && ready_pad_capturable(vendor, product)) return READY_MODE_USB;
    return READY_MODE_HID;
}

static ready_controller_mode wanted_mode(const ready_device *device) {
    const ready_input_service *service = device->service;
    return ready_input_mode_for(atomic_load(&service->exclusive), device->vendor, device->product, device->decoder.transport,
                                service->has_usb && !device->usb_refused);
}

static io_service_t service_of(uint64_t identifier) {
    return IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(identifier));
}

static void set_access(ready_device *device, ready_controller_access access, bool confirmed, int error,
                       ready_controller_mode mode, const char *fallback) {
    pthread_mutex_lock(&device->service->lock);
    device->access = access;
    device->confirmed = confirmed;
    device->error = error;
    device->mode = mode;
    if (fallback) strlcpy(device->fallback, fallback, sizeof(device->fallback));
    pthread_mutex_unlock(&device->service->lock);
}

/* The output thread and feature reports see the link only once it is whole. */
static void install(ready_device *device, const ready_hid_link *link) {
    pthread_mutex_lock(&device->io);
    device->link = *link;
    pthread_mutex_unlock(&device->io);
}

/* Opens the link of the mode the pad should be in; its link is closed. The USB path
 * only with `usb`: a new pad is first opened through HID, which reads the address its
 * key is made of, and then goes over. If the helper fails the pad is seized through
 * HID, with the reason in `fallback`. Returns false when the helper took the device
 * and failed after macOS had let go of it: there is no HID entry to open until macOS
 * makes a new one (ready_devices_adopt). */
static bool open_link(ready_device *device, io_service_t service, bool usb) {
    ready_input_service *owner = device->service;
    ready_controller_mode mode = wanted_mode(device);
    char reason[sizeof(device->fallback)] = "";
    ready_hid_link link;
    memset(&link, 0, sizeof(link));
    if (mode == READY_MODE_USB && usb) {
        IOReturn result = ready_usb_open(&link, &owner->usb, device->location, device->vendor, device->product,
                                         reason, sizeof(reason));
        if (!result) {
            install(device, &link);
            device->entry_gone = true;               /* macOS's HID entry goes away with the device */
            set_access(device, READY_ACCESS_EXCLUSIVE, true, 0, READY_MODE_USB, "");
            return true;
        }
        device->usb_refused = true;
        io_service_t still = service_of(device->entry);
        if (!still) {
            set_access(device, READY_ACCESS_EXCLUSIVE, false, result, READY_MODE_HID, reason);
            return false;
        }
        IOObjectRelease(still);
    }
    if (mode == READY_MODE_USB) mode = READY_MODE_HID;
    bool exclusive = mode == READY_MODE_HID;
    ready_hid_clients clients = {0};
    IOReturn result = kIOReturnNotPermitted;
    if (may_open(service)) result = ready_link_open(&link, service, exclusive, READY_PATH_NONE, &clients);
    ready_controller_access access = exclusive ? READY_ACCESS_EXCLUSIVE : READY_ACCESS_SHARED;
    if (result == kIOReturnExclusiveAccess || (!result && clients.ours_silenced)) {
        /* Another program has it exclusively: the kernel sends us nothing. */
        result = kIOReturnExclusiveAccess;
        ready_link_close(&link);
        access = READY_ACCESS_DENIED;
    } else if (result && exclusive && result != kIOReturnNotPermitted) {
        ready_link_close(&link);
        IOReturn shared = ready_link_open(&link, service, false, READY_PATH_NONE, &clients);
        access = shared ? READY_ACCESS_DENIED : READY_ACCESS_SHARED;
        if (shared) { result = shared; ready_link_close(&link); }
    } else if (result) {
        ready_link_close(&link);
        access = READY_ACCESS_DENIED;
    }
    install(device, &link);
    /* A reason stays while the pad is seized instead of being held by the helper. */
    const char *fallback = reason[0] ? reason : exclusive && device->usb_refused ? NULL : "";
    set_access(device, access, access == READY_ACCESS_EXCLUSIVE && clients.known && clients.ours_exclusive, result,
               access == READY_ACCESS_SHARED ? READY_MODE_SHARED : mode, fallback);
    return true;
}

static void go_usb(ready_device *device);

/* The list on the bus of the devices that are not ours, topology held. */
static bool others_replace(ready_input_service *service, uint64_t from, uint64_t to) {
    struct ready_input_bus *bus = service->bus;
    for (unsigned i = 0; i < READY_INPUT_OTHERS; i++) {
        if (atomic_load(&bus->others[i]) != from) continue;
        atomic_store(&bus->others[i], to);
        atomic_fetch_add_explicit(&bus->others_generation, 1, memory_order_release);
        ready_bus_signal(bus);
        return true;
    }
    return false;
}

static bool others_has(ready_input_service *service, uint64_t identifier) {
    for (unsigned i = 0; i < READY_INPUT_OTHERS; i++) if (atomic_load(&service->bus->others[i]) == identifier) return true;
    return false;
}

void ready_devices_open(ready_input_service *service, io_service_t entry, uint16_t vendor, uint16_t product,
                        ready_controller_transport transport, const uint8_t *descriptor, size_t size) {
    ready_device *device = ready_device_create(service, vendor, product, transport, descriptor, size);
    if (!device) return;
    IORegistryEntryGetRegistryEntryID(entry, &device->entry);
    string(entry, CFSTR(kIOHIDProductKey), device->name, sizeof(device->name));
    if (!device->name[0]) strlcpy(device->name, "Controller", sizeof(device->name));
    read_registry(device, entry);
    open_link(device, entry, false);
    make_key(device);
    pthread_mutex_lock(&service->topology);
    if (ready_device_attach(device)) {
        ready_device_prepare(device);
        go_usb(device);
    } else {
        ready_device_release(device);
    }
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}

void ready_devices_add(ready_input_service *service, io_service_t entry) {
    uint64_t identifier = 0;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    pthread_mutex_lock(&service->topology);
    bool known = others_has(service, identifier);
    for (int i = 0; i < READY_DEVICES; i++) if (service->devices[i] && service->devices[i]->entry == identifier) known = true;
    pthread_mutex_unlock(&service->topology);
    if (known) return;

    long vendor = number(entry, CFSTR(kIOHIDVendorIDKey)), product = number(entry, CFSTR(kIOHIDProductIDKey));
    char transport[64];
    string(entry, CFSTR(kIOHIDTransportKey), transport, sizeof(transport));
    if (is_virtual(entry, transport, vendor, product)) return;
    ready_controller_transport kind = !strncasecmp(transport, "Bluetooth", 9) ? READY_TRANSPORT_BLUETOOTH :
                                      !strcasecmp(transport, "USB") ? READY_TRANSPORT_USB : READY_TRANSPORT_OTHER;
    if (kind == READY_TRANSPORT_USB &&
        ready_devices_adopt(service, entry, (uint16_t)vendor, (uint16_t)product, kind,
                            (uint32_t)number(entry, CFSTR(kIOHIDLocationIDKey)))) return;
    CFTypeRef descriptor = IORegistryEntryCreateCFProperty(entry, CFSTR(kIOHIDReportDescriptorKey), kCFAllocatorDefault, 0);
    bool readable = descriptor && CFGetTypeID(descriptor) == CFDataGetTypeID();
    const uint8_t *bytes = readable ? CFDataGetBytePtr(descriptor) : NULL;
    size_t size = readable ? (size_t)CFDataGetLength(descriptor) : 0;
    bool gamepad = number(entry, CFSTR(kIOHIDPrimaryUsagePageKey)) == kHIDPage_GenericDesktop &&
                   number(entry, CFSTR(kIOHIDPrimaryUsageKey)) == kHIDUsage_GD_GamePad;
    if (ready_claims_pad((uint16_t)vendor, (uint16_t)product, gamepad, bytes, size)) {
        ready_devices_open(service, entry, (uint16_t)vendor, (uint16_t)product, kind, bytes, size);
    } else {
        /* Wheels, flight sticks, 3D mice: Windows games know them better than a pad made of them. */
        pthread_mutex_lock(&service->topology);
        others_replace(service, 0, identifier);
        pthread_mutex_unlock(&service->topology);
    }
    if (descriptor) CFRelease(descriptor);
}

void ready_devices_remove(ready_input_service *service, uint64_t identifier) {
    pthread_mutex_lock(&service->topology);
    others_replace(service, identifier, 0);
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->devices[i];
        /* Not with a held USB device: the helper tells when it is unplugged. */
        if (!device || device->entry != identifier || device->entry_gone) continue;
        atomic_store(&device->quiet, true);
        ready_device_detach(device);
    }
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}

/* A pad that we hold and cannot read is worse than none: macOS may understand it. */
void ready_devices_check(ready_input_service *service) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t limit = 2000000000ull * base.denom / base.numer;
    pthread_mutex_lock(&service->topology);
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->devices[i];
        if (!device || !atomic_load(&device->ready) || atomic_load(&device->decoded) || atomic_load(&device->handshaking)) continue;
        uint64_t now = mach_absolute_time();
        uint32_t undecoded = atomic_load(&device->undecoded);
        if (undecoded >= 10 && now - atomic_load(&device->undecoded_since) > limit) ready_device_deny(device, kIOReturnUnsupported, true);
        else if (!undecoded && device->handshake_failed && now - device->handshake_time > limit) ready_device_deny(device, kIOReturnNotResponding, true);
    }
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}

static void matched(void *context, io_iterator_t iterator) {
    for (io_service_t entry; (entry = IOIteratorNext(iterator)); IOObjectRelease(entry))
        ready_devices_add(((ready_finder *)context)->service, entry);
}

static void terminated(void *context, io_iterator_t iterator) {
    for (io_service_t entry; (entry = IOIteratorNext(iterator)); IOObjectRelease(entry)) {
        uint64_t identifier = 0;
        if (!IORegistryEntryGetRegistryEntryID(entry, &identifier)) ready_devices_remove(((ready_finder *)context)->service, identifier);
    }
}

/* No link until macOS makes the HID entry of a USB device the helper gave back. The
 * pad stays where it is for the game, at rest. */
static void await_entry(ready_device *device) {
    device->awaiting = true;
    device->entry_gone = true;
    device->awaiting_since = mach_absolute_time();
    ready_controllers_changed(device->service);
}

/* The link is closed and the device paused. */
static void reopen_on(ready_device *device, io_service_t entry) {
    if (!open_link(device, entry, true)) { await_entry(device); return; }
    if (device->access == READY_ACCESS_DENIED) { ready_device_deny(device, device->error, false); return; }
    atomic_store(&device->forget, true);             /* macOS may have set its own lights meanwhile */
    ready_device_resume(device);
    ready_device_prepare(device);
    ready_output_wake(device->service);
    ready_controllers_changed(device->service);
}

/* Moves a pad between the modes (shared, seized, held by the helper) without the game
 * seeing a disconnection; it keeps its id, key and calibration. First of all nothing
 * is pressed any more: what the player does while the link is closed is lost,
 * releases included. Topology held. */
static void reopen(ready_device *device) {
    if (device->awaiting) return;                    /* ready_devices_adopt opens it */
    bool from_usb = device->link.path == READY_PATH_USB;
    io_service_t entry = 0;
    if (!from_usb && !(entry = service_of(device->entry))) return; /* unplugged: its termination follows */
    ready_device_pause(device);
    pthread_mutex_lock(&device->io);
    ready_link_close(&device->link);                 /* USB: back to macOS */
    pthread_mutex_unlock(&device->io);
    if (from_usb) {
        /* macOS makes a new HID entry once its driver has the device again, unless
         * the capture left the old one in place. */
        if (!(entry = service_of(device->entry))) { await_entry(device); return; }
        device->entry_gone = false;
    }
    reopen_on(device, entry);
    IOObjectRelease(entry);
}

/* A Sony pad on USB that should be held by the helper and is open through HID. */
static void go_usb(ready_device *device) {
    if (device->access != READY_ACCESS_DENIED && !device->awaiting && device->mode != READY_MODE_USB &&
        wanted_mode(device) == READY_MODE_USB) reopen(device);
}

bool ready_devices_adopt(ready_input_service *service, io_service_t entry, uint16_t vendor, uint16_t product,
                         ready_controller_transport transport, uint32_t location) {
    uint64_t identifier = 0;
    IORegistryEntryGetRegistryEntryID(entry, &identifier);
    pthread_mutex_lock(&service->topology);
    ready_device *found = NULL;
    for (int i = 0; i < READY_DEVICES && !found; i++) {
        ready_device *device = service->devices[i];
        if (device && device->awaiting && device->vendor == vendor && device->product == product &&
            device->decoder.transport == transport && device->location == location) found = device;
    }
    if (found) {
        found->entry = identifier;
        found->awaiting = false;
        found->entry_gone = false;
        reopen_on(found, entry);
        ready_devices_update_awake(service);
    }
    pthread_mutex_unlock(&service->topology);
    return found != NULL;
}

/* A held USB device that stopped: unplugged, or the helper let go of it. Also gives up
 * on a pad whose HID entry does not come back. Topology held. */
static void check_usb(ready_input_service *service) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t patience = 5000000000ull * base.denom / base.numer;
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->devices[i];
        if (!device) continue;
        if (device->awaiting && mach_absolute_time() - device->awaiting_since > patience) {
            atomic_store(&device->quiet, true);
            ready_device_detach(device);
            continue;
        }
        if (device->link.path != READY_PATH_USB) continue;
        int error = 0;
        uint32_t state = ready_usb_state(&device->link, &error);
        if (state == READY_PAD_RING_HELD) continue;
        if (state == READY_PAD_RING_GONE) {
            atomic_store(&device->quiet, true);
            ready_device_detach(device);
            continue;
        }
        char reason[sizeof(device->fallback)];
        if (state == READY_PAD_RING_FAILED)
            snprintf(reason, sizeof(reason), "Il collegamento USB ha dato un errore (%08x): il controller è in esclusiva tramite HID, senza 1000 Hz.", (unsigned)error);
        else
            snprintf(reason, sizeof(reason), "Il servizio di Ready ha lasciato il controller: è in esclusiva tramite HID, senza 1000 Hz.");
        pthread_mutex_lock(&service->lock);
        strlcpy(device->fallback, reason, sizeof(device->fallback));
        pthread_mutex_unlock(&service->lock);
        device->usb_refused = true;
        reopen(device);
    }
}

/* A denied pad can be had now: the same object, so that it keeps its id. Its key is
 * made again, because the address of a pad is read through the link. */
static void revive(ready_device *device, io_service_t entry) {
    ready_device_withdraw(device);
    device->given_up = false;
    read_registry(device, entry);
    open_link(device, entry, false);
    make_key(device);
    ready_device_attach(device);
    ready_device_prepare(device);
    go_usb(device);
}

/* Devices that are not as they should be: another program may have let them go,
 * or the user may have given the permission. */
static void retry(ready_finder *finder, bool all) {
    ready_input_service *service = finder->service;
    pthread_mutex_lock(&service->topology);
    for (int i = 0; i < READY_DEVICES; i++) {
        ready_device *device = service->devices[i];
        if (!device || !device->entry || device->awaiting) continue;
        bool exclusive = atomic_load(&service->exclusive);
        /* Asked again: the helper gets another chance. */
        if (all) device->usb_refused = false;
        bool wrong = device->access == READY_ACCESS_DENIED || device->mode != wanted_mode(device);
        if (!wrong) continue;
        /* Shared although exclusive was asked: refused for good, unless the user asks again. */
        if (!all && device->access == READY_ACCESS_SHARED) continue;
        if (device->access != READY_ACCESS_DENIED) { reopen(device); continue; }
        if (device->given_up && !all) continue;
        /* Try quietly first: the launcher must not see it come and go every 2 seconds. */
        io_service_t entry = service_of(device->entry);
        bool worth = entry && (device->error != kIOReturnNotPermitted || permitted(entry));
        if (worth) {
            ready_hid_link link;
            ready_hid_clients clients = ready_link_clients(entry);
            worth = !clients.others_silenced;        /* somebody still holds it */
            if (worth) {
                worth = !ready_link_open(&link, entry, exclusive, READY_PATH_NONE, &clients) && !clients.ours_silenced;
                ready_link_close(&link);
            }
        }
        if (worth) revive(device, entry);
        if (entry) IOObjectRelease(entry);
    }
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}

static void usb_look(ready_input_service *service) {
    atomic_store(&service->usb_check, false);
    pthread_mutex_lock(&service->topology);
    check_usb(service);
    ready_devices_update_awake(service);
    pthread_mutex_unlock(&service->topology);
}

static void timer(CFRunLoopTimerRef ref, void *context) {
    (void)ref;
    ready_finder *finder = context;
    ready_devices_check(finder->service);
    usb_look(finder->service);
    if (finder->tick++ & 1) retry(finder, false);
}

static void control_perform(void *context) {
    ready_finder *finder = context;
    ready_input_service *service = finder->service;
    if (atomic_load(&service->control_stopping)) { CFRunLoopStop(CFRunLoopGetCurrent()); return; }
    if (atomic_load(&service->usb_check)) usb_look(service);
    if (atomic_exchange(&service->retry_all, false)) retry(finder, true);
}

static void *control_main(void *context) {
    ready_finder *finder = context;
    ready_input_service *service = finder->service;
    pthread_setname_np("ready.input.control");
    service->control_loop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(service->control_loop, service->control_source, kCFRunLoopDefaultMode);
    finder->port = IONotificationPortCreate(kIOMainPortDefault);
    CFRunLoopAddSource(service->control_loop, IONotificationPortGetRunLoopSource(finder->port), kCFRunLoopDefaultMode);
    CFRunLoopTimerContext timer_context = { .info = finder };
    CFRunLoopTimerRef tick = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1, 1, 0, 0, timer, &timer_context);
    CFRunLoopTimerSetTolerance(tick, 0.25);
    CFRunLoopAddTimer(service->control_loop, tick, kCFRunLoopDefaultMode);
    dispatch_semaphore_signal(service->started);

    static const int usages[3] = { kHIDUsage_GD_GamePad, kHIDUsage_GD_Joystick, kHIDUsage_GD_MultiAxisController };
    for (int i = 0; finder->discover && i < 3; i++) {
        int page = kHIDPage_GenericDesktop;
        CFNumberRef page_number = CFNumberCreate(NULL, kCFNumberIntType, &page), usage = CFNumberCreate(NULL, kCFNumberIntType, &usages[i]);
        const void *keys[] = { CFSTR(kIOHIDDeviceUsagePageKey), CFSTR(kIOHIDDeviceUsageKey) }, *values[] = { page_number, usage };
        CFDictionaryRef pair = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFArrayRef pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
        CFMutableDictionaryRef matching = IOServiceMatching(kIOHIDDeviceKey);
        CFDictionarySetValue(matching, CFSTR(kIOHIDDeviceUsagePairsKey), pairs);
        CFRetain(matching);                          /* each registration consumes one */
        if (!IOServiceAddMatchingNotification(finder->port, kIOTerminatedNotification, matching, terminated, finder, &finder->terminated[i]))
            terminated(finder, finder->terminated[i]);
        if (!IOServiceAddMatchingNotification(finder->port, kIOFirstMatchNotification, matching, matched, finder, &finder->matched[i]))
            matched(finder, finder->matched[i]);
        CFRelease(pairs); CFRelease(pair); CFRelease(page_number); CFRelease(usage);
    }
    while (!atomic_load(&service->control_stopping)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1e10, false);

    CFRunLoopTimerInvalidate(tick);
    CFRelease(tick);
    for (int i = 0; i < 3; i++) {
        if (finder->matched[i]) IOObjectRelease(finder->matched[i]);
        if (finder->terminated[i]) IOObjectRelease(finder->terminated[i]);
    }
    IONotificationPortDestroy(finder->port);
    return NULL;
}

static void finder_release(const void *finder) { free((void *)finder); }

bool ready_devices_start(ready_input_service *service, bool discover) {
    ready_finder *finder = calloc(1, sizeof(*finder));
    if (!finder) return false;
    finder->service = service;
    finder->discover = discover;
    CFRunLoopSourceContext source = { .info = finder, .perform = control_perform, .release = finder_release };
    service->control_source = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &source);
    if (pthread_create(&service->control_thread, NULL, control_main, finder)) return false;
    dispatch_semaphore_wait(service->started, DISPATCH_TIME_FOREVER);
    return true;
}

static void control_signal(ready_input_service *service) {
    CFRunLoopSourceSignal(service->control_source);
    CFRunLoopWakeUp(service->control_loop);
}

void ready_devices_stop(ready_input_service *service) {
    atomic_store(&service->control_stopping, true);
    control_signal(service);
    pthread_join(service->control_thread, NULL);
}

void ready_input_service_set_exclusive(ready_input_service *service, bool exclusive) {
    if (atomic_exchange(&service->exclusive, exclusive) == exclusive || !service->control_source) return;
    atomic_store(&service->retry_all, true);
    control_signal(service);
}

void ready_devices_usb_stopped(ready_input_service *service) {
    if (atomic_exchange(&service->usb_check, true) || !service->control_source) return;
    control_signal(service);
}
