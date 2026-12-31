// SPDX-License-Identifier: GPL-3.0-only
/* One open physical device. See ready_hid_path for the ways in; READY_PATH_USB is in ready_usb.c. */
#include "ready_service_private.h"

#include <IOKit/IOCFPlugIn.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <unistd.h>

static bool flag(CFDictionaryRef state, CFStringRef key) {
    CFTypeRef value = CFDictionaryGetValue(state, key);
    return value && CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value);
}

ready_hid_clients ready_link_clients(io_service_t service) {
    ready_hid_clients result = {0};
    io_iterator_t children;
    if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &children)) return result;
    for (io_registry_entry_t child; (child = IOIteratorNext(children)); IOObjectRelease(child)) {
        if (!IOObjectConformsTo(child, "IOHIDLibUserClient")) continue;
        CFTypeRef state = IORegistryEntryCreateCFProperty(child, CFSTR("DebugState"), kCFAllocatorDefault, 0);
        CFTypeRef creator = IORegistryEntryCreateCFProperty(child, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
        int pid = 0;
        char text[128];
        if (creator && CFGetTypeID(creator) == CFStringGetTypeID() &&
            CFStringGetCString(creator, text, sizeof(text), kCFStringEncodingUTF8)) sscanf(text, "pid %d", &pid);
        if (pid && state && CFGetTypeID(state) == CFDictionaryGetTypeID() && flag(state, CFSTR("ClientOpened"))) {
            result.known = true;
            bool silenced = flag(state, CFSTR("ClientSeized"));
            if (pid == getpid()) {
                int options = 0;
                CFTypeRef number = CFDictionaryGetValue(state, CFSTR("ClientOptions"));
                if (number && CFGetTypeID(number) == CFNumberGetTypeID()) CFNumberGetValue(number, kCFNumberIntType, &options);
                result.ours_open = true;
                result.ours_silenced |= silenced;
                result.ours_exclusive |= !silenced && (options & (int)kIOHIDOptionsTypeSeizeDevice);
            } else {
                result.others++;
                result.others_silenced += silenced;
            }
        }
        if (state) CFRelease(state);
        if (creator) CFRelease(creator);
    }
    IOObjectRelease(children);
    return result;
}

static IOReturn open_path(ready_hid_link *link, io_service_t service, IOOptionBits options, ready_hid_path path) {
    memset(link, 0, sizeof(*link));
    IOReturn result;
    if (path == READY_PATH_DEVICE) {
        link->device = IOHIDDeviceCreate(kCFAllocatorDefault, service);
        if (!link->device) return kIOReturnNoResources;
        result = IOHIDDeviceOpen(link->device, options);
    } else {
        SInt32 score = 0;
        result = IOCreatePlugInInterfaceForService(service, kIOHIDDeviceUserClientTypeID, kIOCFPlugInInterfaceID,
                                                   &link->plugin, &score);
        if (result) return result;
        if ((*link->plugin)->QueryInterface(link->plugin, CFUUIDGetUUIDBytes(kIOHIDDeviceInterfaceID122),
                                            (LPVOID *)&link->legacy) || !link->legacy) {
            IODestroyPlugInInterface(link->plugin);
            link->plugin = NULL;
            return kIOReturnUnsupported;
        }
        result = (*link->legacy)->open(link->legacy, options);
    }
    link->path = path;
    link->options = options;
    link->service = service;
    IOObjectRetain(service);
    return result;
}

IOReturn ready_link_open(ready_hid_link *link, io_service_t service, bool exclusive, ready_hid_path path,
                         ready_hid_clients *clients) {
    IOOptionBits options = exclusive ? kIOHIDOptionsTypeSeizeDevice : kIOHIDOptionsTypeNone;
    IOReturn result = open_path(link, service, options, path == READY_PATH_LEGACY ? path : READY_PATH_DEVICE);
    *clients = ready_link_clients(service);
    bool ignored = !result && exclusive && clients->known && !clients->ours_exclusive && !clients->ours_silenced;
    bool refused = result && result != kIOReturnExclusiveAccess && result != kIOReturnNotPermitted;
    if (exclusive && path == READY_PATH_NONE && (ignored || refused)) {
        ready_hid_link second;
        IOReturn again = open_path(&second, service, options, READY_PATH_LEGACY);
        ready_hid_clients now = ready_link_clients(service);
        if (!again && (now.ours_exclusive || !now.known)) {
            ready_link_close(link);
            *link = second;
            *clients = ready_link_clients(service);
            return kIOReturnSuccess;
        }
        ready_link_close(&second);
        *clients = ready_link_clients(service);
    }
    /* Opened, but the kernel does not list us as the exclusive client. */
    if (ignored) return kIOReturnUnsupported;
    return result;
}

