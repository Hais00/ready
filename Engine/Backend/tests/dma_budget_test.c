/* SPDX-License-Identifier: GPL-3.0-only
 * Exercise Ready's actual reservation, rollback and map/unmap code. No
 * IOServiceOpen or device discovery. Addresses used for arithmetic are tokens. */
#include <IOKit/IOKitLib.h>
#include <extgpu/extgpu_driver_abi.h>
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <CommonCrypto/CommonDigest.h>

#define MIB UINT64_C(1048576)
#define PAGE UINT64_C(16384)
#define RAM UINT64_C(0x7080000000)
#define KEY UINT64_C(0x10000000)
#define SEED UINT32_C(0x52445931)

struct region { uint64_t key, bytes, bus, cost; };
static struct {
    uint64_t limit, charged, useful, peak, generation, slots, calls, budget_calls, retired;
    unsigned count, releases, unregisters;
    uint64_t aperture;
    struct region live[4096];
    bool configurable, fail_retire, refuse, ambiguous, partial, truncate, misalign, lose_reply;
    bool unsupported_budget, malformed_budget, malformed_enable, raising;
} driver;

static uint64_t cost(uint64_t address, uint64_t bytes)
{
    return (((address % PAGE + bytes - 1) / PAGE) + 3) * PAGE;
}
static uint64_t available(void)
{
    uint64_t cap = driver.limit < 2047 * MIB ? driver.limit : 2047 * MIB;
    return cap * 31 / 32;
}
static void check_pending(uint64_t key, uint64_t charge);

static kern_return_t fake(uint32_t selector, const uint64_t *in, uint64_t *out, uint32_t *returned)
{
    switch (selector) {
    case EXTGPU_SELECTOR_QUERY_PROTOCOL:
        out[0] = EXTGPU_PROTOCOL_MAJOR;
        out[1] = EXTGPU_PROTOCOL_MINOR;
        out[2] = driver.generation;
        out[3] = EXTGPU_CAP_GENERATION | EXTGPU_CAP_DMA_REGISTER | EXTGPU_CAP_VM_DYNAMIC_DMA |
            EXTGPU_CAP_WARM_VM_FLR_RELEASE | (driver.configurable ? EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET : 0);
        out[4] = driver.slots;
        out[5] = driver.limit;
        out[7] = EXTGPU_PROTOCOL_FINGERPRINT;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_SET_DMA_BUDGET:
        assert(!driver.count && in[0] == driver.generation && in[1] <= 2047 * MIB && (driver.raising || in[1] <= driver.limit));
        ++driver.budget_calls;
        if (driver.unsupported_budget) return kIOReturnUnsupported;
        driver.limit = in[1];
        out[0] = in[0];
        out[1] = in[1];
        if (driver.malformed_budget) *returned = 1;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_ENABLE_VM_DYNAMIC_DMA:
        assert(driver.count == 1 && in[0] == driver.generation);
        memcpy(out, in, 3 * sizeof(*in));
        if (driver.malformed_enable) ++out[0];
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_REGISTER_DMA_REGION:
    case EXTGPU_SELECTOR_REGISTER_VM_DYNAMIC_DMA: {
        ++driver.calls;
        assert(in[2] && in[2] <= 2047 * MIB);
        const uint64_t charge = cost(in[1], in[2]);
        check_pending(in[0], charge);
        assert(driver.count < driver.slots && charge <= available() - driver.charged);
        if (driver.refuse) return kIOReturnNoSpace;
        uint64_t bus = UINT64_C(0x80000000);
        for (unsigned i = 0; i < driver.count; ++i) {
            const struct region *other = &driver.live[i];
            assert(in[0] + in[2] <= other->key || other->key + other->bytes <= in[0]);
            if (other->bus + other->bytes + PAGE > bus) bus = other->bus + other->bytes + PAGE;
        }
        if (driver.aperture) {
            const uint64_t base = UINT64_C(0x80000000);
            bus = base;
            /* Independent first-fit DART with one guard on either side. */
            for (;;) {
                uint64_t next = bus;
                for (unsigned i = 0; i < driver.count; ++i) {
                    const struct region *other = &driver.live[i];
                    if (bus < other->bus + other->cost && other->bus < bus + charge)
                        next = other->bus + other->cost;
                }
                if (next == bus) break;
                bus = next;
            }
            if (bus - base + charge > driver.aperture) return kIOReturnNoSpace;
        } else if (driver.misalign) bus += PAGE;
        else bus += (in[1] - bus) & (2 * MIB - 1);
        driver.live[driver.count++] = (struct region){in[0], in[2], bus, charge};
        driver.useful += in[2];
        driver.charged += charge;
        if (driver.peak < driver.charged) driver.peak = driver.charged;
        out[0] = 1;
        out[1] = bus;
        out[2] = in[2] - (driver.partial ? PAGE : 0);
        if (driver.truncate) *returned = 2;
        return driver.ambiguous ? kIOReturnError : KERN_SUCCESS;
    }
    case EXTGPU_SELECTOR_UNREGISTER_DMA_REGION:
        ++driver.unregisters;
        if (driver.fail_retire) return kIOReturnNotFound;
        for (unsigned i = 0; i < driver.count; ++i) {
            if (driver.live[i].key != in[0]) continue;
            driver.charged -= driver.live[i].cost;
            driver.useful -= driver.live[i].bytes;
            driver.live[i] = driver.live[--driver.count];
            ++driver.retired;
            return KERN_SUCCESS;
        }
        abort();
    case EXTGPU_SELECTOR_WARM_RELEASE_VM_FLR:
        ++driver.releases;
        if (driver.lose_reply) return kIOReturnError;
        assert(in[0] == driver.generation);
        memcpy(out, in, 3 * sizeof(*in));
        out[3] = EXTGPU_WARM_VM_CLOSED;
        driver.retired += driver.count;
        driver.count = 0;
        driver.charged = driver.useful = 0;
        return KERN_SUCCESS;
    default: abort();
    }
}

