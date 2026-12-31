/* SPDX-License-Identifier: GPL-3.0-only */
/* Inject PCI notifications into the real ownership paths. No hardware access. */
#include <IOKit/IOKitLib.h>
#include <extgpu/extgpu_driver_abi.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static IOServiceInterestCallback callback;
static void *context;
static unsigned claims, ports, notifiers;
static int missing, denied, busy;

static io_service_t lookup(uint64_t id)
{
    assert(id == 1234);
    return missing ? IO_OBJECT_NULL : 42;
}

static kern_return_t subscribe(io_service_t pci, const char *type, IOServiceInterestCallback notify, void *token,
                               io_object_t *interest)
{
    assert(pci == 42 && !strcmp(type, kIOGeneralInterest));
    assert(token && !notifiers && ports == 1);
    if (denied) return kIOReturnUnsupported;
    callback = notify;
    context = token;
    *interest = 43;
    ++notifiers;
    return KERN_SUCCESS;
}

static kern_return_t release_object(io_object_t service)
{
    assert(service == 42 || service == 44 || (service == 43 && notifiers == 1));
    if (service == 43) --notifiers;
    return KERN_SUCCESS;
}

static kern_return_t scalar(uint32_t selector, const uint64_t *in, uint64_t *out)
{
    switch (selector) {
    case EXTGPU_SELECTOR_QUERY_PROTOCOL:
        out[0] = EXTGPU_PROTOCOL_MAJOR;
        out[1] = EXTGPU_PROTOCOL_MINIMUM_MINOR;
        out[2] = 1;
        out[3] = EXTGPU_CAP_GENERATION | EXTGPU_CAP_EXCLUSIVE_CLAIM | EXTGPU_CAP_SAFE_RELEASE |
                 EXTGPU_CAP_WARM_VM_FLR_RELEASE;
        out[7] = EXTGPU_PROTOCOL_FINGERPRINT;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_CLAIM:
        assert(notifiers && ports);
        ++claims;
        return busy ? kIOReturnBusy : KERN_SUCCESS;
    case EXTGPU_SELECTOR_RELEASE_OWNER:
        assert(notifiers && ports);
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_WARM_RELEASE_VM_FLR:
        assert(notifiers && ports);
        memcpy(out, in, sizeof(*out) * EXTGPU_WARM_VM_REQUEST_WORDS);
        out[EXTGPU_WARM_VM_REQUEST_WORDS] = EXTGPU_WARM_VM_CLOSED;
        return KERN_SUCCESS;
    default:
        abort();
    }
}

#define IORegistryEntryIDMatching(id) (id)
#define IOServiceGetMatchingService(port, id) lookup(id)
#define IOServiceGetMatchingServices(port, id, result) ((void)(id), *(result) = 44, KERN_SUCCESS)
#define IOIteratorNext(iter) (assert((iter) == 44), lookup(1234))
#define IOIteratorIsValid(iter) ((iter) == 44)
#define IOServiceAddInterestNotification(port, pci, type, fn, token, result) subscribe(pci, type, fn, token, result)
#define IOObjectRelease(service) release_object(service)
#define IONotificationPortCreate(port) (++ports, (IONotificationPortRef)&ports)
#define IONotificationPortSetDispatchQueue(port, queue) assert((queue) != dispatch_get_main_queue())
#define IONotificationPortDestroy(port) ((void)--ports)
#define IOConnectCallScalarMethod(c, selector, in, count, out, returned) scalar(selector, in, out)
#include "../src/ready_openpci.c"

static void unexpected_cleanup(void) { _exit(1); }

static void expect_immediate_exit(opci_device *d, bool transport)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(3);
        pthread_mutex_lock(&d->lock); /* wedged driver */
        if (transport) {
            missing = 1;
            fail(d, OPCI_E_IO, MACH_SEND_INVALID_DEST, "test");
        } else {
            callback(context, 42, kIOMessageServiceIsTerminated, NULL);
        }
        _exit(2);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 173);
}

int main(void)
{
    opci_device d = {.lock = PTHREAD_MUTEX_INITIALIZER, .pci_registry_id = 1234};
    missing = 1;
    assert(opci_claim(&d) == OPCI_E_NOT_FOUND);
    missing = 0;
    denied = 1;
    assert(opci_claim(&d) == OPCI_E_UNSUPPORTED);
    assert(!ports && !notifiers && !claims);
    denied = 0;
    busy = 1;
    assert(opci_claim(&d) == OPCI_E_BUSY);
    assert(!ports && !notifiers && claims == 1);
    busy = 0;
    assert(opci_claim(&d) == OPCI_OK);
    callback(context, 42, kIOMessageServicePropertyChange, NULL);
    callback(context, 42, kIOMessageServiceIsSuspended, NULL);
    callback(context, 42, kIOMessageServiceIsRequestingClose, NULL);
    void *old = context;
    assert(opci_release(&d) == OPCI_OK && !ports && !notifiers);
    callback(old, 42, kIOMessageServiceIsTerminated, NULL);
    assert(opci_claim(&d) == OPCI_OK);
    callback(old, 42, kIOMessageServiceIsTerminated, NULL);

    assert(fail(&d, OPCI_E_IO, kIOReturnNoDevice, "still_present") == OPCI_E_IO);
    assert(!atexit(unexpected_cleanup));
    expect_immediate_exit(&d, false);
    expect_immediate_exit(&d, true);
    opci_buffer *window = calloc(1, sizeof(*window));
    assert(window);
    d.buffers = window;
    d.buffer_count = 1;
    d.dma_bytes = 4096;
    window->device = &d;
    window->coverage = (opci_dma_coverage){.generation = d.generation, .requested_bytes = d.dma_bytes,
                                           .covered_bytes = d.dma_bytes, .complete = true};
    assert(opci_release(&d) == OPCI_E_BUSY && ports && notifiers);
    assert(opci_warm_release_flr(&d, &window) == OPCI_OK && !window && !ports && !notifiers);
    callback(context, 42, kIOMessageServiceIsTerminated, NULL);
    _exit(0);
}
