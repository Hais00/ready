/* SPDX-License-Identifier: MIT
 * Simulated OpenPCI DEXT (READY_OPENPCI_SIM=<profile>), included by
 * ready_openpci.c. It answers the same scalar selectors, memory mappings and
 * asynchronous interrupt arming as the driver, for one PCI function whose
 * identity, config space and BARs come from a profile. Everything above the
 * transport (ownership state machine, DMA bookkeeping, the bridge, Linux and
 * its drivers) runs unchanged. No hardware is touched in this mode: real
 * endpoints are not even enumerated.
 *
 * BARs are anonymous memory (register reads return what was written), DMA
 * registrations get DART-like bus addresses (16 KiB granules with a guard
 * granule between mappings, 2047 MiB window), no interrupt is ever raised.
 * The release paths enforce the driver's preconditions; violating them, or
 * ending the process while owning the device, is reported as the quarantine
 * the real driver would apply. */

#define SIM_REGISTRY_ID UINT64_C(0x53494d0000000001)
#define SIM_PCI_REGISTRY_ID UINT64_C(0x53494d0000000002)
#define SIM_DART_BASE UINT64_C(0x80000000)
#define SIM_DART_BYTES UINT64_C(0x7ff00000)
#define SIM_DART_GRANULE UINT64_C(0x4000)

enum { SIM_BAR_MEM32 = 0, SIM_BAR_MEM64 = 4, SIM_BAR_PREFETCH = 8, SIM_BAR_IO = 1 };
struct sim_bar { uint64_t size; uint32_t flags; };
struct sim_profile {
    const char *name, *description;
    uint16_t vendor, device, subsystem_vendor, subsystem;
    uint8_t revision;
    uint32_t class_code;
    struct sim_bar bar[6];
    uint8_t link_speed, link_width;
    bool resizable_bar;
};
static const struct sim_profile sim_profiles[] = {
    {"polaris10", "AMD Radeon RX 580 (Polaris10, GCN4)", 0x1002, 0x67df, 0x1da2, 0xe366, 0xe7, 0x030000,
     {{256u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0}, {2u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0},
      {256, SIM_BAR_IO}, {256u << 10, SIM_BAR_MEM32}}, 3, 16, false},
    {"navi10", "AMD Radeon RX 5700 XT (Navi10, RDNA1)", 0x1002, 0x731f, 0x1002, 0x0b36, 0xc1, 0x030000,
     {{256u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0}, {2u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0},
      {256, SIM_BAR_IO}, {512u << 10, SIM_BAR_MEM32}}, 4, 16, true},
    {"navi21", "AMD Radeon RX 6800 XT (Navi21, RDNA2)", 0x1002, 0x73bf, 0x1002, 0x0e3a, 0xc1, 0x030000,
     {{256u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0}, {2u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0},
      {256, SIM_BAR_IO}, {1u << 20, SIM_BAR_MEM32}}, 4, 16, true},
    {"tu102", "NVIDIA GeForce RTX 2080 Ti (TU102)", 0x10de, 0x1e07, 0x10de, 0x12fa, 0xa1, 0x030000,
     {{16u << 20, SIM_BAR_MEM32}, {256u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0},
      {32u << 20, SIM_BAR_MEM64 | SIM_BAR_PREFETCH}, {0, 0}, {128, SIM_BAR_IO}}, 3, 16, false},
};

struct sim_region { uint64_t iova, bus, size; bool dynamic; };
struct sim_dext {
    const struct sim_profile *profile;
    pthread_mutex_t lock;
    uint8_t config[4096];
    void *bar_memory[6];
    uint32_t mapped;          /* BARs mapped into this process */
    bool claimed, authorized, exported, retired, irq_setup, dynamic, quarantined;
    uint64_t generation, budget, irq_mask[OPCI_IRQ_WORDS];
    struct sim_region *regions;
    size_t region_count;
    uint64_t window_iova;
};
static struct sim_dext *sim_device; /* one simulated function per process, like the hardware */