#define READY_DMA_LAB 1
#define IOConnectCallScalarMethod(c, selector, in, count, out, returned) fake(selector, in, out, returned)
#include "../src/ready_openpci.c"
#include "../src/lkl_openpci_bridge.c"
#include "../src/ready_dma_leases.inc"

static opci_device device;
static lkl_openpci_bridge bridge;
static lkl_openpci_dma_region regions[4096];
static lkl_openpci_dma_bucket hints[2048];
static uint64_t checks, generation;
static void check_pending(uint64_t key, uint64_t charge)
{
    /* Called synchronously by the independent fake at transport entry,
     * even on a driver refusal. Admission is already visible to the owner. */
    assert(device.buffer_count == driver.count + 1);
    assert(device.dma_charged == driver.charged + charge && device.dma_charged <= available());
    assert(device.buffers && device.buffers->coverage.requested_iova == key);
    opci_dma_stats stats;
    assert(opci_dma_snapshot(&device, &stats) == OPCI_E_BUSY);
}
static opci_dma_stats check(void)
{
    opci_dma_stats s;
    assert(opci_dma_snapshot(&device, &s) == OPCI_OK);
    assert(s.generation == driver.generation && s.slots == driver.count && s.slots <= s.slot_limit);
    assert(s.charged == driver.charged && s.useful == driver.useful && s.charged >= s.useful);
    assert(s.limit <= 2047 * MIB && s.limit <= driver.limit && s.reserve <= s.limit);
    assert(s.charged <= s.peak && s.peak <= s.limit - s.reserve);
    uint64_t sum = 0, live = 0;
    for (opci_buffer *b = device.buffers; b; b = b->next) {
        ++live;
        assert(b->coverage.generation == generation);
        sum += cost(b->host, b->coverage.requested_bytes);
    }
    assert(live == driver.count && sum == s.charged);
    ++checks;
    return s;
}
static void setup(uint64_t limit, unsigned slots)
{
    assert(!driver.count && !device.buffers);
    memset(&driver, 0, sizeof(driver));
    memset(&device, 0, sizeof(device));
    memset(&bridge, 0, sizeof(bridge));
    memset(regions, 0, sizeof(regions));
    memset(hints, 0, sizeof(hints));
    assert(!pthread_mutex_init(&device.lock, NULL) && !pthread_mutex_init(&bridge.lock, NULL));
    driver.limit = limit;
    driver.slots = slots;
    driver.generation = ++generation;
    driver.configurable = true;
    assert(query(&device) == OPCI_OK);
    device.claimed = true;
    assert(ready_dma_configure(&bridge.dma_policy));
    bridge.device = &device;
    bridge.dma_regions = regions;
    bridge.dma_capacity = slots;
    bridge.dma_index = hints;
    bridge.dma_index_count = 2048;
    bridge.host_page = getpagesize();
    bridge.next_iova = KEY;
    bridge.direct_bar = true;
    active = &bridge;
    check();
}

static void drain(void)
{
    assert(!device.dma_fault && !device.dma_uncertain);
    driver.fail_retire = false;
    driver.lose_reply = false;
    if (bridge.dma_window) {
        assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_OK);
        for (unsigned i = 0; i < bridge.dma_capacity; ++i)
            if (regions[i].buffer) assert(opci_dma_unregister(&regions[i].buffer) == OPCI_OK);
    }
    assert(!check().slots && !driver.charged && !device.buffers);
    pthread_mutex_destroy(&device.lock);
    pthread_mutex_destroy(&bridge.lock);
    active = NULL;
}

/* End a negative test without a second release or a pretend driver
 * acknowledgement. Dispose only of the independent fake's heap tokens.
 * The last reported snapshot deliberately retains all outstanding bytes. */
static void discard_simulation(unsigned scenario)
{
    const opci_dma_stats s = check();
    assert(device.claimed && s.fault && (s.slots || !device.dma_started));
    printf("FAULT scenario=%u retained=%llu slots=%llu uncertain=%llu releases=%u\n",
           scenario, s.charged, s.slots, s.uncertain, driver.releases);
    while (device.buffers) {
        opci_buffer *next = device.buffers->next;
        free(device.buffers);
        device.buffers = next;
    }
    driver.count = 0;
    pthread_mutex_destroy(&device.lock);
    pthread_mutex_destroy(&bridge.lock);
    active = NULL;
}

static void window(void)
{
    assert(pci_add("openpci", (void *)RAM, 4096 * MIB) == &pci_device);
    assert(bridge.dynamic_dma && bridge.dma_window_bytes == 128 * MIB);
    assert(check().useful == 128 * MIB);
}

static opci_status reg(uint64_t key, uint64_t bytes, opci_buffer **buffer)
{
    opci_dma_coverage coverage;
    return opci_dma_register(&device, key, (void *)RAM, bytes, buffer, &coverage);
}

