// SPDX-License-Identifier: GPL-3.0-only
/* READY_PATH_USB: a Sony pad whose whole USB device the root helper holds. Its
 * reports come through the input ring of ready_pad_ring.h with the time the
 * transfer completed, and go to ready_hid_report as IOHID's would: decoders,
 * calibration and bus see no difference. Output reports go through the output ring,
 * feature reports through the provider's control transfers. */
#include "ready_service_private.h"
#include "ready_pad_ring.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

struct ready_usb_link {
    struct ready_pad_shared *shared;
    int      wake_in, wake_out;       /* the helper wakes us, we wake the helper */
    uint32_t location;
    ready_usb_provider provider;
    /* HID thread. */
    ready_device *device;
    uint64_t tail;
    CFFileDescriptorRef watch;
    CFRunLoopSourceRef  watch_source;
    _Atomic bool closed;              /* the helper closed its end of the pipe */
};

static void close_quietly(int fd) { if (fd >= 0) close(fd); }

IOReturn ready_usb_open(ready_hid_link *link, const ready_usb_provider *provider, uint32_t location,
                        uint16_t vendor, uint16_t product, char *reason, size_t reason_size) {
    memset(link, 0, sizeof(*link));
    reason[0] = 0;
    if (!provider || !provider->capture) {
        snprintf(reason, reason_size, "Il servizio di Ready per l’USB non c’è.");
        return kIOReturnUnsupported;
    }
    int memory = -1, wake_in = -1, wake_out = -1;
    if (!provider->capture(provider->context, location, &memory, &wake_in, &wake_out, reason, reason_size)) {
        close_quietly(memory); close_quietly(wake_in); close_quietly(wake_out);
        if (!reason[0]) snprintf(reason, reason_size, "Il servizio di Ready non ha preso il controller.");
        return kIOReturnNotPermitted;
    }
    /* Exactly the size of the structure: st_size of shared memory is rounded to pages. */
    struct ready_pad_shared *shared = MAP_FAILED;
    if (memory >= 0 && wake_in >= 0 && wake_out >= 0)
        shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0);
    close_quietly(memory);
    IOReturn result = kIOReturnSuccess;
    if (shared == MAP_FAILED) {
        shared = NULL;
        snprintf(reason, reason_size, "Il servizio di Ready ha risposto senza la memoria condivisa.");
        result = kIOReturnBadArgument;
    } else if (shared->magic != READY_PAD_RING_MAGIC || shared->version != READY_PAD_RING_VERSION ||
               shared->size != sizeof(*shared)) {
        snprintf(reason, reason_size, "Il servizio di Ready usa un altro formato (versione %u): aggiornalo.",
                 shared->magic == READY_PAD_RING_MAGIC ? shared->version : 0);
        result = kIOReturnUnsupported;
    } else if (shared->vendor != vendor || shared->product != product) {
        snprintf(reason, reason_size, "Il servizio di Ready ha preso un altro dispositivo (%04x:%04x).",
                 shared->vendor, shared->product);
        result = kIOReturnNoDevice;
    } else if (atomic_load(&shared->state) != READY_PAD_RING_HELD) {
        snprintf(reason, reason_size, "Il servizio di Ready ha già lasciato il controller (errore %08x).",
                 (unsigned)shared->error);
        result = kIOReturnNotAttached;
    }
    ready_usb_link *usb = result ? NULL : calloc(1, sizeof(*usb));
    if (!result && !usb) result = kIOReturnNoMemory;
    if (result) {
        if (shared) munmap(shared, sizeof(*shared));
        close_quietly(wake_in); close_quietly(wake_out);
        if (provider->release) provider->release(provider->context, location);
        return result;
    }
    /* Neither side ever waits on a pipe: a full one already holds a wake-up. */
    for (int i = 0; i < 2; i++) {
        int fd = i ? wake_out : wake_in;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    usb->shared = shared;
    usb->wake_in = wake_in;
    usb->wake_out = wake_out;
    usb->location = location;
    usb->provider = *provider;
    usb->tail = atomic_load(&shared->input.head);    /* from now on */
    link->usb = usb;
    link->path = READY_PATH_USB;
    return kIOReturnSuccess;
}

void ready_usb_close(ready_hid_link *link) {
    ready_usb_link *usb = link->usb;
    if (!usb) return;
    if (usb->watch) {                                  /* unscheduled first as a rule; never left behind */
        CFFileDescriptorInvalidate(usb->watch);
        CFRelease(usb->watch);
    }
    if (usb->watch_source) CFRelease(usb->watch_source);
    if (usb->provider.release) usb->provider.release(usb->provider.context, usb->location);
    munmap(usb->shared, sizeof(*usb->shared));
    close(usb->wake_in);
    close(usb->wake_out);
    free(usb);
    link->usb = NULL;
}

/* HID thread: every report up to head, then asleep until the helper writes to the pipe.
 * `waiting` goes up before the last look, so a report published in between always
 * comes with a wake-up. ready_pad_ring_get also says 0 while the helper is in the middle
 * of a slot: that one comes with the next wake-up too, so nothing here ever spins on it
 * (a helper that died mid-write must not hold the HID thread). */