static const struct sim_profile *sim_profile_selected(void)
{
    const char *name = getenv("READY_OPENPCI_SIM");
    if (!name || !*name || !strcmp(name, "0")) return NULL;
    for (size_t i = 0; i < sizeof(sim_profiles) / sizeof(sim_profiles[0]); ++i)
        if (!strcmp(name, sim_profiles[i].name)) return &sim_profiles[i];
    fprintf(stderr, "READY_OPENPCI_SIM unknown profile '%s' (polaris10, navi10, navi21, tu102)\n", name);
    return NULL;
}

static void sim_put(uint8_t *config, uint32_t offset, uint32_t width, uint32_t value)
{ for (uint32_t i = 0; i < width; ++i) config[offset + i] = (uint8_t)(value >> (8 * i)); }
static uint32_t sim_get(const uint8_t *config, uint32_t offset, uint32_t width)
{ uint32_t v = 0; for (uint32_t i = 0; i < width; ++i) v |= (uint32_t)config[offset + i] << (8 * i); return v; }

static void sim_build_config(struct sim_dext *s)
{
    const struct sim_profile *p = s->profile;
    uint8_t *c = s->config;
    memset(c, 0, sizeof(s->config));
    sim_put(c, 0x00, 2, p->vendor);
    sim_put(c, 0x02, 2, p->device);
    sim_put(c, 0x04, 2, 0x0000);              /* command: decode off until Linux enables it */
    sim_put(c, 0x06, 2, 0x0010);              /* status: capabilities list */
    sim_put(c, 0x08, 4, (p->class_code << 8) | p->revision);
    sim_put(c, 0x0e, 1, 0x80);                /* multi-function header bit as on discrete GPUs */
    /* Raw BAR values as the host assigned them (the bridge presents its own). */
    uint64_t address = UINT64_C(0x6000000000);
    for (unsigned i = 0; i < 6; ++i) {
        const struct sim_bar *b = &p->bar[i];
        if (!b->size) continue;
        if (b->flags & SIM_BAR_IO) { sim_put(c, 0x10 + 4 * i, 4, 0x2000 | 1); continue; }
        address = (address + b->size - 1) & ~(b->size - 1);
        uint32_t low = (uint32_t)address | (b->flags & (SIM_BAR_MEM64 | SIM_BAR_PREFETCH));
        if (!(b->flags & SIM_BAR_MEM64)) low = (uint32_t)(0xfc000000u + (i << 20)) & ~(uint32_t)(b->size - 1);
        sim_put(c, 0x10 + 4 * i, 4, low);
        if (b->flags & SIM_BAR_MEM64) sim_put(c, 0x14 + 4 * i, 4, (uint32_t)(address >> 32));
        address += b->size;
    }
    sim_put(c, 0x2c, 2, p->subsystem_vendor);
    sim_put(c, 0x2e, 2, p->subsystem);
    sim_put(c, 0x34, 1, 0x50);                /* capabilities pointer */
    sim_put(c, 0x3d, 1, 0x01);                /* INTA */
    /* PM (0x50) -> PCI Express (0x64) -> MSI (0xa0). */
    sim_put(c, 0x50, 2, 0x6401);
    sim_put(c, 0x52, 2, 0x0603);
    sim_put(c, 0x64, 2, 0xa010);
    sim_put(c, 0x66, 2, 0x0002);              /* v2, legacy endpoint */
    sim_put(c, 0x68, 4, 0x00008fe0u);         /* device capabilities */
    sim_put(c, 0x70, 4, (uint32_t)p->link_speed | ((uint32_t)p->link_width << 4)); /* link capabilities */
    sim_put(c, 0x72 + 0x00, 2, (uint32_t)p->link_speed | ((uint32_t)p->link_width << 4)); /* link status */
    sim_put(c, 0x8c, 4, (uint32_t)((1u << p->link_speed) - 2)); /* link capabilities 2: speeds vector */
    sim_put(c, 0xa0, 2, 0x0005);
    sim_put(c, 0xa2, 2, 0x0080);              /* 64-bit address, one vector, disabled */
    /* Extended: AER (0x100) -> optional Resizable BAR (0x200). */
    sim_put(c, 0x100, 4, 0x0001 | (1u << 16) | ((p->resizable_bar ? 0x200u : 0u) << 20));
    if (p->resizable_bar) {
        sim_put(c, 0x200, 4, 0x0015 | (1u << 16));
        sim_put(c, 0x204, 4, 0x0000fff0u);    /* BAR0: 1 MiB .. 32 GiB */
        sim_put(c, 0x208, 4, (8u << 8) | 0x20u); /* current size 256 MiB, one resizable BAR */
    }
}