static void options(void)
{
    ready_dma_policy p;
    const char *invalid[][2] = {
        {"READY_LINUX_GPU_MEM_MB","-1"}, {"READY_LINUX_GPU_MEM_MB","4096M"},
        {"READY_LINUX_GPU_MEM_MB","18446744073709551616"}, {"READY_LINUX_GPU_MEM_MB","8192"},
        {"READY_LINUX_GPU_DMA_BUDGET_MB","2048"}, {"READY_LINUX_GPU_DMA_BUDGET_MB","0"},
        {"READY_LINUX_GPU_DMA_WINDOW_MB","32"}, {"READY_LINUX_GPU_DMA_WINDOW_MB","129"},
        {"READY_DMA_DYNAMIC","false"}, {"READY_DMA_BUS_ALIGN_KB","32"},
        {"READY_DMA_BUS_ALIGN_KB","96"}, {"READY_AMD_GTT_MB","0"}, {"READY_AMD_GTT_MB","2048"},
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        setenv(invalid[i][0], invalid[i][1], 1);
        assert(!ready_dma_configure(&p));
        unsetenv(invalid[i][0]);
    }
    assert(ready_dma_configure(&p) && p.ram == 4096 * MIB && p.window == 128 * MIB);
    assert(ready_dma_validate_command(&p, "mem=4096M loglevel=4 noirqdebug", true));
    assert(ready_dma_validate_command(&p, "quiet mem=4G", true));
    assert(!ready_dma_validate_command(&p, "mem=1024M", true));
    assert(!ready_dma_validate_command(&p, "mem=4G mem=4G", true));
    assert(!ready_dma_validate_command(&p, "mem=4G mem", true));
    assert(!ready_dma_kernel_options(&p, "quiet mem"));
    assert(!ready_dma_validate_command(&p, "mem=4096Mmore", true));
    assert(!ready_dma_validate_command(&p, "quiet", true));
    assert(ready_dma_gtt_limit(&p, READY_DMA_PLATFORM) <= 1919);
    assert(!ready_dma_kernel_options(&p, "loglevel=4 mem=5120M"));
    assert(!ready_dma_kernel_options(&p, "amdgpu.gttsize=-1"));
    assert(!ready_dma_kernel_options(&p, "amdgpu.gttsize=1760 amdgpu.gttsize=1024"));
    assert(!ready_dma_kernel_options(&p, "memmap=32M"));
    assert(!ready_dma_kernel_options(&p, "mem=1024M%llu"));
    assert(ready_dma_configure(&p) && ready_dma_gtt_limit(&p, 512 * MIB) == 338);
    assert(ready_dma_gtt_limit(&p, READY_DMA_PLATFORM) == 1712);
    assert(ready_dma_kernel_options(&p, "note=amdgpu.gttsize=1760") && !p.gtt_in_cmdline);
    assert(ready_dma_kernel_options(&p, "amdgpu.gttsize=320") && p.gtt_in_cmdline && p.gtt_mib == 320);
    setenv("READY_AMD_GTT_MB", "768", 1);
    assert(ready_dma_configure(&p) && !ready_dma_kernel_options(&p, "amdgpu.gttsize=320"));
    unsetenv("READY_AMD_GTT_MB");
    setenv("READY_LINUX_GPU_DMA_BUDGET_MB", "128", 1);
    assert(!ready_dma_configure(&p));
    unsetenv("READY_LINUX_GPU_DMA_BUDGET_MB");
    setenv("READY_DMA_DYNAMIC","0",1);
    assert(ready_dma_configure(&p) && p.window == p.ram && p.ram == 1024 * MIB);
    setenv("READY_LINUX_GPU_MEM_MB", "4096", 1);
    assert(!ready_dma_configure(&p));
    unsetenv("READY_LINUX_GPU_MEM_MB");
    unsetenv("READY_DMA_DYNAMIC");
    uint64_t n, cursor = UINT64_MAX - PAGE;
    assert(ready_dma_key(&cursor, PAGE, &n) && !ready_dma_key(&cursor, 1, &n));
    const uint64_t alignments[] = {4096, 16384, 65536, 2 * MIB};
    for (size_t i = 0; i < sizeof(alignments) / sizeof(*alignments); ++i) {
        uint64_t align = alignments[i];
        assert(ready_dma_charge(RAM + align, PAGE, &n) && n == cost(RAM + align, PAGE));
        assert(!ready_dma_charge(UINT64_MAX - align + 1, align, &n));
    }
}

static void boundaries(void)
{
    opci_buffer *a = NULL, *b = NULL;
    setup(5 * 1024 * MIB, 2);
    assert(device.max_dma_bytes == 2047 * MIB);
    for (unsigned i = 2; i <= 5; ++i) {
        uint64_t bytes = i * 1024 * MIB;
        assert(opci_set_dma_budget(&device, bytes) == OPCI_E_CAPACITY);
        assert(reg(KEY, bytes, &a) == OPCI_E_CAPACITY && !a);
        check();
    }
    assert(!driver.calls && !driver.budget_calls);
    const uint64_t limit = READY_DMA_PLATFORM;
    const uint64_t highest = limit - ready_dma_reserve(limit) - 2 * PAGE;
    assert(!((highest | KEY) % PAGE));
    assert(reg(KEY, highest + PAGE, &a) == OPCI_E_CAPACITY && !driver.calls);
    assert(reg(KEY, highest, &a) == OPCI_OK && driver.calls == 1);
    opci_dma_stats bound = check();
    assert(bound.peak + bound.reserve == limit && bound.peak == driver.peak);
    assert(reg(KEY + highest, PAGE, &b) == OPCI_E_CAPACITY && driver.calls == 1);
    assert(opci_dma_unregister(&a) == OPCI_OK && !check().slots);
    printf("BOUNDARY limit=%llu useful=%llu charged_peak=%llu reserve=%llu margin_min=%llu calls=%llu "
           "refused=%llu residual=%llu\n", limit, highest, bound.peak, bound.reserve,
           bound.limit - bound.peak - bound.reserve, driver.calls, check().refused, check().slots);
    drain();
    setup(5 * 1024 * MIB, 2);
    assert(opci_set_dma_budget(&device, 256 * MIB) == OPCI_OK && driver.budget_calls == 1);
    assert(opci_set_dma_budget(&device, 257 * MIB) == OPCI_E_CAPACITY);
    const uint64_t exact = 248 * MIB - 2 * PAGE;
    assert(ready_dma_fits(256 * MIB, 0, exact + 2 * PAGE));
    assert(!ready_dma_fits(256 * MIB, 0, exact + 2 * PAGE + 1));
    assert(!ready_dma_fits(256 * MIB, UINT64_MAX, 1));
    opci_dma_stats busy;
    assert(!pthread_mutex_lock(&device.lock));
    assert(opci_dma_snapshot(&device, &busy) == OPCI_E_BUSY);
    assert(!pthread_mutex_unlock(&device.lock));
    assert(reg(KEY, exact + 1, &a) != OPCI_OK && !driver.calls);
    assert(reg(KEY, exact + PAGE, &a) == OPCI_E_CAPACITY && !driver.calls);
    assert(reg(KEY, exact, &a) == OPCI_OK);
    opci_dma_stats full = check();
    assert(full.charged + full.reserve == full.limit && full.limit == 256 * MIB);
    assert(reg(KEY + exact, PAGE, &b) == OPCI_E_CAPACITY && driver.calls == 1);
    assert(opci_set_dma_budget(&device, PAGE) == OPCI_E_BUSY);
    assert(opci_dma_unregister(&a) == OPCI_OK);
    check();
    assert(reg(KEY, PAGE, &a) == OPCI_OK && reg(KEY + PAGE, PAGE, &b) == OPCI_OK);
    assert(check().useful == PAGE * 2);
    opci_buffer *c = NULL;
    assert(reg(KEY + PAGE * 2, PAGE, &c) == OPCI_E_CAPACITY && driver.calls == 3);
    assert(opci_dma_unregister(&a) == OPCI_OK && check().useful == PAGE);
    assert(opci_dma_unregister(&b) == OPCI_OK);
    drain();
    setup(512 * MIB, 10);
    device.capabilities &= ~EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET;
    assert(opci_set_dma_budget(&device, 160 * MIB) == OPCI_OK && !driver.budget_calls);
    assert(reg(KEY, 160 * MIB, &a) == OPCI_E_CAPACITY && !driver.calls);
    drain();
}

