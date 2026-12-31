/* SPDX-License-Identifier: MIT
 * Direct client of the OpenPCI DEXT. See ready_openpci.h. */
#include "ready_openpci.h"
#include "ready_dma_policy.h"
#include <extgpu/extgpu_driver_abi.h>
#include <extgpu/private_irq_mailbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DIRECT_BAR_CHALLENGE UINT32_C(0x7e00)
#define DIRECT_BAR_AUTHORIZE UINT32_C(0x7e10)
#define DIRECT_BAR_RETIRE UINT32_C(0x7e11)

struct opci_mapping { opci_device *device; uint32_t bar; uint64_t address, size, generation; };
struct opci_buffer {
    opci_device *device;
    opci_dma_coverage coverage;
    opci_buffer *next;
    uintptr_t host;
    uint64_t charge;
    bool unsafe, dynamic, released;
#ifdef READY_DMA_LAB
    struct ready_dma_share *shares;
    uint64_t lease_serial;
#endif
};
struct opci_irq {
    opci_device *device;
    os_unfair_lock lock;
    uint64_t generation;
    bool armed, stopping, retirement_started;
    /* Shared delivery: the driver publishes pending bits in a mapped page and
     * keeps notifying; no call into the driver per interrupt. */
    bool shared;
    uint64_t mailbox_address;
    struct openpci_irq_mailbox *mailbox;
    opci_irq_callback callback;
    void *context;
    IONotificationPortRef port;
    dispatch_queue_t queue;
    dispatch_source_t source;
    dispatch_semaphore_t cancelled;
};
struct opci_device {
    pthread_mutex_t lock;
    io_connect_t connection;
    uint64_t registry_id, pci_registry_id;
    IONotificationPortRef removal_port;
    io_object_t removal_interest;
    uintptr_t removal_token;
    uint64_t generation, capabilities, max_dma_regions, max_dma_bytes;
    bool protocol_valid, claimed, ownership_uncertain, closed;
    bool challenge_issued, authorized, retired;
    uint32_t bar_mask, bar_cache_attempted;
    opci_buffer *buffers;
    const opci_buffer *dynamic_window; /* set once the DEXT admits dynamic regions */
    size_t buffer_count;
    uint64_t dma_bytes, dma_charged, dma_peak, dma_refused, dma_uncertain, dma_retired, dext_budget;
    bool dma_started, dma_fault;
    opci_irq *irq;
    opci_error error;
    struct sim_dext *sim; /* READY_OPENPCI_SIM: simulated driver, no hardware */
    /* Group (slot) reset domain pinned at claim for functions without FLR:
     * bridge, display and audio PCI registry IDs. */
    uint64_t group_scope[3];
    bool group_pinned;
    uint32_t group_selector; /* WARM_RELEASE_VM_GROUP or its no-bus-reset QUIESCE form */
};
#include "ready_openpci_sim.inc"

/* ------------------------------------------------------------------ basics */
static void check_pci_removal(const opci_device *d);
static opci_status from_kern(kern_return_t kr)
{
    switch (kr) {
    case KERN_SUCCESS: return OPCI_OK;
    case kIOReturnUnsupported: return OPCI_E_UNSUPPORTED;
    case kIOReturnBusy: case kIOReturnExclusiveAccess: case kIOReturnStillOpen: return OPCI_E_BUSY;
    case kIOReturnNoDevice: case kIOReturnNotFound: return OPCI_E_NOT_FOUND;
    case kIOReturnBadArgument: return OPCI_E_ARGUMENT;
    case kIOReturnNoMemory: return OPCI_E_MEMORY;
    case kIOReturnNotOpen: return OPCI_E_NOT_CLAIMED;
    default: return OPCI_E_IO;
    }
}
static opci_status fail(opci_device *d, opci_status status, kern_return_t native, const char *operation)
{
    /* A transport failure can beat delivery of the termination message.
     * Verify the PCI function without reading config space or a BAR. */
    if (native == kIOReturnNoDevice || native == kIOReturnNotAttached || native == MACH_SEND_INVALID_DEST)
        check_pci_removal(d);
    d->error.status = status;
    d->error.native_code = (int32_t)native;
    snprintf(d->error.operation, sizeof(d->error.operation), "%s", operation);
    return status;
}
static opci_status call(opci_device *d, uint32_t selector, const uint64_t *in, uint32_t count,
                        uint64_t *out, uint32_t expected, const char *operation)
{
    uint32_t returned = expected;
    const kern_return_t kr = d->sim ? sim_call(d->sim, selector, in, count, out, out ? &returned : NULL)
                                    : IOConnectCallScalarMethod(d->connection, selector, in, count, out, out ? &returned : NULL);
    if (kr != KERN_SUCCESS) return fail(d, from_kern(kr), kr, operation);
    if (returned != expected) return fail(d, OPCI_E_PROTOCOL, 0, operation);
    return fail(d, OPCI_OK, 0, operation);
}
/* Negative claim/release replies the driver returns before changing ownership. */
static bool preflight_refusal(kern_return_t native)
{
    switch (native) {
    case kIOReturnBadArgument: case kIOReturnUnsupported: case kIOReturnBusy: case kIOReturnExclusiveAccess:
    case kIOReturnNoMemory: case kIOReturnNotReady: case kIOReturnNotPermitted: case kIOReturnNotOpen:
    case kIOReturnNotAttached: case kIOReturnNoDevice: case kIOReturnNotFound:
        return true;
    default:
        return false;
    }
}

static opci_status query(opci_device *d)
{
    d->protocol_valid = false;
    const uint64_t in[3] = {EXTGPU_PROTOCOL_MAJOR, EXTGPU_PROTOCOL_MINIMUM_MINOR, EXTGPU_PROTOCOL_FINGERPRINT};
    uint64_t out[8] = {0};
    opci_status st = call(d, EXTGPU_SELECTOR_QUERY_PROTOCOL, in, 3, out, 8, "QueryProtocol");
    if (st != OPCI_OK) return st;
    if (out[0] != EXTGPU_PROTOCOL_MAJOR || out[1] < in[1] || !out[2] || out[7] != EXTGPU_PROTOCOL_FINGERPRINT ||
        !(out[3] & EXTGPU_CAP_GENERATION) || out[4] > EXTGPU_MAX_DMA_REGIONS)
        return fail(d, OPCI_E_PROTOCOL, 0, "QueryProtocol.values");
    if (out[3] & EXTGPU_STATE_QUARANTINED) {
        d->capabilities = out[3];
        return fail(d, OPCI_E_UNSAFE, 0, "QueryProtocol.quarantined");
    }
    d->generation = out[2];
    d->capabilities = out[3];
    d->max_dma_regions = out[4];
    d->dext_budget = out[5];
    d->max_dma_bytes = ready_dma_limit(out[5], d->claimed ? d->max_dma_bytes : READY_DMA_PROJECT);
    d->protocol_valid = true;
    return OPCI_OK;
}
static opci_status ready(opci_device *d, uint64_t capabilities, bool claim)
{
    if (d->closed) return fail(d, OPCI_E_UNSAFE, 0, "connection.closed");
    if (!d->protocol_valid) return fail(d, OPCI_E_STALE, 0, "protocol.invalid");
    if ((d->capabilities & capabilities) != capabilities) return fail(d, OPCI_E_UNSUPPORTED, 0, "capability.absent");
    if (claim && !d->claimed) return fail(d, OPCI_E_NOT_CLAIMED, 0, "claim.required");
    if (claim && d->ownership_uncertain) return fail(d, OPCI_E_UNSAFE, 0, "claim.ownership_uncertain");
    return OPCI_OK;
}
static bool live_resources(const opci_device *d) { return d->bar_mask || d->buffer_count || d->irq; }