static struct sim_dext *sim_get_device(const struct sim_profile *profile)
{
    if (sim_device) return sim_device->profile == profile ? sim_device : NULL;
    struct sim_dext *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->profile = profile;
    pthread_mutex_init(&s->lock, NULL);
    s->generation = UINT64_C(0x53000000) + (uint64_t)getpid();
    s->budget = EXTGPU_DEFAULT_DMA_BUDGET_BYTES;
    sim_build_config(s);
    for (unsigned i = 0; i < 6; ++i) {
        const uint64_t size = profile->bar[i].size;
        if (!size || (profile->bar[i].flags & SIM_BAR_IO)) continue;
        /* At least one host page per BAR so it can be mapped like a real one. */
        const size_t bytes = size < (uint64_t)getpagesize() ? (size_t)getpagesize() : (size_t)size;
        void *memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (memory == MAP_FAILED) { free(s); return NULL; }
        s->bar_memory[i] = memory;
    }
    s->regions = calloc(EXTGPU_MAX_DMA_REGIONS, sizeof(*s->regions));
    if (!s->regions) { free(s); return NULL; }
    sim_device = s;
    fprintf(stderr, "READY_OPENPCI_SIM device=%04x:%04x profile=%s (%s)\n", profile->vendor, profile->device,
            profile->name, profile->description);
    return s;
}

static void sim_quarantine(struct sim_dext *s, const char *reason)
{
    if (!s->quarantined)
        fprintf(stderr, "READY_OPENPCI_SIM QUARANTINE reason=%s (a real DEXT would need a power cycle)\n", reason);
    s->quarantined = true;
}

static void sim_atexit(void)
{
    struct sim_dext *s = sim_device;
    if (!s) return;
    if (s->claimed || s->mapped || s->region_count || s->irq_setup)
        sim_quarantine(s, "process ended owning the device");
    fprintf(stderr, "READY_OPENPCI_SIM exit claimed=%d mapped=0x%x regions=%zu irq=%d quarantined=%d\n", s->claimed,
            s->mapped, s->region_count, s->irq_setup, s->quarantined);
}

static uint64_t sim_bar_size(const struct sim_dext *s, unsigned bar) { return bar < 6 ? s->profile->bar[bar].size : 0; }

/* First-fit DART allocation with a guard granule after every mapping. */
static bool sim_dart_place(struct sim_dext *s, uint64_t size, uint64_t *bus)
{
    uint64_t candidate = SIM_DART_BASE;
    for (bool moved = true; moved;) {
        moved = false;
        for (size_t i = 0; i < s->region_count; ++i) {
            const struct sim_region *r = &s->regions[i];
            const uint64_t end = r->bus + r->size + SIM_DART_GRANULE;
            if (candidate < end && r->bus < candidate + size + SIM_DART_GRANULE) { candidate = end; moved = true; }
        }
    }
    if (candidate + size > SIM_DART_BASE + SIM_DART_BYTES) return false;
    *bus = candidate;
    return true;
}