static void raised(void)
{
    opci_buffer *a = NULL;
    setup(512 * MIB, 4);
    assert(opci_raise_dma_budget(&device, 2048 * MIB) == OPCI_E_CAPACITY && !driver.budget_calls);
    driver.raising = true;
    assert(opci_raise_dma_budget(&device, 2047 * MIB) == OPCI_OK && driver.budget_calls == 1);
    const uint64_t highest = READY_DMA_PLATFORM - ready_dma_reserve(READY_DMA_PLATFORM) - 2 * PAGE;
    assert(reg(KEY, highest + PAGE, &a) == OPCI_E_CAPACITY && !driver.calls);
    assert(reg(KEY, highest, &a) == OPCI_OK);
    assert(check().limit == READY_DMA_PLATFORM);
    assert(opci_raise_dma_budget(&device, 2047 * MIB) == OPCI_E_BUSY);
    assert(opci_dma_unregister(&a) == OPCI_OK);
    drain();
    setup(512 * MIB, 4);
    device.capabilities &= ~EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET;
    assert(opci_raise_dma_budget(&device, 1024 * MIB) == OPCI_E_UNSUPPORTED && !driver.budget_calls);
    assert(device.max_dma_bytes == 512 * MIB);
    drain();
    setup(512 * MIB, 4);
    driver.raising = driver.malformed_budget = true;
    assert(opci_raise_dma_budget(&device, 1024 * MIB) == OPCI_E_PROTOCOL && device.max_dma_bytes == 512 * MIB);
    assert(reg(KEY, PAGE, &a) != OPCI_OK);
    discard_simulation(6);
}

static void rollback(void)
{
    setup(512 * MIB, 16);
    window();
    opci_buffer *a = NULL, *b = NULL;
    driver.partial = true;
    assert(reg(2 * KEY, MIB, &a) == OPCI_E_COVERAGE && !a);
    assert(check().slots == 1);
    driver.partial = false;
    driver.truncate = true;
    assert(reg(2 * KEY, MIB, &a) == OPCI_E_PROTOCOL && !a);
    assert(check().slots == 1);
    driver.truncate = false;
    driver.refuse = true;
    assert(reg(2 * KEY, MIB, &a) == OPCI_E_CAPACITY && !a);
    assert(check().slots == 1);
    driver.refuse = false;
    driver.ambiguous = true;
    assert(reg(2 * KEY, MIB, &a) == OPCI_E_UNSAFE && a);
    driver.ambiguous = false;
    driver.fail_retire = true;
    assert(opci_dma_unregister(&a) == OPCI_E_UNSAFE && a && check().uncertain == 1);
    uint64_t before = driver.calls;
    assert(reg(3 * KEY, MIB, &b) == OPCI_E_UNSAFE && driver.calls == before);
    driver.fail_retire = false;
    assert(opci_dma_unregister(&a) == OPCI_OK && check().uncertain == 0);
    assert(reg(2 * KEY, MIB, &b) == OPCI_OK);
    ++device.generation;
    assert(opci_dma_unregister(&b) == OPCI_E_STALE && b);
    --device.generation;
    assert(check().slots == 2 && check().uncertain == 1);
    assert(reg(3 * KEY, MIB, &a) == OPCI_E_UNSAFE && !a);
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_E_UNSAFE && !driver.releases);
    discard_simulation(1);
    setup(512 * MIB, 16);
    window();
    assert(reg(2 * KEY, MIB, &b) == OPCI_OK);
    driver.lose_reply = true;
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_E_UNSAFE);
    assert(bridge.dma_window && check().slots == 2 && check().uncertain == 2 && device.ownership_uncertain);
    assert(reg(3 * KEY, MIB, &a) == OPCI_E_UNSAFE);
    assert(opci_dma_unregister(&b) == OPCI_E_UNSAFE && !driver.unregisters);
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_E_UNSAFE && driver.releases == 1);
    discard_simulation(2);
}

static void negotiation(void)
{
    opci_buffer *a = NULL;
    setup(512 * MIB, 16);
    driver.unsupported_budget = true;
    assert(!opci_set_dma_budget(&device, 256 * MIB));
    assert(check().dext_budget == 512 * MIB && check().limit == 256 * MIB);
    assert(reg(KEY, 256 * MIB, &a) == OPCI_E_CAPACITY && !driver.calls);
    drain();

    setup(512 * MIB, 16);
    driver.malformed_budget = true;
    assert(opci_set_dma_budget(&device, 256 * MIB) == OPCI_E_PROTOCOL);
    assert(check().fault && !device.dma_started);
    assert(reg(KEY, PAGE, &a) == OPCI_E_UNSAFE && !driver.calls);
    discard_simulation(4);

    setup(512 * MIB, 16);
    driver.malformed_enable = true;
    assert(!pci_add("openpci", (void *)RAM, 4096 * MIB) && bridge.dma_frozen);
    assert(check().uncertain == 1 && bridge.dma_window);
    assert(reg(2 * KEY, MIB, &a) == OPCI_E_UNSAFE && driver.calls == 1);
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_E_UNSAFE && !driver.releases);
    discard_simulation(5);
}

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static unsigned arrived, participants;
static opci_buffer *winner[8];
static void *race(void *arg)
{
    uintptr_t n = (uintptr_t)arg;
    pthread_mutex_lock(&gate);
    ++arrived;
    pthread_cond_broadcast(&cv);
    while (arrived < participants) pthread_cond_wait(&cv, &gate);
    pthread_mutex_unlock(&gate);
    opci_status status = reg(KEY + n * 256 * MIB, 248 * MIB - 2 * PAGE, &winner[n]);
    assert(status == OPCI_OK || status == OPCI_E_CAPACITY);
    return NULL;
}
static void races(void)
{
    for (unsigned count = 1; count <= 8; count *= 2) {
        setup(256 * MIB, 8);
        pthread_t threads[8];
        arrived = 0;
        participants = count;
        for (uintptr_t n = 0; n < count; ++n) assert(!pthread_create(&threads[n], NULL, race, (void *)n));
        for (unsigned n = 0; n < count; ++n) assert(!pthread_join(threads[n], NULL));
        assert(driver.calls == 1 && check().refused == count - 1);
        for (unsigned n = 0; n < count; ++n)
            if (winner[n]) assert(opci_dma_unregister(&winner[n]) == OPCI_OK);
        assert(!check().slots);
        drain();
    }
}