void ready_link_close(ready_hid_link *link) {
    if (link->usb) ready_usb_close(link);
    if (link->device) {
        IOHIDDeviceClose(link->device, link->options);
        CFRelease(link->device);
    }
    if (link->legacy) {
        (*link->legacy)->close(link->legacy);
        (*link->legacy)->Release(link->legacy);
    }
    if (link->plugin) IODestroyPlugInInterface(link->plugin);
    if (link->service) IOObjectRelease(link->service);
    memset(link, 0, sizeof(*link));
}

static void device_report(void *context, IOReturn result, void *sender, IOHIDReportType type, uint32_t id,
                          uint8_t *report, CFIndex size, uint64_t time) {
    (void)sender; (void)type; (void)id;
    if (result == kIOReturnSuccess && size > 0) ready_hid_report(context, report, (size_t)size, time);
}

/* This interface has no time stamp: arrival is when we see the report. */
static void legacy_report(void *context, IOReturn result, void *refcon, void *sender, uint32_t size) {
    (void)refcon; (void)sender;
    ready_device *device = context;
    if (result == kIOReturnSuccess && size) ready_hid_report(device, device->buffer, size, mach_absolute_time());
}

void ready_link_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) {
    if (link->path == READY_PATH_DEVICE) {
        IOHIDDeviceRegisterInputReportWithTimeStampCallback(link->device, device->buffer, sizeof(device->buffer),
                                                            device_report, device);
        IOHIDDeviceScheduleWithRunLoop(link->device, loop, kCFRunLoopDefaultMode);
    } else if (link->path == READY_PATH_LEGACY) {
        if (!link->legacy_source) (*link->legacy)->createAsyncEventSource(link->legacy, &link->legacy_source);
        if (link->legacy_source) CFRunLoopAddSource(loop, link->legacy_source, kCFRunLoopDefaultMode);
        (*link->legacy)->setInterruptReportHandlerCallback(link->legacy, device->buffer, sizeof(device->buffer),
                                                           legacy_report, device, NULL);
        (*link->legacy)->startAllQueues(link->legacy);
    } else if (link->path == READY_PATH_USB) {
        ready_usb_schedule(link, device, loop);
    }
}

void ready_link_unschedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) {
    if (link->path == READY_PATH_DEVICE) {
        IOHIDDeviceUnscheduleFromRunLoop(link->device, loop, kCFRunLoopDefaultMode);
        IOHIDDeviceRegisterInputReportWithTimeStampCallback(link->device, device->buffer, sizeof(device->buffer), NULL, device);
    } else if (link->path == READY_PATH_LEGACY) {
        (*link->legacy)->stopAllQueues(link->legacy);
        if (link->legacy_source) CFRunLoopRemoveSource(loop, link->legacy_source, kCFRunLoopDefaultMode);
    } else if (link->path == READY_PATH_USB) {
        ready_usb_unschedule(link, loop);
    }
}

IOReturn ready_link_output(ready_hid_link *link, const uint8_t *data, size_t size) {
    if (link->path == READY_PATH_DEVICE)
        return IOHIDDeviceSetReport(link->device, kIOHIDReportTypeOutput, data[0], data, (CFIndex)size);
    if (link->path == READY_PATH_LEGACY)
        return (*link->legacy)->setReport(link->legacy, kIOHIDReportTypeOutput, data[0], (void *)data, (uint32_t)size,
                                          1000, NULL, NULL, NULL);
    if (link->path == READY_PATH_USB) return ready_usb_output(link, data, size);
    return kIOReturnNotOpen;
}

size_t ready_link_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size) {
    memset(data, 0, size);
    data[0] = id;
    if (link->path == READY_PATH_DEVICE) {
        CFIndex length = (CFIndex)size;
        return IOHIDDeviceGetReport(link->device, kIOHIDReportTypeFeature, id, data, &length) ? 0 : (size_t)length;
    }
    if (link->path == READY_PATH_LEGACY) {
        uint32_t length = (uint32_t)size;
        return (*link->legacy)->getReport(link->legacy, kIOHIDReportTypeFeature, id, data, &length, 1000, NULL, NULL, NULL)
            ? 0 : length;
    }
    if (link->path == READY_PATH_USB) return ready_usb_feature(link, id, data, size);
    return 0;
}