static struct sim_region *sim_find_region(struct sim_dext *s, uint64_t iova)
{
    for (size_t i = 0; i < s->region_count; ++i) if (s->regions[i].iova == iova) return &s->regions[i];
    return NULL;
}

static uint64_t sim_dma_bytes(const struct sim_dext *s)
{
    uint64_t total = 0;
    for (size_t i = 0; i < s->region_count; ++i) total += s->regions[i].size;
    return total;
}

static kern_return_t sim_register(struct sim_dext *s, const uint64_t *in, uint64_t *out, bool dynamic)
{
    const uint64_t iova = in[0], host = in[1], size = in[2];
    if (!s->claimed) return kIOReturnNotOpen;
    if (dynamic && !s->dynamic) return kIOReturnNotPermitted;
    if (dynamic && ((iova | host | size) & (SIM_DART_GRANULE - 1))) return kIOReturnNotAligned;
    if (!size || sim_find_region(s, iova)) return size ? kIOReturnStillOpen : kIOReturnBadArgument;
    if (s->region_count >= EXTGPU_MAX_DMA_REGIONS || sim_dma_bytes(s) + size > s->budget) return kIOReturnNoSpace;
    uint64_t bus = 0;
    if (!sim_dart_place(s, size, &bus)) return kIOReturnNoSpace;
    s->regions[s->region_count++] = (struct sim_region){iova, bus, size, dynamic};
    out[0] = 1;
    out[1] = bus;
    out[2] = size;
    return KERN_SUCCESS;
}