static void mapping(void)
{
    setup(512 * MIB, 64);
    window();
    assert(!pci_map_page(&pci_device, (void *)(UINTPTR_MAX - 100), 200));
    assert(!pci_map_page(&pci_device, (void *)(RAM - 1), 65536));
    assert(!pci_map_page(&pci_device, (void *)(RAM + 4096 * MIB - 8192), 16384));
    assert(driver.calls == 1);
    const uintptr_t imported = RAM + 8192 * MIB;
    assert(!pci_map_page(&pci_device, (void *)(imported + 1), 65536));
    assert(!pci_map_page(&pci_device, (void *)imported, 65535) && driver.calls == 1);
    uint64_t imported_bus = pci_map_page(&pci_device, (void *)imported, 65536);
    assert(imported_bus && check().useful == 128 * MIB + 65536);
    assert(pci_map_page(&pci_device, (void *)(imported + 7), 12) == imported_bus + 7);
    pci_unmap_page(&pci_device, imported_bus, 65536);
    assert(check().slots == 2 && !regions[0].lazy);
    pci_unmap_page(&pci_device, imported_bus + 7, 12);
    assert(check().slots == 1);
    const uintptr_t start = RAM + 256 * MIB;
    uint64_t bus = pci_map_page(&pci_device, (void *)(start + 123), 32);
    assert(bus && (bus & 65535) == 123 && check().slots == 2);
    assert(pci_map_page(&pci_device, (void *)(start + 123), 32) == bus);
    assert(regions[0].references == 2 && driver.calls == 3);
    pci_unmap_page(&pci_device, bus, 32);
    assert(regions[0].references == 1 && !evict_unreferenced(&bridge, MIB));
    pci_unmap_page(&pci_device, bus, 32);
    assert(evict_unreferenced(&bridge, MIB) == 1 && check().slots == 1);
    driver.misalign = true;
    bus = pci_map_page(&pci_device, (void *)start, 2 * MIB);
    assert(bus && !(bus % (2 * MIB)) && bridge.dma_realigns == 1);
    assert(regions[0].host_base >= RAM && regions[0].bytes > 2 * MIB);
    pci_unmap_page(&pci_device, bus, 2 * MIB);
    drain();

    setup(136 * MIB, 64);
    window();
    driver.misalign = true;
    assert(!pci_map_page(&pci_device, (void *)start, 2 * MIB));
    assert(bridge.dma_realigns == 1 && driver.calls == 2 && check().slots == 1);
    drain();

    /* The same aperture fits the AMD GTT block with only page alignment. */
    setup(136 * MIB, 64);
    window();
    bridge.amd_gtt = true;
    driver.misalign = true;
    bus = pci_map_page(&pci_device, (void *)start, 2 * MIB);
    assert(bus && !(bus % 65536) && bus % (2 * MIB));
    assert(regions[0].bytes < 2 * MIB + 65536 && !bridge.dma_huge_maps);
    assert(check().slots == 2 && !bridge.dma_refusals);
    pci_unmap_page(&pci_device, bus, 2 * MIB);
    drain();

    setup(512 * MIB, 64);
    window();
    bridge.next_iova = UINT64_MAX - 2 * MIB + 1;
    assert(!pci_map_page(&pci_device, (void *)start, 65536));
    assert(driver.calls == 1);
    drain();
}

static void fragmentation(void)
{
    setup(512 * MIB, 80);
    window();
    const uint64_t span = 8 * MIB, fixed = driver.charged;
    driver.aperture = fixed + 8 * span;
    opci_buffer *a[8] = {0}, *large = NULL;
    for (unsigned i = 0; i < 8; ++i) {
        assert(reg(2 * KEY + i * span, span - 2 * PAGE, a + i) == OPCI_OK);
        check();
    }
    for (unsigned i = 0; i < 8; i += 2) {
        assert(opci_dma_unregister(a + i) == OPCI_OK);
        check();
    }
    assert(driver.aperture - check().charged == 4 * span);
    assert(reg(3 * KEY, 2 * span - 2 * PAGE, &large) == OPCI_E_CAPACITY && !large);
    assert(check().charged == fixed + 4 * span);
    assert(opci_dma_unregister(&a[1]) == OPCI_OK);
    assert(reg(3 * KEY, 2 * span - 2 * PAGE, &large) == OPCI_OK);
    assert(opci_dma_unregister(&large) == OPCI_OK);
    for (unsigned i = 3; i < 8; i += 2) assert(opci_dma_unregister(a + i) == OPCI_OK);
    assert(check().slots == 1);
    drain();

    setup(512 * MIB, 80);
    window();
    uint64_t bus = pci_map_page(&pci_device, (void *)(RAM + 256 * MIB), 65536);
    assert(bus);
    pci_unmap_page(&pci_device, bus, 65536);
    driver.fail_retire = true;
    assert(!evict_unreferenced(&bridge, MIB) && bridge.dma_frozen);
    assert(check().uncertain == 1 && check().slots == 2);
    assert(!pci_map_page(&pci_device, (void *)(RAM + 256 * MIB), 65536));
    assert(driver.calls == 2 && regions[0].retire_pending);
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_E_UNSAFE && !driver.releases);
    discard_simulation(3);
}