/* ---------------------------------------------------------------- discovery */
static uint32_t registry_u32(io_registry_entry_t entry, CFStringRef name)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    uint32_t result = 0;
    if (value && CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength(value) >= 4) {
        const UInt8 *b = CFDataGetBytePtr(value);
        result = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    } else if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue(value, kCFNumberSInt64Type, &n) && n >= 0 && n <= UINT32_MAX) result = (uint32_t)n;
    }
    if (value) CFRelease(value);
    return result;
}
static bool is_driver_endpoint(io_service_t service)
{
    CFTypeRef cls = IORegistryEntryCreateCFProperty(service, CFSTR("IOUserClass"), kCFAllocatorDefault, 0);
    bool match = cls && CFGetTypeID(cls) == CFStringGetTypeID() && CFEqual(cls, CFSTR(EXTGPU_DRIVER_CLASS));
    if (cls) CFRelease(cls);
    if (match) { /* reset companions are private driver services */
        CFTypeRef role = IORegistryEntryCreateCFProperty(service, CFSTR("OpenPCIResetCompanion"), kCFAllocatorDefault, 0);
        if (role == kCFBooleanTrue) match = false;
        if (role) CFRelease(role);
    }
    return match;
}
static opci_device_info describe(io_service_t service)
{
    opci_device_info info = {0};
    (void)IORegistryEntryGetRegistryEntryID(service, &info.registry_id);
    io_registry_entry_t entry = service;
    IOObjectRetain(entry);
    for (unsigned depth = 0; depth < 128; ++depth) {
        if (IOObjectConformsTo(entry, "IOPCIDevice")) {
            (void)IORegistryEntryGetRegistryEntryID(entry, &info.pci_registry_id);
            info.vendor_id = (uint16_t)registry_u32(entry, CFSTR("vendor-id"));
            info.device_id = (uint16_t)registry_u32(entry, CFSTR("device-id"));
            break;
        }
        io_registry_entry_t parent = IO_OBJECT_NULL;
        const kern_return_t kr = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        entry = IO_OBJECT_NULL;
        if (kr != KERN_SUCCESS || !parent) break;
        entry = parent;
    }
    if (entry) IOObjectRelease(entry);
    return info;
}
static opci_status opci_find_matching(uint16_t vendor_id, uint64_t pci_registry_id, opci_device_info *out)
{
    if (!out) return OPCI_E_ARGUMENT;
    memset(out, 0, sizeof(*out));
    const struct sim_profile *simulated = sim_profile_selected();
    const char *sim_env = getenv("READY_OPENPCI_SIM");
    if (simulated || (sim_env && *sim_env && strcmp(sim_env, "0"))) {
        /* Simulation never enumerates real endpoints. */
        if (!simulated || (vendor_id && simulated->vendor != vendor_id)) return OPCI_E_NOT_FOUND;
        const opci_device_info info = sim_info(simulated);
        if (pci_registry_id && info.pci_registry_id != pci_registry_id) return OPCI_E_NOT_FOUND;
        *out = info;
        return OPCI_OK;
    }
    io_iterator_t iterator = IO_OBJECT_NULL;
    const kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUserService"), &iterator);
    if (kr != KERN_SUCCESS) return from_kern(kr);
    opci_status st = OPCI_E_NOT_FOUND;
    for (io_service_t service; (service = IOIteratorNext(iterator));) {
        if (st != OPCI_OK && is_driver_endpoint(service)) {
            const opci_device_info info = describe(service);
            const bool vendor_matches = vendor_id ? info.vendor_id == vendor_id
                : info.vendor_id == 0x10de || info.vendor_id == 0x1002;
            if (vendor_matches && info.pci_registry_id && info.pci_registry_id != info.registry_id &&
                (!pci_registry_id || info.pci_registry_id == pci_registry_id)) {
                *out = info;
                st = OPCI_OK;
            }
        }
        IOObjectRelease(service);
    }
    IOObjectRelease(iterator);
    return st;
}
opci_status opci_find(uint16_t vendor_id, opci_device_info *out)
{
    return opci_find_matching(vendor_id, 0, out);
}

opci_status opci_find_gpu_at_pci(uint16_t vendor_id, uint64_t pci_registry_id, opci_device_info *out)
{
    if (!pci_registry_id) return OPCI_E_ARGUMENT;
    return opci_find_matching(vendor_id, pci_registry_id, out);
}

opci_status opci_find_gpu(opci_device_info *out)
{
    /* The first endpoint of a GPU vendor Ready drives: NVIDIA, then AMD. */
    static const uint16_t vendors[] = {0x10de, 0x1002};
    opci_status st = OPCI_E_NOT_FOUND;
    for (size_t i = 0; i < sizeof(vendors) / sizeof(vendors[0]) && st != OPCI_OK; ++i) st = opci_find(vendors[i], out);
    return st;
}
bool opci_simulated(const opci_device *d) { return d && d->sim; }
opci_status opci_open(const opci_device_info *info, opci_device **out)
{
    if (!info || !info->registry_id || !out) return OPCI_E_ARGUMENT;
    *out = NULL;
    if (info->registry_id == SIM_REGISTRY_ID) {
        const struct sim_profile *profile = sim_profile_selected();
        struct sim_dext *sim = profile ? sim_get_device(profile) : NULL;
        if (!sim) return OPCI_E_NOT_FOUND;
        static bool registered;
        if (!registered) { registered = true; atexit(sim_atexit); }
        opci_device *d = calloc(1, sizeof(*d));
        if (!d || pthread_mutex_init(&d->lock, NULL)) { free(d); return OPCI_E_MEMORY; }
        d->sim = sim;
        d->registry_id = info->registry_id;
        d->pci_registry_id = info->pci_registry_id;
        const opci_status st = query(d);
        if (st != OPCI_OK) { pthread_mutex_destroy(&d->lock); free(d); return st; }
        *out = d;
        return OPCI_OK;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(info->registry_id));
    if (!service) return OPCI_E_NOT_FOUND;
    const opci_device_info now = describe(service);
    if (!is_driver_endpoint(service) || now.registry_id != info->registry_id ||
        now.pci_registry_id != info->pci_registry_id) {
        IOObjectRelease(service);
        return OPCI_E_NOT_FOUND;
    }
    opci_device *d = calloc(1, sizeof(*d));
    if (!d || pthread_mutex_init(&d->lock, NULL)) { free(d); IOObjectRelease(service); return OPCI_E_MEMORY; }
    const kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &d->connection);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) { pthread_mutex_destroy(&d->lock); free(d); return from_kern(kr); }
    d->registry_id = info->registry_id;
    d->pci_registry_id = info->pci_registry_id;
    const opci_status st = query(d);
    if (st != OPCI_OK) {
        IOServiceClose(d->connection);
        pthread_mutex_destroy(&d->lock);
        free(d);
        return st;
    }
    *out = d;
    return OPCI_OK;
}
opci_status opci_close(opci_device **device)
{
    if (!device || !*device) return OPCI_E_ARGUMENT;
    opci_device *d = *device;
    pthread_mutex_lock(&d->lock);
    if (d->claimed || live_resources(d)) { pthread_mutex_unlock(&d->lock); return OPCI_E_BUSY; }
    /* IOServiceClose consumes the connect reference even when it fails. */
    const kern_return_t kr = d->sim ? KERN_SUCCESS : IOServiceClose(d->connection);
    d->closed = true;
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_destroy(&d->lock);
    free(d);
    *device = NULL;
    return kr == KERN_SUCCESS ? OPCI_OK : from_kern(kr);
}
void opci_last_error(const opci_device *d, opci_error *out) { if (d && out) *out = d->error; }
uint64_t opci_generation(const opci_device *d) { return d ? d->generation : 0; }
uint64_t opci_max_dma_regions(const opci_device *d) { return d ? d->max_dma_regions : 0; }
uint64_t opci_max_dma_bytes(const opci_device *d) { return d ? d->max_dma_bytes : 0; }
bool opci_quarantined(const opci_device *d) { return d && (d->capabilities & EXTGPU_STATE_QUARANTINED); }

/* -------------------------------------------------------------- direct BAR */
opci_status opci_direct_bar_challenge(opci_device *d, uint64_t challenge[3])
{
    if (!d || !challenge) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, 0, false);
    if (st == OPCI_OK && (d->claimed || d->challenge_issued)) st = fail(d, OPCI_E_BUSY, 0, "DirectBAR.challenge_state");
    uint64_t reply[3] = {0};
    if (st == OPCI_OK) st = call(d, DIRECT_BAR_CHALLENGE, NULL, 0, reply, 3, "DirectBAR.challenge");
    if (st == OPCI_OK && reply[2] != d->generation) st = fail(d, OPCI_E_STALE, 0, "DirectBAR.challenge_generation");
    if (st == OPCI_OK) { memcpy(challenge, reply, sizeof(reply)); d->challenge_issued = true; }
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_direct_bar_authorize(opci_device *d, const uint64_t signature[8])
{
    if (!d || !signature) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, 0, false);
    if (st == OPCI_OK && (d->claimed || !d->challenge_issued || d->authorized))
        st = fail(d, OPCI_E_BUSY, 0, "DirectBAR.authorize_state");
    if (st == OPCI_OK) st = call(d, DIRECT_BAR_AUTHORIZE, signature, 8, NULL, 0, "DirectBAR.authorize");
    if (st == OPCI_OK) d->authorized = true;
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_direct_bar_retire(opci_device *d, const uint64_t signature[8])
{
    if (!d || !signature) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, 0, true);
    if (st == OPCI_OK && (!d->authorized || d->retired || d->bar_mask))
        st = fail(d, OPCI_E_BUSY, 0, "DirectBAR.retire_state");
    if (st == OPCI_OK) st = call(d, DIRECT_BAR_RETIRE, signature, 8, NULL, 0, "DirectBAR.retire");
    if (st == OPCI_OK) d->retired = true;
    pthread_mutex_unlock(&d->lock);
    return st;
}

/* --------------------------------------------------------------- ownership */
/* One Linux GPU owner per process. Never give IOKit an opci_device pointer:
 * notifications already queued when we release can outlive that allocation,
 * even across a new claim of the same card. */
static _Atomic uintptr_t next_token;
static _Atomic uintptr_t active_token;

static void pci_removed(uintptr_t token)
{
    if (!token || !atomic_compare_exchange_strong(&active_token, &token, 0)) return;

    /* LKL, the ICD and the resident game can all touch direct BAR aliases.
     * Do not take a lock, log, signal Wine or run the normal release path:
     * even emergency_release can touch the missing device. SessionManager
     * recognises this status when the owner is a separate game process. */
    _exit(173);
}