static kern_return_t sim_scalar(struct sim_dext *s, uint32_t selector, const uint64_t *in, uint32_t count,
                                uint64_t *out, uint32_t *returned)
{
    (void)count;
    const uint32_t expected = returned ? *returned : 0;
    if (out && expected) memset(out, 0, expected * sizeof(*out));
    if (s->quarantined && selector != EXTGPU_SELECTOR_QUERY_PROTOCOL) return kIOReturnNotPermitted;
    switch (selector) {
    case EXTGPU_SELECTOR_QUERY_PROTOCOL: {
        const uint64_t caps = EXTGPU_CAP_CONFIG_READ | EXTGPU_CAP_CONFIG_WRITE | EXTGPU_CAP_BAR | EXTGPU_CAP_DMA_REGISTER |
            EXTGPU_CAP_IRQ_ASYNC | EXTGPU_CAP_EXCLUSIVE_CLAIM | EXTGPU_CAP_GENERATION | EXTGPU_CAP_SAFE_RELEASE |
            EXTGPU_CAP_IRQ_RETIRE | EXTGPU_CAP_WARM_VM_FLR_RELEASE | EXTGPU_CAP_VM_FLR_PREFLIGHT | EXTGPU_CAP_RESTORE_BARS |
            EXTGPU_CAP_ASSIGNED_BAR_RESTORE | EXTGPU_CAP_IRQ_DRAIN_AND_REARM | EXTGPU_CAP_CONFIGURABLE_DMA_BUDGET |
            EXTGPU_CAP_VM_DYNAMIC_DMA | (s->quarantined ? EXTGPU_STATE_QUARANTINED : 0);
        const uint64_t reply[8] = {EXTGPU_PROTOCOL_MAJOR, EXTGPU_PROTOCOL_MINOR, s->generation, caps,
                                   EXTGPU_MAX_DMA_REGIONS, s->budget, 1, EXTGPU_PROTOCOL_FINGERPRINT};
        memcpy(out, reply, sizeof(reply));
        return KERN_SUCCESS;
    }
    case DIRECT_BAR_CHALLENGE:
        out[0] = arc4random(); out[1] = arc4random(); out[2] = s->generation;
        return KERN_SUCCESS;
    case DIRECT_BAR_AUTHORIZE: s->authorized = true; s->retired = false; return KERN_SUCCESS;
    case DIRECT_BAR_RETIRE:
        if (s->mapped) return kIOReturnBusy;
        s->retired = true;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_CLAIM:
        if (s->claimed) return kIOReturnExclusiveAccess;
        s->claimed = true;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_SET_DMA_BUDGET:
        if (in[0] != s->generation) return kIOReturnBadArgument;
        s->budget = in[1];
        out[0] = in[0]; out[1] = in[1];
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_RELEASE_OWNER:
        if (!s->claimed) return kIOReturnNotOpen;
        if (s->mapped || s->region_count || s->irq_setup) return kIOReturnBusy;
        s->claimed = s->authorized = s->exported = s->retired = s->dynamic = false;
        ++s->generation;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_VM_FLR_PREFLIGHT:
        out[0] = s->generation; out[1] = SIM_PCI_REGISTRY_ID; out[2] = 1;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_RESTORE_BARS:
        out[0] = in[0]; out[1] = in[1];
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_CONFIG_READ:
        *out = sim_get(s->config, (uint32_t)in[0], (uint32_t)in[1]);
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_CONFIG_WRITE: {
        const uint32_t offset = (uint32_t)in[0], width = (uint32_t)in[1], value = (uint32_t)in[2];
        if (offset == 0x04) sim_put(s->config, 4, width < 2 ? width : 2, value & 0x0547u);
        else if (offset >= 0x40) sim_put(s->config, offset, width, value);
        return KERN_SUCCESS;
    }
    case EXTGPU_SELECTOR_GET_BAR_INFO: {
        const unsigned bar = (unsigned)in[0];
        const uint64_t size = sim_bar_size(s, bar);
        if (!size) return kIOReturnNotFound;
        const uint32_t flags = s->profile->bar[bar].flags;
        out[0] = bar;
        out[1] = size;
        out[2] = (flags & SIM_BAR_IO) ? 1u : (flags & SIM_BAR_PREFETCH) ? 0x08u : 0u;
        return KERN_SUCCESS;
    }
    case EXTGPU_SELECTOR_MMIO_READ: case EXTGPU_SELECTOR_MMIO_WRITE: {
        const unsigned bar = (unsigned)in[0];
        const uint64_t offset = in[1], width = in[2];
        if (bar >= 6 || !s->bar_memory[bar] || offset + width > sim_bar_size(s, bar)) return kIOReturnBadArgument;
        uint8_t *at = (uint8_t *)s->bar_memory[bar] + offset;
        if (selector == EXTGPU_SELECTOR_MMIO_WRITE) memcpy(at, &in[3], (size_t)width);
        else memcpy(out, at, (size_t)width);
        return KERN_SUCCESS;
    }
    case EXTGPU_SELECTOR_REGISTER_DMA_REGION: return sim_register(s, in, out, false);
    case EXTGPU_SELECTOR_REGISTER_VM_DYNAMIC_DMA: return sim_register(s, in, out, true);
    case EXTGPU_SELECTOR_UNREGISTER_DMA_REGION: {
        struct sim_region *r = sim_find_region(s, in[0]);
        if (!r) return kIOReturnNotFound;
        *r = s->regions[--s->region_count];
        return KERN_SUCCESS;
    }
    case EXTGPU_SELECTOR_ENABLE_VM_DYNAMIC_DMA:
        if (s->region_count != 1 || s->irq_setup || s->mapped || in[0] != s->generation || in[1] != s->regions[0].iova)
            return kIOReturnNotReady;
        s->dynamic = true;
        s->window_iova = in[1];
        out[0] = in[0]; out[1] = in[1]; out[2] = in[2];
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_SETUP_INTERRUPTS:
        if (s->irq_setup) return kIOReturnBusy;
        s->irq_setup = true;
        *out = 1;
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_SET_IRQ_MASK:
        memcpy(s->irq_mask, in, sizeof(s->irq_mask));
        return KERN_SUCCESS;
    case EXTGPU_SELECTOR_CHECK_INTERRUPT: return KERN_SUCCESS; /* nothing pending */
    case EXTGPU_SELECTOR_RETIRE_INTERRUPTS: s->irq_setup = false; return KERN_SUCCESS;
    case EXTGPU_SELECTOR_WARM_RELEASE_VM_FLR: {
        bool others_dynamic = true;
        for (size_t i = 0; i < s->region_count; ++i)
            if (s->regions[i].iova != in[1] && !s->regions[i].dynamic) others_dynamic = false;
        const char *refusal = !s->claimed ? "not claimed" : in[0] != s->generation ? "generation" :
            s->mapped ? "BAR still mapped" : (s->authorized && s->exported && !s->retired) ? "BAR export not retired" :
            s->irq_setup ? "interrupts not retired" : !sim_find_region(s, in[1]) ? "window not registered" :
            !others_dynamic ? "extra static DMA regions" : NULL;
        if (refusal) {
            fprintf(stderr, "READY_OPENPCI_SIM warm_release refused: %s\n", refusal);
            return kIOReturnNotReady;
        }
        /* Function level reset: the device forgets everything. */
        for (unsigned i = 0; i < 6; ++i)
            if (s->bar_memory[i]) memset(s->bar_memory[i], 0, (size_t)sim_bar_size(s, i));
        sim_build_config(s);
        s->region_count = 0;
        s->claimed = s->authorized = s->exported = s->retired = s->dynamic = false;
        out[0] = in[0]; out[1] = in[1]; out[2] = in[2]; out[3] = EXTGPU_WARM_VM_CLOSED;
        ++s->generation;
        fprintf(stderr, "READY_OPENPCI_SIM warm_release flr=1\n");
        return KERN_SUCCESS;
    }
    default:
        fprintf(stderr, "READY_OPENPCI_SIM unsupported selector=%u\n", selector);
        return kIOReturnUnsupported;
    }
}