static void leases(void)
{
    setup(512 * MIB, 80);
    window();
    ready_dma_owner owner = {.device = &device, .clients = 2};
    ready_dma_ticket a, b;
    const uint64_t bytes = 64 * MIB, charged = cost(RAM, bytes);
    assert(dma_lease_new(&owner, 1, 2 * KEY, (void *)RAM, 280 * MIB, &a) == OPCI_E_CAPACITY);
    assert(driver.calls == 1);
    assert(dma_lease_new(&owner, 1, 2 * KEY, (void *)RAM, bytes, &a) == OPCI_OK);
    assert(dma_usage_locked(&owner, 1).exclusive == charged);
    assert(dma_change(&owner, a, 1, DMA_DUP, 1, NULL));
    assert(dma_change(&owner, a, 1, DMA_CLOSE, 0, NULL));
    assert(!dma_change(&owner, a, 2, DMA_CLOSE, 0, NULL));
    assert(dma_change(&owner, a, 1, DMA_DUP, 2, NULL));
    assert(dma_usage_locked(&owner, 1).shared == charged && dma_usage_locked(&owner, 2).logical == bytes);
    assert(check().slots == 2 && driver.calls == 2);
    uint64_t fence;
    assert(dma_change(&owner, a, 1, DMA_SUBMIT, 0, &fence));
    assert(!dma_change(&owner, a, 1, DMA_SUBMIT, 0, &fence));
    assert(dma_change(&owner, a, 1, DMA_DISCONNECT, 0, NULL));
    assert(dma_change(&owner, a, 2, DMA_CLOSE, 0, NULL));
    assert(check().slots == 2 && dma_usage_locked(&owner, 1).exclusive == charged);
    /* Unrelated client can continue. Same host pages, second bus lease. */
    assert(dma_lease_new(&owner, 2, 3 * KEY, (void *)RAM, bytes, &b) == OPCI_OK);
    assert(check().slots == 3 && check().useful == 128 * MIB + 2 * bytes);
    assert(dma_change(&owner, b, 2, DMA_CLOSE, 0, NULL));
    assert(!dma_change(&owner, a, 1, DMA_COMPLETE, fence + 1, NULL));
    assert(dma_change(&owner, a, 1, DMA_COMPLETE, fence, NULL) && check().slots == 1);
    assert(dma_lease_new(&owner, 2, 2 * KEY, (void *)RAM, bytes, &b) == OPCI_OK);
    assert(!dma_change(&owner, a, 1, DMA_COMPLETE, fence, NULL));
    ready_dma_ticket stale = b;
    --stale.generation;
    assert(!dma_change(&owner, stale, 2, DMA_CLOSE, 0, NULL));
    driver.fail_retire = true;
    assert(!dma_change(&owner, b, 2, DMA_CLOSE, 0, NULL) && check().uncertain == 1);
    assert(!dma_change(&owner, b, 2, DMA_SUBMIT, 0, &fence));
    assert(dma_usage_locked(&owner, 2).exclusive == charged);
    driver.fail_retire = false;
    assert(dma_change(&owner, b, 2, DMA_CLOSE, 0, NULL) && check().slots == 1);
    drain();

    /* A storm of tiny requests must not monopolize all driver slots. */
    setup(512 * MIB, 8);
    window();
    ready_dma_ticket tiny[8];
    unsigned n = 0;
    while (n < 8 && dma_lease_new(&owner, 1, 2 * KEY + n * PAGE, (void *)RAM, PAGE, tiny + n) == OPCI_OK) ++n;
    assert(n == 4 && check().slots == 5 && driver.calls == 5);
    assert(dma_lease_new(&owner, 2, 3 * KEY, (void *)RAM, PAGE, &b) == OPCI_OK);
    assert(dma_change(&owner, b, 2, DMA_CLOSE, 0, NULL));
    for (unsigned i = 0; i < n; ++i) assert(dma_change(&owner, tiny[i], 1, DMA_CLOSE, 0, NULL));
    assert(check().slots == 1);
    drain();
}

static void cache_bench(unsigned span)
{
    setup(512 * MIB, 4096);
    window();
    const unsigned count = 24000;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < count; ++i) {
        /* Same addresses in every variant. Mix hot slots and a cold walk. */
        unsigned slot = i % 4 ? (i * 43) % 80 : (i / 4) % span;
        uint64_t bus = pci_map_page(&pci_device, (void *)(RAM + (128 + slot * 2) * MIB), 65536);
        assert(bus);
        pci_unmap_page(&pci_device, bus, 65536);
    }
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    opci_dma_stats s = check();
    printf("CACHE span=%u operations=%u ns=%llu scans=%llu hits=%llu "
           "misses=%llu retries=%llu evicted=%llu charged_peak=%llu margin_min=%llu empty=%llu\n",
           span, count, elapsed, bridge.dma_scanned, bridge.dma_hits,
           bridge.dma_misses, bridge.dma_refusals, bridge.dma_evictions, s.peak, s.limit-s.reserve-s.peak,
           bridge.dma_negative);
    drain();
}

static void overlaps(void)
{
    setup(512 * MIB, 16);
    window();
    const uint64_t start = RAM + 256 * MIB;
    const uint64_t first = pci_map_page(&pci_device, (void *)start, 65536);
    const uint64_t larger = pci_map_page(&pci_device, (void *)start, 4 * MIB);
    assert(first && larger && first != larger && check().slots == 3);
    assert(hints[128].overlaps == 2 && hints[129].overlaps == 1);
    assert(pci_map_page(&pci_device, (void *)(start + 2 * MIB), 65536) == larger + 2 * MIB);
    pci_unmap_page(&pci_device, larger, 4 * MIB);
    assert(!evict_unreferenced(&bridge, MIB));
    pci_unmap_page(&pci_device, larger + 2 * MIB, 65536);
    assert(evict_unreferenced(&bridge, MIB) == 1 && check().slots == 2);
    assert(hints[128].overlaps == 1 && !hints[128].recent && !hints[129].overlaps);
    assert(pci_map_page(&pci_device, (void *)start, 65536) == first && driver.calls == 3);
    pci_unmap_page(&pci_device, first, 65536);
    pci_unmap_page(&pci_device, first, 65536);
    assert(evict_unreferenced(&bridge, MIB) == 1 && !hints[128].overlaps && !hints[128].recent);
    drain();
}