static void pci_interest(void *context, io_service_t service, natural_t message, void *argument)
{
    (void)service;
    (void)argument;
    if (message == kIOMessageServiceIsTerminated) pci_removed((uintptr_t)context);
}

static void check_pci_removal(const opci_device *d)
{
    if (!d->removal_token) return;
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IORegistryEntryIDMatching(d->pci_registry_id), &iter)
        != KERN_SUCCESS || !iter) return;
    io_service_t pci = IOIteratorNext(iter);
    if (!pci && IOIteratorIsValid(iter)) pci_removed(d->removal_token);
    if (pci) IOObjectRelease(pci);
    IOObjectRelease(iter);
}

static void stop_removal_watch(opci_device *d)
{
    if (!d->removal_token) return;
    uintptr_t token = d->removal_token;
    atomic_compare_exchange_strong(&active_token, &token, 0);
    if (d->removal_interest) IOObjectRelease(d->removal_interest);
    if (d->removal_port) IONotificationPortDestroy(d->removal_port);
    d->removal_token = 0;
    d->removal_interest = IO_OBJECT_NULL;
    d->removal_port = NULL;
}

static opci_status start_removal_watch(opci_device *d)
{
    if (d->sim) return OPCI_OK;
    /* Scope the subscription to the exact PCI function backing OpenPCI.
     * Monitor hotplug, another GPU and DEXT updates are separate events. */
    if (!d->pci_registry_id) return fail(d, OPCI_E_NOT_FOUND, kIOReturnNoDevice, "Claim.pci_identity");
    io_service_t pci = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(d->pci_registry_id));
    if (!pci) return fail(d, OPCI_E_NOT_FOUND, kIOReturnNoDevice, "Claim.pci_missing");
    const uintptr_t token = atomic_fetch_add(&next_token, 1) + 1;
    uintptr_t idle = 0;
    if (!token || !atomic_compare_exchange_strong(&active_token, &idle, token)) {
        IOObjectRelease(pci);
        return fail(d, OPCI_E_BUSY, kIOReturnBusy, "Claim.pci_watch_busy");
    }
    d->removal_token = token;
    d->removal_port = IONotificationPortCreate(kIOMainPortDefault);
    kern_return_t kr = kIOReturnNoMemory;
    if (d->removal_port) {
        /* AppKit and the LKL worker can both be blocked in driver calls. */
        IONotificationPortSetDispatchQueue(d->removal_port, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        kr = IOServiceAddInterestNotification(d->removal_port, pci, kIOGeneralInterest, pci_interest,
                                              (void *)token, &d->removal_interest);
    }
    IOObjectRelease(pci);
    if (kr != KERN_SUCCESS) {
        stop_removal_watch(d);
        return fail(d, from_kern(kr), kr, "Claim.pci_watch");
    }
    /* Cover a removal between lookup and notification registration. */
    check_pci_removal(d);
    return OPCI_OK;
}

/* Reserve the one owner before Claim, including simulation. An unknown
 * reply must never allow another function to establish a second budget.
 * The authoritative table remains on the device. Readers never wait for
 * driver I/O, and the lifetime lock is never held while calling the DEXT. */
static pthread_mutex_t dma_view_lock = PTHREAD_MUTEX_INITIALIZER;
static opci_device *dma_view;
static bool reserve_dma_owner(opci_device *d)
{
    pthread_mutex_lock(&dma_view_lock);
    const bool vacant = !dma_view;
    if (vacant) dma_view = d;
    pthread_mutex_unlock(&dma_view_lock);
    return vacant;
}

static void release_dma_owner(opci_device *d)
{
    pthread_mutex_lock(&dma_view_lock);
    if (dma_view == d) dma_view = NULL;
    pthread_mutex_unlock(&dma_view_lock);
}

int ready_linux_gpu_dma_status_v1(opci_dma_stats *out, size_t size)
{
    if (!out || size != sizeof(*out)) return OPCI_E_ARGUMENT;
    *out = (opci_dma_stats){0};
    if (pthread_mutex_trylock(&dma_view_lock)) return OPCI_E_BUSY;
    const opci_status st = dma_view ? opci_dma_snapshot(dma_view, out) : OPCI_E_NOT_CLAIMED;
    pthread_mutex_unlock(&dma_view_lock);
    return st;
}