static kern_return_t sim_call(struct sim_dext *s, uint32_t selector, const uint64_t *in, uint32_t count,
                              uint64_t *out, uint32_t *returned)
{
    pthread_mutex_lock(&s->lock);
    const kern_return_t kr = sim_scalar(s, selector, in, count, out, returned);
    pthread_mutex_unlock(&s->lock);
    return kr;
}

static kern_return_t sim_map(struct sim_dext *s, uint32_t type, mach_vm_address_t *address, mach_vm_size_t *size)
{
    const unsigned bar = type - EXTGPU_MEMORY_BAR0;
    pthread_mutex_lock(&s->lock);
    kern_return_t kr = KERN_SUCCESS;
    if (bar >= 6 || !s->bar_memory[bar]) kr = kIOReturnBadArgument;
    else if (!s->authorized || s->retired) kr = kIOReturnNotPermitted;
    else if (s->mapped & (1u << bar)) kr = kIOReturnBusy;
    if (kr == KERN_SUCCESS) {
        *address = (mach_vm_address_t)(uintptr_t)s->bar_memory[bar];
        *size = sim_bar_size(s, bar);
        s->mapped |= 1u << bar;
        s->exported = true;
    }
    pthread_mutex_unlock(&s->lock);
    return kr;
}

static kern_return_t sim_unmap(struct sim_dext *s, uint32_t type)
{
    const unsigned bar = type - EXTGPU_MEMORY_BAR0;
    pthread_mutex_lock(&s->lock);
    const kern_return_t kr = bar < 6 && (s->mapped & (1u << bar)) ? KERN_SUCCESS : kIOReturnNotFound;
    if (kr == KERN_SUCCESS) s->mapped &= ~(1u << bar);
    pthread_mutex_unlock(&s->lock);
    return kr;
}

static opci_device_info sim_info(const struct sim_profile *p)
{
    return (opci_device_info){SIM_REGISTRY_ID, SIM_PCI_REGISTRY_ID, p->vendor, p->device};
}