static uint32_t random_state = SEED;
static uint32_t next_random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static uint64_t touch(unsigned chunk, bool keep)
{
    const uint64_t bus = pci_map_page(&pci_device, (void *)(RAM + (128 + chunk * 2) * MIB), 65536);
    if (bus && !keep) pci_unmap_page(&pci_device, bus, 65536);
    return bus;
}

/* Memory that rests goes back to the Mac. Memory in use never does. */
static void idle(void)
{
    const uint64_t second = UINT64_C(1000000000);
    setup(2047 * MIB, 256);
    window();
    for (unsigned i = 0; i < 64; ++i) assert(touch(i, i == 5));
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    assert(check().slots == 65 && !lkl_openpci_bridge_trim(&bridge, now + second, false));
    assert(touch(0, false)); /* used again: no longer the oldest */
    unsigned returned = 0;
    while (lkl_openpci_bridge_trim(&bridge, now + 60 * second, false)) ++returned;
    assert(returned == 31 && check().slots == 34); /* 64 MiB may rest */
    assert(hints[64].overlaps && !hints[65].overlaps && hints[69].overlaps);
    assert(!lkl_openpci_bridge_trim(&bridge, now + second, true));
    while (lkl_openpci_bridge_trim(&bridge, now + 3 * second, true)) ++returned;
    assert(returned == 63 && check().slots == 2 && regions[5].references == 1);
    assert(bridge.trim_count == 63 && bridge.trimmed_bytes == 126 * MIB);
    assert(touch(9, false)); /* and it comes back on demand */
    driver.fail_retire = true;
    assert(!lkl_openpci_bridge_trim(&bridge, now + 90 * second, true) && bridge.dma_frozen);
    assert(check().uncertain == 1 && !touch(10, false));
    discard_simulation(7);
}

/* A game that wants everything gets everything, up to the ceiling. */
static void demand(void)
{
    setup(512 * MIB, 4096);
    driver.raising = true;
    assert(opci_raise_dma_budget(&device, 2047 * MIB) == OPCI_OK);
    window();
    static uint64_t live[2048];
    unsigned n = 0;
    while (n < 1900 && (live[n] = touch(n, true))) ++n;
    const opci_dma_stats full = check();
    assert(n > 900 && bridge.dma_narrow && full.useful > 1850 * MIB);
    const unsigned narrow = n;
    pci_unmap_page(&pci_device, live[0], 65536);
    live[0] = 0;
    const uint64_t large = pci_map_page(&pci_device, (void *)(RAM + (128 + 2 * n) * MIB), 65536);
    assert(large && check().peak <= full.limit - full.reserve && hints[64].overlaps == 0);
    pci_unmap_page(&pci_device, large, 65536);
    for (unsigned i = 1; i < n; ++i) pci_unmap_page(&pci_device, live[i], 65536);
    printf("DEMAND limit=%llu useful=%llu charged=%llu chunks=%u narrow=%llu\n", full.limit, full.useful,
           full.charged, narrow, bridge.dma_narrow);
    drain();

    /* Enough bytes, but in pieces: keep giving back until it fits. */
    setup(2047 * MIB, 256);
    window();
    driver.aperture = driver.charged + 40 * cost(RAM, 2 * MIB + 65536);
    uint64_t first = 0;
    for (unsigned i = 0; i < 40; ++i) {
        const uint64_t bus = touch(i * 7 % 40, !i);
        assert(bus);
        if (!i) first = bus;
    }
    assert(!bridge.dma_evictions && check().slots == 41);
    const uint64_t whole = pci_map_page(&pci_device, (void *)(RAM + 1024 * MIB), 32 * MIB);
    assert(whole && bridge.dma_evictions > 16 && bridge.dma_refusals > 1);
    printf("PIECES evicted=%llu refusals=%llu\n", bridge.dma_evictions, bridge.dma_refusals);
    pci_unmap_page(&pci_device, whole, 32 * MIB);
    pci_unmap_page(&pci_device, first, 65536);
    drain();
}

static void trace(FILE *file, unsigned step)
{
    static uint64_t epoch;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!step) epoch = now;
    opci_dma_stats s = check();
    fprintf(file, "%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", step,
        now - epoch, s.limit, s.reserve, s.useful, s.charged, s.peak, s.limit - s.reserve - s.charged,
        s.slots, bridge.dma_hits, bridge.dma_misses, s.refused, bridge.dma_realigns);
}

static void random_maps(FILE *file)
{
    setup(512 * MIB, 4096);
    window();
    uint64_t live[256] = {0};
    trace(file, 0);
    for (unsigned i = 1; i <= 16000; ++i) {
        const unsigned n = next_random() % 256;
        if (live[n]) {
            pci_unmap_page(&pci_device, live[n], 65536);
            live[n] = 0;
        } else {
            driver.refuse = !(next_random() % 41);
            driver.misalign = !(next_random() % 13);
            live[n] = pci_map_page(&pci_device, (void *)(RAM + 128 * MIB + n * 2 * MIB), 65536);
            if (live[n]) assert(!(live[n] & 65535));
        }
        check();
        if (i % 100 == 0) trace(file, i);
    }
    for (unsigned i = 0; i < 256; ++i) if (live[i]) {
        pci_unmap_page(&pci_device, live[i], 65536);
        check();
    }
    while (evict_unreferenced(&bridge, UINT64_MAX)) check();
    assert(driver.count == 1);
    trace(file, 16001);
    assert(opci_warm_release_flr(&device, &bridge.dma_window) == OPCI_OK);
    trace(file, 16002);
    opci_dma_stats s = check();
    printf("RANDOM seed=%u checks=%llu limit=%llu charged_peak=%llu reserve=%llu margin_min=%llu "
           "fake_peak=%llu misses=%llu hits=%llu realigns=%llu refusals=%llu retired=%llu residual=%llu\n",
           SEED, checks, s.limit, s.peak, s.reserve, s.limit - s.reserve - s.peak, driver.peak,
           bridge.dma_misses, bridge.dma_hits, bridge.dma_realigns, s.refused, s.retired, s.slots);
    drain();
}