opci_status opci_claim(opci_device *d)
{
    if (!d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    if (d->claimed || !reserve_dma_owner(d)) {
        opci_status status = fail(d, d->ownership_uncertain ? OPCI_E_UNSAFE : OPCI_E_BUSY, 0, "Claim.state");
        pthread_mutex_unlock(&d->lock);
        return status;
    }
    opci_status st = query(d);
    if (st == OPCI_OK) st = ready(d, EXTGPU_CAP_EXCLUSIVE_CLAIM, false);
    if (st == OPCI_OK) st = start_removal_watch(d);
    if (st == OPCI_OK) {
        st = call(d, EXTGPU_SELECTOR_CLAIM, NULL, 0, NULL, 0, "Claim");
        if (st == OPCI_OK) {
            d->claimed = true;
            d->ownership_uncertain = false;
            d->dma_started = d->dma_fault = false;
            d->dma_peak = d->dma_refused = d->dma_uncertain = d->dma_retired = 0;
        }
        else if (!preflight_refusal(d->error.native_code)) {
            /* An unknown reply may follow a successful claim. */
            d->claimed = true;
            d->ownership_uncertain = true;
            st = fail(d, OPCI_E_UNSAFE, d->error.native_code, "Claim.ownership_uncertain");
        }
        if (!d->claimed) stop_removal_watch(d);
    }
    if (!d->claimed) release_dma_owner(d);
    pthread_mutex_unlock(&d->lock);
    return st;
}
/* Before any DMA registration on this claim: the byte budget the DEXT admits. */
opci_status opci_set_dma_budget(opci_device *d, uint64_t bytes)
{
    if (!d || !bytes) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = d->claimed ? ready(d, 0, true)
                                : fail(d, OPCI_E_NOT_CLAIMED, 0, "DMABudget.no_claim");
    if (st == OPCI_OK) {
        if (d->dma_started || d->buffer_count || d->dma_fault)
            st = fail(d, OPCI_E_BUSY, 0, "DMABudget.started");
        else if (bytes > d->max_dma_bytes || bytes > READY_DMA_PLATFORM)
            st = fail(d, OPCI_E_CAPACITY, 0, "DMABudget.limit");
        else d->max_dma_bytes = bytes;
    }
    if (st == OPCI_OK && bytes < d->dext_budget && (d->capabilities & EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET)) {
        const uint64_t in[EXTGPU_DMA_BUDGET_WORDS] = {d->generation, bytes};
        uint64_t out[EXTGPU_DMA_BUDGET_WORDS] = {0};
        st = call(d, EXTGPU_SELECTOR_SET_DMA_BUDGET, in, EXTGPU_DMA_BUDGET_WORDS, out, EXTGPU_DMA_BUDGET_WORDS,
                  "DMABudget");
        if (st == OPCI_OK && (out[0] != in[0] || out[1] != bytes)) st = fail(d, OPCI_E_PROTOCOL, 0, "DMABudget.reply");
        if (st == OPCI_OK) d->dext_budget = bytes;
        else if (st == OPCI_E_UNSUPPORTED) st = OPCI_OK; /* local ceiling remains mandatory */
        else d->dma_fault = true;
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_raise_dma_budget(opci_device *d, uint64_t bytes)
{
    if (!d || !bytes) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = d->claimed ? ready(d, EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET, true)
                                : fail(d, OPCI_E_NOT_CLAIMED, 0, "DMARaise.no_claim");
    if (st == OPCI_OK) {
        if (d->dma_started || d->buffer_count || d->dma_fault)
            st = fail(d, OPCI_E_BUSY, 0, "DMARaise.started");
        else if (bytes > READY_DMA_PLATFORM) st = fail(d, OPCI_E_CAPACITY, 0, "DMARaise.limit");
    }
    if (st == OPCI_OK && bytes > d->dext_budget) {
        const uint64_t in[EXTGPU_DMA_BUDGET_WORDS] = {d->generation, bytes};
        uint64_t out[EXTGPU_DMA_BUDGET_WORDS] = {0};
        st = call(d, EXTGPU_SELECTOR_SET_DMA_BUDGET, in, EXTGPU_DMA_BUDGET_WORDS, out, EXTGPU_DMA_BUDGET_WORDS,
                  "DMARaise");
        if (st == OPCI_OK && (out[0] != in[0] || out[1] != bytes)) st = fail(d, OPCI_E_PROTOCOL, 0, "DMARaise.reply");
        if (st == OPCI_OK) d->max_dma_bytes = d->dext_budget = bytes;
        else if (st != OPCI_E_UNSUPPORTED) d->dma_fault = true;
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_release(opci_device *d)
{
    if (!d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = d->claimed ? OPCI_OK : fail(d, OPCI_E_NOT_CLAIMED, 0, "Release.no_claim");
    if (st == OPCI_OK && live_resources(d)) st = fail(d, OPCI_E_BUSY, 0, "Release.live_resources");
    if (st == OPCI_OK) st = query(d);
    if (st == OPCI_OK) st = ready(d, EXTGPU_CAP_SAFE_RELEASE, false);
    const bool sent = st == OPCI_OK;
    if (sent) st = call(d, EXTGPU_SELECTOR_RELEASE_OWNER, &d->generation, 1, NULL, 0, "ReleaseOwner");
    if (st == OPCI_OK) {
        d->claimed = false;
        d->protocol_valid = false;
        release_dma_owner(d);
        stop_removal_watch(d);
    }
    else if (sent && !preflight_refusal(d->error.native_code)) {
        d->ownership_uncertain = true;
        d->protocol_valid = false;
        st = fail(d, OPCI_E_UNSAFE, d->error.native_code, "Release.unacknowledged");
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_flr_preflight(opci_device *d)
{
    if (!d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_WARM_VM_FLR_RELEASE | EXTGPU_CAP_VM_FLR_PREFLIGHT, true);
    if (st == OPCI_OK && (live_resources(d) || d->bar_cache_attempted))
        st = fail(d, OPCI_E_BUSY, 0, "VMFLR.requires_pristine_claim");
    uint64_t reply[EXTGPU_FLR_PREFLIGHT_REPLY_WORDS] = {0};
    if (st == OPCI_OK)
        st = call(d, EXTGPU_SELECTOR_VM_FLR_PREFLIGHT, &d->generation, 1, reply, EXTGPU_FLR_PREFLIGHT_REPLY_WORDS,
                  "VMFLR.preflight");
    if (st == OPCI_OK && (reply[0] != d->generation || reply[1] != d->pci_registry_id || reply[2] > 1))
        st = fail(d, OPCI_E_PROTOCOL, 0, "VMFLR.preflight_mismatch");
    if (st == OPCI_OK && !reply[2]) st = fail(d, OPCI_E_UNSUPPORTED, 0, "VMFLR.endpoint_not_advertised");
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_restore_bars(opci_device *d)
{
    if (!d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_RESTORE_BARS | EXTGPU_CAP_ASSIGNED_BAR_RESTORE, true);
    if (st == OPCI_OK && (live_resources(d) || d->bar_cache_attempted))
        st = fail(d, OPCI_E_BUSY, 0, "RestoreBARs.requires_pristine_claim");
    const uint64_t in[EXTGPU_RESTORE_BARS_WORDS] = {d->generation, d->pci_registry_id};
    uint64_t reply[EXTGPU_RESTORE_BARS_WORDS] = {0};
    if (st == OPCI_OK)
        st = call(d, EXTGPU_SELECTOR_RESTORE_BARS, in, EXTGPU_RESTORE_BARS_WORDS, reply, EXTGPU_RESTORE_BARS_WORDS,
                  "RestoreBARs");
    if (st == OPCI_OK && memcmp(in, reply, sizeof(in))) st = fail(d, OPCI_E_PROTOCOL, 0, "RestoreBARs.reply_mismatch");
    pthread_mutex_unlock(&d->lock);
    return st;
}

/* ------------------------------------------------------------ config, MMIO */
static bool config_width(uint32_t offset, uint32_t width)
{ return (width == 1 || width == 2 || width == 4) && offset % width == 0 && offset <= 4096 - width; }

opci_status opci_config_read(opci_device *d, uint32_t offset, uint32_t width, uint32_t *value)
{
    if (!d || !value || !config_width(offset, width)) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    const uint64_t in[2] = {offset, width};
    uint64_t out = 0;
    opci_status st = ready(d, EXTGPU_CAP_CONFIG_READ, true);
    if (st == OPCI_OK) st = call(d, EXTGPU_SELECTOR_CONFIG_READ, in, 2, &out, 1, "ConfigRead");
    const uint64_t mask = width == 4 ? UINT32_MAX : (UINT64_C(1) << (width * 8)) - 1;
    if (st == OPCI_OK && out > mask) st = fail(d, OPCI_E_PROTOCOL, 0, "ConfigRead.width");
    if (st == OPCI_OK) *value = (uint32_t)out;
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_config_write(opci_device *d, uint32_t offset, uint32_t width, uint32_t value)
{
    if (!d || !config_width(offset, width) || (width < 4 && value >= (UINT32_C(1) << (width * 8))))
        return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    const uint64_t in[3] = {offset, width, value};
    opci_status st = ready(d, EXTGPU_CAP_CONFIG_WRITE, true);
    if (st == OPCI_OK) st = call(d, EXTGPU_SELECTOR_CONFIG_WRITE, in, 3, NULL, 0, "ConfigWrite");
    pthread_mutex_unlock(&d->lock);
    return st;
}
static opci_status mmio(opci_device *d, uint32_t index, uint64_t offset, uint32_t width, uint64_t *value, bool write)
{
    if (!d || index > UINT8_MAX || !value || !(width == 1 || width == 2 || width == 4 || width == 8) ||
        offset % width)
        return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    const uint64_t in[4] = {index, offset, width, *value};
    opci_status st = ready(d, EXTGPU_CAP_BAR, true);
    if (st == OPCI_OK)
        st = call(d, write ? EXTGPU_SELECTOR_MMIO_WRITE : EXTGPU_SELECTOR_MMIO_READ, in, write ? 4 : 3,
                  write ? NULL : value, write ? 0 : 1, write ? "MMIOWrite" : "MMIORead");
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_mmio_read(opci_device *d, uint32_t index, uint64_t offset, uint32_t width, uint64_t *value)
{ uint64_t v = 0; opci_status st = mmio(d, index, offset, width, &v, false); if (st == OPCI_OK && value) *value = v; return st; }
opci_status opci_mmio_write(opci_device *d, uint32_t index, uint64_t offset, uint32_t width, uint64_t value)
{ return mmio(d, index, offset, width, &value, true); }

/* -------------------------------------------------------------------- BARs */
static opci_status bar_info_locked(opci_device *d, uint32_t bar, opci_bar_info *info)
{
    const uint64_t in = bar;
    uint64_t out[3] = {0};
    opci_status st = ready(d, EXTGPU_CAP_BAR, true);
    if (st == OPCI_OK) st = call(d, EXTGPU_SELECTOR_GET_BAR_INFO, &in, 1, out, 3, "GetBARInfo");
    if (st == OPCI_OK && (out[0] > UINT8_MAX || !out[1] || out[2] > UINT8_MAX))
        st = fail(d, OPCI_E_PROTOCOL, 0, "GetBARInfo.values");
    if (st == OPCI_OK) *info = (opci_bar_info){bar, (uint32_t)out[0], (uint32_t)out[2], out[1]};
    return st;
}
opci_status opci_bar_info_get(opci_device *d, uint32_t bar, opci_bar_info *out)
{
    if (!d || bar >= 6 || !out) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    const opci_status st = bar_info_locked(d, bar, out);
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_bar_map(opci_device *d, uint32_t bar, opci_bar_cache cache, opci_mapping **out)
{
    if (!d || bar >= 6 || !out) return OPCI_E_ARGUMENT;
    *out = NULL;
    opci_mapping *m = calloc(1, sizeof(*m));
    if (!m) return OPCI_E_MEMORY;
    pthread_mutex_lock(&d->lock);
    opci_bar_info info;
    opci_status st = d->retired ? fail(d, OPCI_E_UNSAFE, 0, "DirectBAR.export_after_retire") :
        bar_info_locked(d, bar, &info);
    if (st == OPCI_OK && (d->bar_mask & (1u << bar))) st = fail(d, OPCI_E_BUSY, 0, "MapBAR.mapped");
    if (st == OPCI_OK && (info.type & 1u)) st = fail(d, OPCI_E_UNSUPPORTED, 0, "MapBAR.io_port_aperture");
    if (st == OPCI_OK && cache == OPCI_BAR_CACHE_WRITE_COMBINE && !(info.type & 0x08u))
        st = fail(d, OPCI_E_UNSUPPORTED, 0, "MapBAR.non_prefetchable_wc");
    if (st == OPCI_OK) {
        uint32_t options = kIOMapAnywhere;
        switch (cache) {
        case OPCI_BAR_CACHE_INHIBIT: options |= kIOMapInhibitCache; break;
        case OPCI_BAR_CACHE_WRITE_COMBINE: options |= kIOMapWriteCombineCache; break;
        case OPCI_BAR_CACHE_POSTED: options |= kIOMapPostedWrite; break;
        case OPCI_BAR_CACHE_REALTIME: options |= kIOMapRealTimeCache; break;
        case OPCI_BAR_CACHE_POSTED_REORDERED: options |= kIOMapPostedReordered; break;
        case OPCI_BAR_CACHE_POSTED_COMBINED_REORDERED: options |= kIOMapPostedCombinedReordered; break;
        case OPCI_BAR_CACHE_DEFAULT: break;
        default: if (info.type & 0x08u) options |= kIOMapWriteCombineCache; break;
        }
        /* A cache request can affect the shared memory entry even on failure. */
        d->bar_cache_attempted |= 1u << bar;
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        const kern_return_t kr = d->sim ? sim_map(d->sim, EXTGPU_MEMORY_BAR0 + bar, &address, &size)
                                        : IOConnectMapMemory64(d->connection, EXTGPU_MEMORY_BAR0 + bar, mach_task_self(),
                                                               &address, &size, options);
        if (kr != KERN_SUCCESS && !address) st = fail(d, from_kern(kr), kr, "MapBAR");
        else {
            *m = (opci_mapping){d, bar, address, size, d->generation};
            d->bar_mask |= 1u << bar;
            *out = m;
            if (kr != KERN_SUCCESS || size < info.size) st = fail(d, OPCI_E_UNSAFE, kr, "MapBAR.short_mapping_retained");
        }
    }
    pthread_mutex_unlock(&d->lock);
    if (!*out) free(m);
    return st;
}
opci_status opci_bar_unmap(opci_mapping **mapping)
{
    if (!mapping || !*mapping) return OPCI_E_ARGUMENT;
    opci_mapping *m = *mapping;
    opci_device *d = m->device;
    pthread_mutex_lock(&d->lock);
    opci_status st = m->generation == d->generation ? OPCI_OK : fail(d, OPCI_E_STALE, 0, "UnmapBAR.generation");
    if (st == OPCI_OK) {
        const kern_return_t kr = d->sim ? sim_unmap(d->sim, EXTGPU_MEMORY_BAR0 + m->bar)
                                        : IOConnectUnmapMemory64(d->connection, EXTGPU_MEMORY_BAR0 + m->bar, mach_task_self(),
                                                                 m->address);
        st = fail(d, from_kern(kr), kr, "UnmapBAR");
        if (st == OPCI_OK) d->bar_mask &= ~(1u << m->bar);
    }
    pthread_mutex_unlock(&d->lock);
    if (st == OPCI_OK) { free(m); *mapping = NULL; }
    return st;
}
void *opci_mapping_address(const opci_mapping *m) { return m ? (void *)(uintptr_t)m->address : NULL; }
uint64_t opci_mapping_size(const opci_mapping *m) { return m ? m->size : 0; }

/* --------------------------------------------------------------------- DMA */
opci_status opci_dma_snapshot(opci_device *d, opci_dma_stats *out)
{
    if (!d || !out) return OPCI_E_ARGUMENT;
    if (pthread_mutex_trylock(&d->lock)) return OPCI_E_BUSY;
    *out = (opci_dma_stats){d->generation, d->dext_budget, d->max_dma_bytes,
        ready_dma_reserve(d->max_dma_bytes), d->dma_bytes, d->dma_charged, d->dma_peak,
        d->buffer_count, d->max_dma_regions, d->dma_refused, d->dma_uncertain, d->dma_retired,
        d->dma_fault || d->dma_uncertain || d->ownership_uncertain};
    pthread_mutex_unlock(&d->lock);
    return OPCI_OK;
}

static void uncertain_buffer(opci_buffer *b)
{
    if (!b->unsafe) ++b->device->dma_uncertain;
    b->unsafe = true;
}

static void forget_buffer(opci_buffer *b)
{
    opci_device *d = b->device;
    for (opci_buffer **link = &d->buffers; *link; link = &(*link)->next)
        if (*link == b) { *link = b->next; break; }
    --d->buffer_count;
    d->dma_bytes -= b->coverage.requested_bytes;
    d->dma_charged -= b->charge;
    if (b->unsafe) --d->dma_uncertain;
}
static opci_status retire_buffer(opci_buffer *b)
{
    opci_device *d = b->device;
    if (d->dma_fault || !d->claimed || d->ownership_uncertain || !d->protocol_valid)
        return fail(d, OPCI_E_UNSAFE, 0, "DMA.owner_uncertain");
    if (b->coverage.generation != d->generation) {
        uncertain_buffer(b);
        return fail(d, OPCI_E_STALE, 0, "DMA.generation");
    }
    const uint64_t iova = b->coverage.requested_iova;
    const opci_status st = call(d, EXTGPU_SELECTOR_UNREGISTER_DMA_REGION, &iova, 1, NULL, 0, "DMA.unregister");
    if (st != OPCI_OK) {
        uncertain_buffer(b);
        return fail(d, OPCI_E_UNSAFE, d->error.native_code, "DMA.unregister_unacknowledged");
    }
    ++d->dma_retired;
    forget_buffer(b);
    return OPCI_OK;
}
opci_status opci_dma_register(opci_device *d, uint64_t iova, void *host, uint64_t size,
                              opci_buffer **out, opci_dma_coverage *coverage)
{
    if (!out || !coverage) return OPCI_E_ARGUMENT;
    *out = NULL;
    memset(coverage, 0, sizeof(*coverage));
    if (!d || !host || !size || iova > UINT64_MAX - size || (uintptr_t)host > UINTPTR_MAX - size)
        return OPCI_E_ARGUMENT;
    const uint64_t page = (uint64_t)getpagesize();
    if ((uintptr_t)host % page || size % page || iova % page) return OPCI_E_ARGUMENT;
    opci_buffer *b = calloc(1, sizeof(*b));
    if (!b) return OPCI_E_MEMORY;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_DMA_REGISTER, true);
    if (st == OPCI_OK && (d->dma_fault || d->dma_uncertain))
        st = fail(d, OPCI_E_UNSAFE, 0, "DMA.retirement_pending");
    if (st == OPCI_OK && d->dynamic_window && ((iova | (uintptr_t)host | size) & (READY_DMA_GRANULE - 1)))
        st = fail(d, OPCI_E_ARGUMENT, 0, "DMA.dynamic_alignment");
    if (st == OPCI_OK && (d->buffer_count >= d->max_dma_regions ||
                          !ready_dma_charge((uintptr_t)host, size, &b->charge) ||
                          !ready_dma_fits(ready_dma_limit(d->dext_budget, d->max_dma_bytes), d->dma_charged, b->charge)))
        st = fail(d, OPCI_E_CAPACITY, 0, "DMA.capacity");
    for (opci_buffer *other = d->buffers; st == OPCI_OK && other; other = other->next)
        if (iova < other->coverage.requested_iova + other->coverage.requested_bytes &&
            other->coverage.requested_iova < iova + size)
            st = fail(d, OPCI_E_BUSY, 0, "RegisterDMA.overlapping_IOVA");
    if (st == OPCI_OK) {
        b->device = d;
        b->host = (uintptr_t)host;
        b->coverage = (opci_dma_coverage){.generation = d->generation, .requested_iova = iova, .requested_bytes = size};
        b->next = d->buffers;
        d->buffers = b;
        ++d->buffer_count;
        d->dma_bytes += size;
        d->dma_started = true;
        d->dma_charged += b->charge;
        if (d->dma_charged > d->dma_peak) d->dma_peak = d->dma_charged;
        const uint64_t in[3] = {iova, (uintptr_t)host, size};
        uint64_t values[3] = {0};
        const bool dynamic = d->dynamic_window != NULL;
        b->dynamic = dynamic;
        st = call(d, dynamic ? EXTGPU_SELECTOR_REGISTER_VM_DYNAMIC_DMA : EXTGPU_SELECTOR_REGISTER_DMA_REGION,
                  in, 3, values, 3, "RegisterDMA");
        /* Dynamic registrations the DEXT refuses before recording anything
         * (no budget, DART space or pages; misaligned): nothing to retire. */
        const bool preflight_refusal_dynamic = dynamic && st != OPCI_OK &&
            (d->error.native_code == kIOReturnNoSpace || d->error.native_code == kIOReturnNoMemory ||
             d->error.native_code == kIOReturnNotAligned || d->error.native_code == kIOReturnBadArgument);
        /* One segment, exactly the requested length, within a 64-bit bus. */
        bool covered = st == OPCI_OK && values[0] == 1 && values[2] == size && values[1] &&
                       values[1] <= UINT64_MAX - size && !((values[1] ^ (uintptr_t)host) & (page - 1));
        for (opci_buffer *other = b->next; covered && other; other = other->next) {
            const uint64_t start = other->coverage.bus_address;
            if (values[1] < start + other->coverage.covered_bytes && start < values[1] + size) covered = false;
        }
        if (covered) {
            b->coverage.bus_address = values[1];
            b->coverage.covered_bytes = values[2];
            b->coverage.segment_count = 1;
            b->coverage.complete = true;
            *out = b;
            *coverage = b->coverage;
        } else if (st != OPCI_OK && d->error.native_code == kIOReturnStillOpen) {
            forget_buffer(b); /* duplicate key: refused before any change */
            st = fail(d, OPCI_E_BUSY, kIOReturnStillOpen, "RegisterDMA.driver_duplicate");
        } else if (preflight_refusal_dynamic) {
            const int32_t native = d->error.native_code;
            forget_buffer(b);
            st = fail(d, native == kIOReturnNoSpace || native == kIOReturnNoMemory ? OPCI_E_CAPACITY : OPCI_E_ARGUMENT,
                      native, "RegisterDMA.dynamic_refused");
        } else if (st != OPCI_OK && d->error.native_code != 0) {
            /* A negative reply can leave prepared pages: keep the record. */
            uncertain_buffer(b);
            *out = b;
            *coverage = b->coverage;
            st = fail(d, OPCI_E_UNSAFE, d->error.native_code, "RegisterDMA.negative_uncertain_reserved");
        } else {
            const opci_status initial = st == OPCI_OK ? OPCI_E_COVERAGE : st;
            if (retire_buffer(b) != OPCI_OK) { *out = b; *coverage = b->coverage; st = OPCI_E_UNSAFE; }
            else st = fail(d, initial, 0, "RegisterDMA.rolled_back");
        }
    }
    if (st != OPCI_OK) ++d->dma_refused;
    pthread_mutex_unlock(&d->lock);
    if (!*out) free(b);
    return st;
}
opci_status opci_dma_unregister(opci_buffer **buffer)
{
    if (!buffer || !*buffer) return OPCI_E_ARGUMENT;
    opci_buffer *b = *buffer;
    if (b->released) { free(b); *buffer = NULL; return OPCI_OK; }
    opci_device *d = b->device;
    pthread_mutex_lock(&d->lock);
#ifdef READY_DMA_LAB
    if (b->shares) { pthread_mutex_unlock(&d->lock); return OPCI_E_BUSY; }
#endif
    const opci_status st = b == d->dynamic_window ? OPCI_E_BUSY : retire_buffer(b);
    pthread_mutex_unlock(&d->lock);
    if (st == OPCI_OK) { free(b); *buffer = NULL; }
    return st;
}

/* -------------------------------------------------------------- interrupts */
static const void *irq_queue_key = &irq_queue_key;

static void irq_async(void *opaque, IOReturn result, void **arguments, uint32_t count)
{
    (void)arguments; (void)count;
    opci_irq *irq = opaque;
    os_unfair_lock_lock(&irq->lock);
    if (!irq->shared) irq->armed = false;
    opci_irq_callback callback = !irq->stopping && result == kIOReturnSuccess ? irq->callback : NULL;
    void *context = irq->context;
    os_unfair_lock_unlock(&irq->lock);
    if (callback) callback(irq, context);
}
static void irq_receive(void *opaque)
{
    opci_irq *irq = opaque;
    union { mach_msg_header_t header; unsigned char bytes[4096]; } message;
    for (unsigned n = 0; n < 64; ++n) {
        const kern_return_t kr = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message),
                                          IONotificationPortGetMachPort(irq->port), 0, MACH_PORT_NULL);
        if (kr != KERN_SUCCESS) break;
        IODispatchCalloutFromMessage(NULL, &message.header, irq->port);
    }
}
static void irq_cancelled(void *opaque)
{
    opci_irq *irq = opaque;
    IONotificationPortDestroy(irq->port);
    irq->port = NULL;
    dispatch_semaphore_signal(irq->cancelled);
}
/* With @pending: drain the driver's pending bits and arm the next
 * notification atomically (DRAIN_AND_REARM). Without: arm only. */
static opci_status irq_arm_locked(opci_irq *irq, uint64_t pending[OPCI_IRQ_WORDS])
{
    opci_device *d = irq->device;
    uint64_t reference[kIOAsyncCalloutCount] = {0};
    reference[kIOAsyncCalloutFuncIndex] = (uintptr_t)irq_async;
    reference[kIOAsyncCalloutRefconIndex] = (uintptr_t)irq;
    uint64_t reply[OPCI_IRQ_WORDS] = {0};
    uint32_t words = OPCI_IRQ_WORDS;
    const bool shared = irq->shared;
    const uint32_t selector = shared ? EXTGPU_SELECTOR_IRQ_SUBSCRIBE_SHARED :
        pending ? EXTGPU_SELECTOR_IRQ_DRAIN_AND_REARM : EXTGPU_SELECTOR_WAIT_INTERRUPT;
    /* The simulated device never raises an interrupt: arming succeeds and
     * nothing is pending. */
    const kern_return_t kr = d->sim ? KERN_SUCCESS : IOConnectCallAsyncScalarMethod(d->connection, selector,
        IONotificationPortGetMachPort(irq->port), reference, kIOAsyncCalloutCount, shared ? &irq->generation : NULL,
        shared ? 1 : 0, pending ? reply : NULL, pending ? &words : NULL);
    if (shared) {
        irq->armed = true;
        return fail(d, from_kern(kr), kr, "IRQ.subscribe_shared");
    }
    if (kr == KERN_SUCCESS || pending) irq->armed = true;
    if (kr == KERN_SUCCESS && pending) {
        if (words != OPCI_IRQ_WORDS) return fail(d, OPCI_E_PROTOCOL, 0, "IRQ.drain_and_rearm_reply");
        memcpy(pending, reply, sizeof(reply));
    }
    return fail(d, from_kern(kr), kr, pending ? "IRQ.drain_and_rearm" : "IRQ.wait");
}
opci_status opci_irq_create(opci_device *d, opci_irq_callback callback, void *context, opci_irq **out,
                            uint32_t *vectors)
{
    if (!d || !callback || !out || !vectors) return OPCI_E_ARGUMENT;
    *out = NULL;
    *vectors = 0;
    opci_irq *irq = calloc(1, sizeof(*irq));
    if (!irq) return OPCI_E_MEMORY;
    irq->lock = OS_UNFAIR_LOCK_INIT;
    irq->device = d;
    irq->callback = callback;
    irq->context = context;
    irq->queue = dispatch_queue_create("ready.openpci.irq",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    irq->cancelled = dispatch_semaphore_create(0);
    irq->port = IONotificationPortCreate(kIOMainPortDefault);
    irq->source = irq->port && irq->queue ? dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV,
        IONotificationPortGetMachPort(irq->port), 0, irq->queue) : NULL;
    if (!irq->source || !irq->cancelled) {
        if (irq->port) IONotificationPortDestroy(irq->port);
        if (irq->queue) dispatch_release(irq->queue);
        if (irq->cancelled) dispatch_release(irq->cancelled);
        free(irq);
        return OPCI_E_MEMORY;
    }
    dispatch_queue_set_specific(irq->queue, irq_queue_key, irq, NULL);
    dispatch_set_context(irq->source, irq);
    dispatch_source_set_event_handler_f(irq->source, irq_receive);
    dispatch_source_set_cancel_handler_f(irq->source, irq_cancelled);
    dispatch_resume(irq->source);

    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_IRQ_ASYNC | EXTGPU_CAP_IRQ_RETIRE | EXTGPU_CAP_IRQ_DRAIN_AND_REARM, true);
    if (st == OPCI_OK && d->irq) st = fail(d, OPCI_E_BUSY, 0, "IRQ.exists");
    uint64_t count = 0;
    const bool setup_sent = st == OPCI_OK;
    if (setup_sent) st = call(d, EXTGPU_SELECTOR_SETUP_INTERRUPTS, NULL, 0, &count, 1, "SetupInterrupts");
    if (setup_sent) {
        /* Setup may have acquired driver state even on error: keep a carrier
         * so close can retire it. */
        d->irq = irq;
        irq->generation = d->generation;
        *out = irq;
        if (st == OPCI_OK && (!count || count > 256)) {
            st = fail(d, OPCI_E_PROTOCOL, 0, "SetupInterrupts.vector_count");
            irq->retirement_started = true;
        } else if (st == OPCI_OK) {
            *vectors = (uint32_t)count;
            /* Shared delivery when the driver offers it (READY_OPENPCI_IRQ_SHARED=0: the
             * drain-and-rearm call per interrupt instead). The page must be mapped before
             * anything is armed; a refusal leaves the driver untouched. */
            const char *setting = getenv("READY_OPENPCI_IRQ_SHARED");
            if (!d->sim && (d->capabilities & EXTGPU_CAP_IRQ_SHARED_NOTIFICATION) && !(setting && setting[0] == '0')) {
                mach_vm_address_t address = 0;
                mach_vm_size_t bytes = 0;
                const kern_return_t kr = IOConnectMapMemory64(d->connection, EXTGPU_MEMORY_IRQ_MAILBOX, mach_task_self(),
                                                              &address, &bytes, kIOMapAnywhere);
                struct openpci_irq_mailbox *mailbox = (void *)(uintptr_t)address;
                if (kr == KERN_SUCCESS && mailbox && bytes >= OPENPCI_IRQ_MAILBOX_BYTES &&
                    __atomic_load_n(&mailbox->generation, __ATOMIC_ACQUIRE) == irq->generation) {
                    irq->mailbox_address = address;
                    irq->mailbox = mailbox;
                    irq->shared = true;
                } else if (kr == KERN_SUCCESS && address) {
                    irq->mailbox_address = address; /* unexpected page: keep it for close, never use it */
                    st = fail(d, OPCI_E_PROTOCOL, 0, "IRQ.map_mailbox");
                }
            }
            os_unfair_lock_lock(&irq->lock);
            if (st == OPCI_OK) st = irq_arm_locked(irq, NULL);
            os_unfair_lock_unlock(&irq->lock);
        } else {
            irq->retirement_started = true;
        }
        if (st != OPCI_OK) {
            os_unfair_lock_lock(&irq->lock);
            irq->stopping = true;
            os_unfair_lock_unlock(&irq->lock);
            st = fail(d, OPCI_E_UNSAFE, d->error.native_code, d->error.operation);
        }
    }
    pthread_mutex_unlock(&d->lock);
    if (!*out) {
        dispatch_source_cancel(irq->source);
        dispatch_semaphore_wait(irq->cancelled, DISPATCH_TIME_FOREVER);
        dispatch_release(irq->source);
        dispatch_release(irq->queue);
        dispatch_release(irq->cancelled);
        free(irq);
    }
    return st;
}
opci_status opci_irq_set_mask(opci_irq *irq, const uint64_t mask[OPCI_IRQ_WORDS])
{
    if (!irq || !mask) return OPCI_E_ARGUMENT;
    opci_device *d = irq->device;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_IRQ_ASYNC, true);
    if (st == OPCI_OK && irq->generation != d->generation) st = fail(d, OPCI_E_STALE, 0, "SetIRQMask.generation");
    if (st == OPCI_OK) st = call(d, EXTGPU_SELECTOR_SET_IRQ_MASK, mask, OPCI_IRQ_WORDS, NULL, 0, "SetIRQMask");
    pthread_mutex_unlock(&d->lock);
    return st;
}
bool opci_irq_shared(const opci_irq *irq) { return irq && irq->shared; }
opci_status opci_irq_drain_and_rearm(opci_irq *irq, uint64_t pending[OPCI_IRQ_WORDS])
{
    if (!irq || !pending) return OPCI_E_ARGUMENT;
    if (irq->shared) {
        /* The driver keeps notifying: take the pending bits from the page. */
        os_unfair_lock_lock(&irq->lock);
        const bool usable = !irq->stopping && irq->mailbox;
        if (usable) openpci_irq_drain_mailbox(irq->mailbox, pending);
        os_unfair_lock_unlock(&irq->lock);
        return usable ? OPCI_OK : OPCI_E_BUSY;
    }
    opci_device *d = irq->device;
    pthread_mutex_lock(&d->lock);
    os_unfair_lock_lock(&irq->lock);
    opci_status st = ready(d, EXTGPU_CAP_IRQ_ASYNC, true);
    if (st == OPCI_OK && (irq->stopping || irq->armed)) st = fail(d, OPCI_E_BUSY, 0, "IRQ.drain_and_rearm_state");
    if (st == OPCI_OK && irq->generation != d->generation) st = fail(d, OPCI_E_STALE, 0, "IRQ.generation");
    if (st == OPCI_OK) st = irq_arm_locked(irq, pending);
    os_unfair_lock_unlock(&irq->lock);
    pthread_mutex_unlock(&d->lock);
    return st;
}
opci_status opci_irq_close(opci_irq **pointer)
{
    if (!pointer || !*pointer) return OPCI_E_ARGUMENT;
    opci_irq *irq = *pointer;
    /* Never from the callback queue: cancellation waits for it. */
    if (dispatch_get_specific(irq_queue_key)) return OPCI_E_BUSY;
    opci_device *d = irq->device;
    pthread_mutex_lock(&d->lock);
    os_unfair_lock_lock(&irq->lock);
    irq->stopping = true;
    os_unfair_lock_unlock(&irq->lock);
    opci_status st = ready(d, EXTGPU_CAP_IRQ_ASYNC | EXTGPU_CAP_IRQ_RETIRE, true);
    if (st == OPCI_OK && !irq->retirement_started) {
        const uint64_t zero[OPCI_IRQ_WORDS] = {0};
        uint64_t pending[OPCI_IRQ_WORDS] = {0};
        st = call(d, EXTGPU_SELECTOR_SET_IRQ_MASK, zero, OPCI_IRQ_WORDS, NULL, 0, "IRQ.close_mask");
        if (st == OPCI_OK)
            st = call(d, EXTGPU_SELECTOR_CHECK_INTERRUPT, NULL, 0, pending, OPCI_IRQ_WORDS, "IRQ.close_drain");
        if (st == OPCI_OK) irq->retirement_started = true;
    }
    if (st == OPCI_OK) st = call(d, EXTGPU_SELECTOR_RETIRE_INTERRUPTS, NULL, 0, NULL, 0, "IRQ.close_retire");
    if (st == OPCI_OK && irq->mailbox_address) {
        /* stopping was published under irq->lock: no callback reads the page any more. */
        const kern_return_t kr = IOConnectUnmapMemory64(d->connection, EXTGPU_MEMORY_IRQ_MAILBOX, mach_task_self(),
                                                        irq->mailbox_address);
        st = fail(d, from_kern(kr), kr, "IRQ.unmap_mailbox");
        if (st == OPCI_OK) { irq->mailbox_address = 0; irq->mailbox = NULL; }
    }
    pthread_mutex_unlock(&d->lock);
    if (st != OPCI_OK) return OPCI_E_UNSAFE; /* keep everything for a retry */
    dispatch_source_cancel(irq->source);
    dispatch_semaphore_wait(irq->cancelled, DISPATCH_TIME_FOREVER);
    pthread_mutex_lock(&d->lock);
    d->irq = NULL;
    pthread_mutex_unlock(&d->lock);
    dispatch_release(irq->source);
    dispatch_release(irq->queue);
    dispatch_release(irq->cancelled);
    free(irq);
    *pointer = NULL;
    return OPCI_OK;
}

/* ------------------------------------------------------------ group release */
/* Functions without FLR (AMD GPUs) are reset with their slot: the DEXT
 * recognizes the domain from topology alone, a display function and one HDA
 * function of the same vendor, tunneled, alone below their bridge, the audio
 * function held by the same driver as a reset companion. */
static CFTypeRef group_property(io_registry_entry_t entry, CFStringRef name)
{ return IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0); }

static bool group_companion(io_registry_entry_t audio, CFTypeRef display_hash)
{
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(audio, kIOServicePlane, &iterator) != KERN_SUCCESS) return false;
    io_registry_entry_t child = IOIteratorNext(iterator);
    bool matches = false;
    if (child) {
        CFTypeRef role = group_property(child, CFSTR("OpenPCIResetCompanion"));
        CFTypeRef server = group_property(child, CFSTR("IOUserServerName"));
        CFTypeRef hash = group_property(child, CFSTR("IOUserServerCDHash"));
        matches = IOObjectConformsTo(child, "IOUserService") && role == kCFBooleanTrue && server &&
                  CFEqual(server, CFSTR("org.openpci.driver")) && hash && CFEqual(hash, display_hash);
        if (role) CFRelease(role);
        if (server) CFRelease(server);
        if (hash) CFRelease(hash);
        IOObjectRelease(child);
        io_registry_entry_t other = IOIteratorNext(iterator);
        if (other) { IOObjectRelease(other); matches = false; }
    }
    matches = matches && IOIteratorIsValid(iterator);
    IOObjectRelease(iterator);
    return matches;
}

static bool group_scope_live(const opci_device *d, uint64_t result[3])
{
    if (d->sim || !d->pci_registry_id) return false;
    io_registry_entry_t display = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(d->registry_id));
    if (!display) return false;
    CFTypeRef hash = group_property(display, CFSTR("IOUserServerCDHash"));
    io_registry_entry_t entry = IO_OBJECT_NULL, parent = IO_OBJECT_NULL;
    io_iterator_t iterator = IO_OBJECT_NULL;
    uint64_t display_pci = 0, bridge = 0, audio = 0;
    uint32_t group_vendor = 0;
    unsigned members = 0;
    bool valid = false, display_found = false;
    if (!is_driver_endpoint(display) || !hash || CFGetTypeID(hash) != CFStringGetTypeID() ||
        IORegistryEntryGetParentEntry(display, kIOServicePlane, &entry) != KERN_SUCCESS ||
        !IOObjectConformsTo(entry, "IOPCIDevice") ||
        IORegistryEntryGetRegistryEntryID(entry, &display_pci) != KERN_SUCCESS || display_pci != d->pci_registry_id ||
        IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent) != KERN_SUCCESS ||
        !IOObjectConformsTo(parent, "IOPCI2PCIBridge") ||
        IORegistryEntryGetRegistryEntryID(parent, &bridge) != KERN_SUCCESS || !bridge ||
        IORegistryEntryGetChildIterator(parent, kIOServicePlane, &iterator) != KERN_SUCCESS)
        goto done;
    for (io_registry_entry_t child; (child = IOIteratorNext(iterator)) != IO_OBJECT_NULL;) {
        uint64_t id = 0;
        const uint32_t vendor = registry_u32(child, CFSTR("vendor-id"));
        const uint32_t class_code = registry_u32(child, CFSTR("class-code"));
        CFTypeRef tunneled = group_property(child, CFSTR("IOPCITunnelled"));
        if (!group_vendor) group_vendor = vendor;
        const bool member = IOObjectConformsTo(child, "IOPCIDevice") &&
            IORegistryEntryGetRegistryEntryID(child, &id) == KERN_SUCCESS && id && tunneled == kCFBooleanTrue &&
            vendor && (vendor & 0xffff) != 0xffff && vendor == group_vendor;
        if (tunneled) CFRelease(tunneled);
        const bool sibling = member && id != d->pci_registry_id && (class_code >> 8) == 0x0403 &&
                             group_companion(child, hash);
        IOObjectRelease(child);
        if (!member || ++members > 2) goto done;
        if (id == d->pci_registry_id && (class_code >> 16) == 0x03 && !display_found) display_found = true;
        else if (sibling && !audio) audio = id;
        else goto done;
    }
    valid = members == 2 && display_found && audio && IOIteratorIsValid(iterator);
    if (valid) { result[0] = bridge; result[1] = d->pci_registry_id; result[2] = audio; }
done:
    if (iterator) IOObjectRelease(iterator);
    if (parent) IOObjectRelease(parent);
    if (entry) IOObjectRelease(entry);
    if (hash) CFRelease(hash);
    IOObjectRelease(display);
    return valid;
}

opci_status opci_group_preflight_pin(opci_device *d)
{
    if (!d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_WARM_VM_GROUP_RELEASE | EXTGPU_CAP_TOPOLOGY_GROUP_RELEASE, true);
    if (st == OPCI_OK && (live_resources(d) || d->bar_cache_attempted))
        st = fail(d, OPCI_E_BUSY, 0, "WarmVM.group_requires_unused_claim");
    uint64_t scope[3] = {0};
    if (st == OPCI_OK && !group_scope_live(d, scope))
        st = fail(d, OPCI_E_UNSUPPORTED, 0, "WarmVM.group_domain_or_companion_missing");
    /* AMD GPUs such as Vega lose their link on a bus reset once initialized:
     * prefer the release that quiesces the slot without resetting it (the
     * next owner's driver resets the GPU). READY_GROUP_RESET=bus forces the
     * secondary bus reset. */
    const char *reset_mode = getenv("READY_GROUP_RESET");
    const uint32_t selector = (d->capabilities & EXTGPU_CAP_GROUP_QUIESCE_RELEASE) && !(reset_mode && !strcmp(reset_mode, "bus"))
                              ? EXTGPU_SELECTOR_WARM_RELEASE_VM_GROUP_QUIESCE : EXTGPU_SELECTOR_WARM_RELEASE_VM_GROUP;
    if (st == OPCI_OK && (d->capabilities & EXTGPU_CAP_VM_GROUP_PREFLIGHT)) {
        const uint64_t request[EXTGPU_VM_GROUP_PREFLIGHT_WORDS] = {d->generation, selector,
                                                                   scope[0], scope[1], scope[2]};
        st = call(d, EXTGPU_SELECTOR_VM_GROUP_PREFLIGHT, request, EXTGPU_VM_GROUP_PREFLIGHT_WORDS, NULL, 0,
                  "WarmVM.group_driver_preflight");
    }
    if (st == OPCI_OK) {
        memcpy(d->group_scope, scope, sizeof(scope));
        d->group_pinned = true;
        d->group_selector = selector;
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
bool opci_group_release(const opci_device *d) { return d && d->group_pinned; }

/* -------------------------------------------------------------- FLR release */
opci_status opci_dma_enable_dynamic(opci_device *d, const opci_buffer *window)
{
    if (!d || !window || window->device != d) return OPCI_E_ARGUMENT;
    pthread_mutex_lock(&d->lock);
    opci_status st = ready(d, EXTGPU_CAP_VM_DYNAMIC_DMA, true);
    if (st == OPCI_OK && (d->dynamic_window || d->buffer_count != 1 || d->buffers != window || window->unsafe ||
                          !window->coverage.complete || d->irq || d->bar_mask || d->bar_cache_attempted))
        st = fail(d, OPCI_E_BUSY, 0, "DynamicDMA.requires_initial_window");
    if (st == OPCI_OK) {
        const uint64_t request[3] = {window->coverage.generation, window->coverage.requested_iova,
                                     window->coverage.requested_bytes};
        uint64_t reply[3] = {0};
        st = call(d, EXTGPU_SELECTOR_ENABLE_VM_DYNAMIC_DMA, request, 3, reply, 3, "DynamicDMA.enable");
        if (st == OPCI_OK && memcmp(request, reply, sizeof(request))) st = fail(d, OPCI_E_PROTOCOL, 0, "DynamicDMA.reply");
        if (st == OPCI_OK) d->dynamic_window = window;
        else if (!preflight_refusal(d->error.native_code)) {
            d->dma_fault = true;
            uncertain_buffer(d->buffers);
            st = fail(d, OPCI_E_UNSAFE, d->error.native_code, "DynamicDMA.enable_uncertain");
        }
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
bool opci_dma_dynamic_enabled(const opci_device *d) { return d && d->dynamic_window; }

opci_status opci_warm_release_flr(opci_device *d, opci_buffer **window)
{
    if (!d || !window || !*window || (*window)->device != d) return OPCI_E_ARGUMENT;
    opci_buffer *b = *window;
    pthread_mutex_lock(&d->lock);
    opci_status st = OPCI_OK;
    if (d->closed || d->ownership_uncertain || !d->protocol_valid || !d->claimed || b->unsafe ||
        d->dma_fault || d->dma_uncertain ||
        b->coverage.generation != d->generation)
        st = fail(d, OPCI_E_UNSAFE, 0, "WarmVM.owner_or_window_uncertain");
    else if (!(d->capabilities & (d->group_pinned ? EXTGPU_CAP_WARM_VM_GROUP_RELEASE | EXTGPU_CAP_TOPOLOGY_GROUP_RELEASE
                                                  : EXTGPU_CAP_WARM_VM_FLR_RELEASE)))
        st = fail(d, OPCI_E_UNSUPPORTED, 0, "WarmVM.capability_absent");
    else {
        bool others_dynamic = d->dynamic_window == b;
        for (opci_buffer *o = d->buffers; o && others_dynamic; o = o->next) {
            if (o != b && !o->dynamic) others_dynamic = false;
#ifdef READY_DMA_LAB
            if (o->shares) others_dynamic = false;
#endif
        }
        if (d->irq || d->bar_mask || (d->bar_cache_attempted && !d->retired) ||
            (!(d->buffer_count == 1 && d->buffers == b) && !others_dynamic)) st = fail(d, OPCI_E_BUSY, 0, "WarmVM.requires_one_registered_window");
        else if (!b->coverage.complete || b->coverage.covered_bytes != b->coverage.requested_bytes)
            st = fail(d, OPCI_E_BUSY, 0, "WarmVM.requires_one_registered_window");
    }
    if (st == OPCI_OK && d->group_pinned) {
        /* The slot must still be exactly the one pinned at claim. */
        uint64_t live[3] = {0};
        if (!group_scope_live(d, live) || memcmp(live, d->group_scope, sizeof(live)))
            st = fail(d, OPCI_E_UNSAFE, kIOReturnNotReady, "WarmVM.awaiting_original_scope");
    }
    if (st == OPCI_OK) {
        uint64_t request[EXTGPU_WARM_GROUP_REQUEST_WORDS] = {d->generation, b->coverage.requested_iova,
                                                             b->coverage.requested_bytes};
        uint64_t reply[EXTGPU_WARM_GROUP_REPLY_WORDS] = {0};
        const unsigned words = d->group_pinned ? EXTGPU_WARM_GROUP_REQUEST_WORDS : EXTGPU_WARM_VM_REQUEST_WORDS;
        if (d->group_pinned) memcpy(request + 3, d->group_scope, sizeof(d->group_scope));
        st = call(d, d->group_pinned ? d->group_selector : EXTGPU_SELECTOR_WARM_RELEASE_VM_FLR,
                  request, words, reply, words + 1, d->group_pinned ? "WarmVM.group_release" : "WarmVM.release");
        if (st == OPCI_OK && (memcmp(request, reply, words * sizeof(*request)) || reply[words] != EXTGPU_WARM_VM_CLOSED))
            st = fail(d, OPCI_E_PROTOCOL, 0, "WarmVM.reply_mismatch");
        if (st == OPCI_OK) {
            /* The DEXT retired every dynamic region with the window. Their
             * records stay allocated (callers may still hold them) but are
             * detached and marked released. */
            d->dma_retired += d->buffer_count;
            while (d->buffers && d->buffers != b) { opci_buffer *o = d->buffers; forget_buffer(o); o->released = true; }
            for (opci_buffer *o = d->buffers; o && o->next;) {
                if (o->next != b) { opci_buffer *r = o->next; forget_buffer(r); r->released = true; } else o = o->next;
            }
            forget_buffer(b);
            free(b);
            d->dynamic_window = NULL;
            *window = NULL;
            d->claimed = false;
            d->protocol_valid = false;
            d->group_pinned = false;
            release_dma_owner(d);
            stop_removal_watch(d);
        } else if (d->error.native_code != kIOReturnUnsupported) {
            d->dma_fault = true;
            d->ownership_uncertain = true;
            for (opci_buffer *o = d->buffers; o; o = o->next) uncertain_buffer(o);
            st = fail(d, OPCI_E_UNSAFE, d->error.native_code, "WarmVM.release_unacknowledged");
        }
    }
    pthread_mutex_unlock(&d->lock);
    return st;
}