static void drain(ready_usb_link *usb) {
    struct ready_pad_ring *ring = &usb->shared->input;
    uint8_t sink[64];
    ssize_t got;
    while ((got = read(usb->wake_in, sink, sizeof(sink))) > 0) {}
    if (got == 0) atomic_store(&usb->closed, true);
    atomic_store_explicit(&ring->waiting, 0, memory_order_relaxed);
    struct ready_pad_slot slot;
    for (bool asleep = false;;) {
        while (ready_pad_ring_get(ring, &usb->tail, &slot))
            if (slot.length) ready_hid_report(usb->device, slot.data, slot.length, slot.mach_time);
        if (asleep) break;
        atomic_store_explicit(&ring->waiting, 1, memory_order_seq_cst);
        asleep = true;                                 /* one more look, now that the helper will wake us */
    }
    if (atomic_load(&usb->closed) || atomic_load(&usb->shared->state) != READY_PAD_RING_HELD) {
        atomic_store_explicit(&ring->waiting, 0, memory_order_relaxed);
        ready_devices_usb_stopped(usb->device->service);
        return;                                        /* a closed pipe would wake us forever */
    }
    CFFileDescriptorEnableCallBacks(usb->watch, kCFFileDescriptorReadCallBack);
}

static void woken(CFFileDescriptorRef watch, CFOptionFlags flags, void *info) {
    (void)watch; (void)flags;
    drain(info);
}

void ready_usb_schedule(ready_hid_link *link, ready_device *device, CFRunLoopRef loop) {
    ready_usb_link *usb = link->usb;
    if (!usb || usb->watch) return;
    usb->device = device;
    CFFileDescriptorContext context = { .info = usb };
    usb->watch = CFFileDescriptorCreate(kCFAllocatorDefault, usb->wake_in, false, woken, &context);
    if (!usb->watch) return;
    usb->watch_source = CFFileDescriptorCreateRunLoopSource(kCFAllocatorDefault, usb->watch, 0);
    if (usb->watch_source) CFRunLoopAddSource(loop, usb->watch_source, kCFRunLoopDefaultMode);
    /* What came while nobody listened is old. Not drained here: the device may not be
     * ready yet. A report published before `waiting` goes up is read with the next one,
     * and Sony pads never stop reporting. */
    usb->tail = atomic_load(&usb->shared->input.head);
    atomic_store_explicit(&usb->shared->input.waiting, 1, memory_order_seq_cst);
    CFFileDescriptorEnableCallBacks(usb->watch, kCFFileDescriptorReadCallBack);
}

void ready_usb_unschedule(ready_hid_link *link, CFRunLoopRef loop) {
    ready_usb_link *usb = link->usb;
    if (!usb) return;
    atomic_store(&usb->shared->input.waiting, 0);
    if (usb->watch_source) {
        CFRunLoopRemoveSource(loop, usb->watch_source, kCFRunLoopDefaultMode);
        CFRelease(usb->watch_source);
        usb->watch_source = NULL;
    }
    if (usb->watch) {
        CFFileDescriptorInvalidate(usb->watch);
        CFRelease(usb->watch);
        usb->watch = NULL;
    }
}

/* io held: one writer. */
IOReturn ready_usb_output(ready_hid_link *link, const uint8_t *data, size_t size) {
    ready_usb_link *usb = link->usb;
    if (!usb || atomic_load(&usb->shared->state) != READY_PAD_RING_HELD || atomic_load(&usb->closed)) return kIOReturnNotAttached;
    if (!size || size > READY_PAD_REPORT_MAX) return kIOReturnBadArgument;
    if (ready_pad_ring_put(&usb->shared->output, data, (uint32_t)size, mach_absolute_time())) {
        uint8_t one = 1;
        if (write(usb->wake_out, &one, 1) < 0 && errno != EAGAIN) return kIOReturnNotResponding;
    }
    return kIOReturnSuccess;
}

/* GET_REPORT of a Feature report on endpoint 0: report ID first, as IOHID returns it. */
size_t ready_usb_feature(ready_hid_link *link, uint8_t id, uint8_t *data, size_t size) {
    ready_usb_link *usb = link->usb;
    if (!usb || !usb->provider.control || size > 0xffff) return 0;
    uint8_t interface = usb->shared->interface_number;
    const uint8_t setup[8] = { 0xa1, 0x01, id, 0x03, interface, 0, (uint8_t)size, (uint8_t)(size >> 8) };
    long length = usb->provider.control(usb->provider.context, usb->location, setup, NULL, 0, data, size);
    return length > 0 && (size_t)length <= size ? (size_t)length : 0;
}

uint32_t ready_usb_state(ready_hid_link *link, int *error) {
    ready_usb_link *usb = link->usb;
    *error = 0;
    if (!usb) return READY_PAD_RING_RELEASED;
    uint32_t state = atomic_load(&usb->shared->state);
    if (state == READY_PAD_RING_FAILED) *error = usb->shared->error;
    if (state == READY_PAD_RING_HELD && atomic_load(&usb->closed)) return READY_PAD_RING_RELEASED;
    return state;
}