static void stream(bool reuse)
{
    setup(512 * MIB, 16);
    window();
    const size_t bytes = 8 * MIB;
    unsigned char *source, *target[2];
    opci_buffer *mapped[2] = {NULL, NULL};
    assert(!posix_memalign((void **)&source, PAGE, bytes));
    for (unsigned i = 0; i < 2; ++i) assert(!posix_memalign((void **)&target[i], PAGE, bytes));
    CC_SHA256_CTX input, output;
    assert(CC_SHA256_Init(&input) && CC_SHA256_Init(&output));
    uint64_t registration_ns = 0, copy_ns = 0;
    for (unsigned block = 0; block < 1024; ++block) {
        const unsigned n = block % 2;
        const uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!reuse || !mapped[n]) {
            if (mapped[n]) assert(opci_dma_unregister(&mapped[n]) == OPCI_OK);
            opci_dma_coverage span;
            assert(opci_dma_register(&device, 2 * KEY + block * (uint64_t)bytes, target[n],
                                     bytes, &mapped[n], &span) == OPCI_OK);
        }
        registration_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - before;
        check();
        for (size_t j = 0; j < bytes / sizeof(uint64_t); ++j)
            ((uint64_t *)source)[j] = ((uint64_t)block << 32) ^ (j * UINT64_C(0x9e3779b97f4a7c15));
        unsigned char a[32], b[32];
        assert(CC_SHA256(source, (CC_LONG)bytes, a));
        const uint64_t copy_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        memcpy(target[n], source, bytes);
        copy_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - copy_start;
        assert(CC_SHA256(target[n], (CC_LONG)bytes, b) && !memcmp(a, b, sizeof(a)));
        assert(CC_SHA256_Update(&input, source, (CC_LONG)bytes));
        assert(CC_SHA256_Update(&output, target[n], (CC_LONG)bytes));
    }
    unsigned char a[32], b[32];
    assert(CC_SHA256_Final(a, &input) && CC_SHA256_Final(b, &output) && !memcmp(a, b, 32));
    for (unsigned i = 0; i < 2; ++i) {
        assert(opci_dma_unregister(&mapped[i]) == OPCI_OK);
        free(target[i]);
    }
    free(source);
    opci_dma_stats s = check();
    assert(driver.calls == (reuse ? 3 : 1025));
    printf("STREAM logical_bytes=8589934592 blocks=1024 buffer_bytes=%zu charged_peak=%llu reserve=%llu "
           "margin_min=%llu reuse=%d calls=%llu reg_ns=%llu copy_ns=%llu sha256=",
           bytes, s.peak, s.reserve, s.limit - s.reserve - s.peak, reuse, driver.calls - 1, registration_ns, copy_ns);
    for (unsigned i = 0; i < 32; ++i) printf("%02x", a[i]);
    puts("");
    drain();
}

static void sparse_staging(void)
{
    /* A synthetic writer knows its exact changed ranges. Each ring slot
     * must catch up independently. Losing history forces a complete copy. */
    setup(512 * MIB, 16);
    window();
    const size_t bytes = 8 * MIB;
    unsigned char *source = calloc(1, bytes), *target[2];
    opci_buffer *mapped[2] = {NULL, NULL};
    assert(source);
    for (unsigned i = 0; i < 2; ++i) {
        opci_dma_coverage span;
        assert(!posix_memalign((void **)&target[i], PAGE, bytes));
        assert(opci_dma_register(&device, 2 * KEY + i * bytes, target[i], bytes, mapped + i, &span) == OPCI_OK);
    }
    uint64_t copied = 0, refresh = 0;
    unsigned prior[2] = {0, 0};
    for (unsigned i = 1; i <= 256; ++i) {
        unsigned slot = i % 2;
        memset(source + ((i * 43) % (bytes / PAGE)) * PAGE, (int)i, PAGE);
        if (i == 99) prior[0] = prior[1] = 0; // missing invalidation sequence
        if (!prior[slot]) {
            ++refresh;
            memcpy(target[slot], source, bytes);
            copied += bytes;
        } else {
            for (unsigned j = prior[slot] + 1; j <= i; ++j) {
                size_t offset = ((j * 43) % (bytes / PAGE)) * PAGE;
                assert(offset <= bytes - PAGE);
                memcpy(target[slot] + offset, source + offset, PAGE);
                copied += PAGE;
            }
        }
        prior[slot] = i;
        assert(!memcmp(target[slot], source, bytes));
        check();
    }
    assert(refresh == 4 && copied < 256 * bytes);
    printf("SPARSE logical_bytes=%zu copied=%llu refreshes=%llu charged_peak=%llu\n",
           256 * bytes, copied, refresh, check().peak);
    for (unsigned i = 0; i < 2; ++i) {
        assert(opci_dma_unregister(mapped + i) == OPCI_OK);
        free(target[i]);
    }
    free(source);
    drain();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    options();
    boundaries();
    raised();
    rollback();
    negotiation();
    races();
    mapping();
    fragmentation();
    leases();
    overlaps();
    idle();
    demand();
    for (unsigned trial = 0; trial < 3; ++trial)
        for (unsigned span = 128; span <= 256; span *= 2)
            cache_bench(span);
    FILE *file = fopen(argv[1], "w");
    assert(file);
    fputs("step,ns,limit,reserve,useful,charged,peak,margin,slots,hits,misses,refusals,realigns\n", file);
    random_maps(file);
    assert(!fclose(file));
    stream(false);
    stream(true);
    sparse_staging();
    puts("PASS CPU only, no driver calls beyond admission");
}
