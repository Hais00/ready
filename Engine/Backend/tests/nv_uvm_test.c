/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * UVM for isolated clients, without a card. First the owner's typed requests one
 * by one, malformed and foreign ones too. Then the real libcuda, in processes of
 * their own, over the real protocol to the real Control.c. Only RM, UVM and the
 * GPU behind it are made up (nv_uvm_sim.h). */
#include "Admission.h"
#include "ready_host_format.h"
#include "lab_lkl.h"
#include "nv_uvm_sim.h"
#include "../SharedLKL/Control.c"
#undef fprintf

#define OK(x) do { if (!(x)) { printf("UVM_CHECK failed line=%d\n", __LINE__); exit(1); } } while (0)

typedef struct { RKControl worker; Session session; unsigned char *stage; } Direct;
static void direct(Direct *d)
{
    memset(d, 0, sizeof(*d));
    d->stage = calloc(1, RK_STAGE);
    d->worker = (RKControl){.size = sizeof(d->worker), .stage = d->stage, .reserve = true, .join = {.hello = {.client = token(), .generation = token()}}};
    d->session = (Session){.worker = &d->worker, .root = -1};
    d->session.scope_fd = (int)lkl_sys_openat(LKL_AT_FDCWD, "/sys/module/lkl_export/parameters/scope", LKL_O_WRONLY, 0);
    memcpy(d->session.scope, "1", 2);
    d->session.scope_bytes = 1;
}

/* One request as it arrives from a client. The answer is the status, and the
 * driver's own word in *word. */
static int ask(Direct *d, unsigned op, uint64_t id, uint64_t offset, uint64_t length, const void *record, size_t bytes, uint64_t *word)
{
    Request r = {.version = RK_VERSION, .size = sizeof(r), .op = op, .generation = d->worker.join.hello.generation,
                 .client = d->worker.join.hello.client, .resource = id, .offset = offset, .length = length};
    const bool input = op != RK_FS_OPEN && op != RK_FS_CLOSE && op != RK_FS_SEEK && op != RK_FS_READ && op != RK_NV_CARDS && op != RK_NV_NEW_SESSION &&
                       op != RK_NV_END_SESSION && op != RK_NV_FREE_CHILD && op != RK_NV_SPACE_TYPE;
    r.direction = input ? TO_OWNER : FROM_OWNER;
    memset(d->stage, 0x5a, 512); /* what the last request left */
    if (record) memcpy(d->stage, record, bytes);
    Reply reply = {0};
    const int rc = request(&d->session, &r, &reply);
    if (word) *word = reply.token;
    return rc;
}

static uint64_t opened_file(Direct *d, unsigned node)
{
    uint64_t id = 0;
    OK(!ask(d, RK_FS_OPEN, node, LKL_O_RDWR, 0, NULL, 0, &id) && id);
    return id;
}

/* A root with a device, a subdevice, a space that UVM owns, a channel, and memory. */
typedef struct { uint64_t control, gpu, uvm; uint32_t root, device, sub, space, group, share, channel, video, pages, registers, shared, binapi; } Graph;

static uint32_t child(Direct *d, uint64_t file, uint32_t root, uint32_t parent, uint32_t kind, const void *params, size_t bytes)
{
    RKCreate c = {.kind = kind, .bytes = (uint32_t)bytes};
    if (bytes) memcpy(&c.data, params, bytes);
    uint64_t word = 0;
    const int rc = ask(d, RK_NV_ALLOC_CHILD, file, (uint64_t)root << 32 | parent, sizeof(NVOS64_PARAMETERS), &c, sizeof(c), &word);
    return rc || word >> 32 ? 0 : (uint32_t)word;
}

static uint32_t memory(Direct *d, const Graph *g, uint64_t bytes, bool video)
{
    const RKReserve p = {.owner = 1, .type = NVOS32_TYPE_IMAGE, .flags = NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED, .size = bytes,
                         .attr = video ? 0 : DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS)};
    uint64_t word = 0;
    OK(!ask(d, RK_NV_HEAP_ALLOC, g->control, (uint64_t)g->root << 32 | g->device, 0, &p, sizeof(p), &word) && !(word >> 32) && word);
    return (uint32_t)word;
}

static RKUvm named(const Graph *g, uint32_t object, uint64_t base, uint64_t length)
{
    return (RKUvm){.base = base, .length = length, .file = g->control, .root = g->root, .object = object, .uuid = sim_uuid};
}

static int uvm(Direct *d, const Graph *g, unsigned op, RKUvm p, uint32_t *status)
{
    uint64_t word = 0;
    const int rc = ask(d, op, g->uvm, 0, 0, &p, sizeof(p), &word);
    if (status) *status = (uint32_t)word;
    return rc;
}

static void graph(Direct *d, Graph *g)
{
    *g = (Graph){0};
    g->control = opened_file(d, CONTROL);
    OK(ask(d, RK_FS_OPEN, UVM, LKL_O_RDWR, 0, NULL, 0, NULL) == -LKL_EACCES); /* the card is not identified yet */
    OK(!ask(d, RK_NV_CARDS, g->control, 0, sizeof(nv_ioctl_card_info_t), NULL, 0, NULL));
    uint64_t word = 0;
    OK(!ask(d, RK_NV_NEW_SESSION, g->control, NV01_ROOT, sizeof(NVOS64_PARAMETERS), NULL, 0, &word) && word && !(word >> 32));
    g->root = (uint32_t)word;
    const NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS which = {.gpuId = SIM_GPU_ID};
    OK(!ask(d, RK_NV_QUERY, g->control, g->root, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &which, sizeof(which), NULL));
    const NV0080_ALLOC_PARAMETERS device = {0};
    const NV2080_ALLOC_PARAMETERS sub = {0};
    OK((g->device = child(d, g->control, g->root, g->root, NV01_DEVICE_0, &device, sizeof(device))));
    OK((g->sub = child(d, g->control, g->root, g->device, NV20_SUBDEVICE_0, &sub, sizeof(sub))));
    const uint32_t limits[83] = {2, 0x0c, 0, 0x25};
    NV_VASPACE_ALLOCATION_PARAMETERS space = {.flags = NV_VASPACE_ALLOCATION_FLAGS_IS_EXTERNALLY_OWNED | NV_VASPACE_ALLOCATION_FLAGS_ENABLE_PAGE_FAULTING,
                                              .vaBase = 4096};
    /* A space that UVM owns does not exist for a client without a UVM file. The two limits do:
     * the Vulkan driver reads them as well, and never opens UVM. */
    OK(!child(d, g->control, g->root, g->device, FERMI_VASPACE_A, &space, sizeof(space)));
    OK(!ask(d, RK_NV_QUERY_CHILD, g->control, (uint64_t)g->root << 32 | g->sub, RK_UVM_LIMITS, limits, sizeof(limits), NULL));
    g->gpu = opened_file(d, GPU);
    OK(!ask(d, RK_NV_LINK_FD, g->gpu, g->control, 0, NULL, 0, NULL) || true);
    OK(ask(d, RK_FS_OPEN, UVM, LKL_O_WRONLY, 0, NULL, 0, NULL) == -LKL_EACCES);
    g->uvm = opened_file(d, UVM);
    OK(uvm(d, g, RK_UVM_PAGEABLE, (RKUvm){0}, NULL) == -LKL_EBADF);
    OK(uvm(d, g, RK_UVM_START, (RKUvm){.flags = 2}, NULL) == -LKL_EACCES); /* a space for several processes */
    uint32_t status = 1;
    OK(!uvm(d, g, RK_UVM_START, (RKUvm){0}, &status) && !status);
    OK(!uvm(d, g, RK_UVM_START, (RKUvm){0}, &status) && !status);
    OK(!uvm(d, g, RK_UVM_START, (RKUvm){.flags = 1}, &status) && status == NV_ERR_INVALID_ARGUMENT); /* UVM's answer */
    OK(!uvm(d, g, RK_UVM_GPU_ON, (RKUvm){.uuid = sim_uuid}, &status) && !status);
    OK((g->space = child(d, g->control, g->root, g->device, FERMI_VASPACE_A, &space, sizeof(space))));
    space.vaBase = 1ull << 49;
    OK(!child(d, g->control, g->root, g->device, FERMI_VASPACE_A, &space, sizeof(space)));
    space.vaBase = 0;
    space.flags = NV_VASPACE_ALLOCATION_FLAGS_SHARED_MANAGEMENT;
    OK(!child(d, g->control, g->root, g->device, FERMI_VASPACE_A, &space, sizeof(space)));
    OK(!ask(d, RK_NV_QUERY_CHILD, g->control, (uint64_t)g->root << 32 | g->sub, RK_UVM_LIMITS, limits, sizeof(limits), NULL));
    g->video = memory(d, g, 2 << 20, true);
    g->pages = memory(d, g, 2 << 20, false);
    /* A small buffer in video memory gets whole 64 KiB pages, so a CPU view of it is all its own. */
    OK(memory(d, g, 512, true) && sim.asked_size == 65536 && ((RKReserve *)d->stage)->size == 65536);
    OK(memory(d, g, 512, false) && sim.asked_size == 512); /* system memory: charge() counts its pages */
    const NV_CHANNEL_GROUP_ALLOCATION_PARAMETERS group = {.engineType = 1};
    OK((g->group = child(d, g->control, g->root, g->device, KEPLER_CHANNEL_GROUP_A, &group, sizeof(group))));
    const NV_CTXSHARE_ALLOCATION_PARAMETERS share = {.hVASpace = g->space, .flags = 1};
    OK((g->share = child(d, g->control, g->root, g->group, FERMI_CONTEXT_SHARE_A, &share, sizeof(share))));
    const NV_CHANNEL_ALLOC_PARAMS channel = {.hObjectError = g->pages, .hObjectBuffer = g->pages, .gpFifoEntries = 64, .hContextShare = g->share,
                                             .hUserdMemory = {g->pages}};
    OK((g->channel = child(d, g->control, g->root, g->group, TURING_CHANNEL_GPFIFO_A, &channel, sizeof(channel))));
    OK((g->registers = child(d, g->control, g->root, g->sub, TURING_USERMODE_A, NULL, 0)));
    /* Every generation's register page: the BAR0 one, never BAR1 or the privileged page. */
    const NV_HOPPER_USERMODE_A_PARAMS bar0 = {0}, bar1 = {.bBar1Mapping = NV_TRUE},
                                      priv = {.bBar1Mapping = NV_TRUE, .bPriv = NV_TRUE};
    OK(child(d, g->control, g->root, g->sub, AMPERE_USERMODE_A, NULL, 0));
    OK(child(d, g->control, g->root, g->sub, HOPPER_USERMODE_A, NULL, 0));
    OK(child(d, g->control, g->root, g->sub, BLACKWELL_USERMODE_A, &bar0, sizeof(bar0)));
    OK(!child(d, g->control, g->root, g->sub, BLACKWELL_USERMODE_A, &bar1, sizeof(bar1)));
    OK(!child(d, g->control, g->root, g->sub, HOPPER_USERMODE_A, &priv, sizeof(priv)));
    /* A channel of each later generation, with the same record and the same rules. */
    static const uint32_t channels[] = {AMPERE_CHANNEL_GPFIFO_A, HOPPER_CHANNEL_GPFIFO_A, BLACKWELL_CHANNEL_GPFIFO_A, BLACKWELL_CHANNEL_GPFIFO_B};
    for (unsigned i = 0; i < sizeof(channels) / sizeof(*channels); ++i) {
        uint32_t made = child(d, g->control, g->root, g->group, channels[i], &channel, sizeof(channel));
        OK(made);
        static const uint32_t engines[] = {AMPERE_COMPUTE_B, ADA_COMPUTE_A, BLACKWELL_COMPUTE_B, AMPERE_B, ADA_A, BLACKWELL_B};
        OK(child(d, g->control, g->root, made, engines[i], NULL, 0));
        OK(child(d, g->control, g->root, made, i & 1 ? BLACKWELL_DMA_COPY_B : AMPERE_DMA_COPY_B, NULL, 0));
        OK(!child(d, g->control, g->root, made, 0xc637 /* AMPERE_SMC_PARTITION_REF */, NULL, 0)); /* not a shape */
        NV_CHANNEL_ALLOC_PARAMS kernel = channel;
        kernel.internalFlags = 1; /* only RM itself sets it */
        OK(!child(d, g->control, g->root, g->group, channels[i], &kernel, sizeof(kernel)));
        OK(!ask(d, RK_NV_FREE_CHILD, g->control, (uint64_t)g->root << 32 | made, 0, NULL, 0, NULL));
    }
    /* The video engines of every generation, in the client's own channel only, with or
     * without a record, never held for one client alone. */
    static const uint32_t video[] = {NVC4B0_VIDEO_DECODER, NVC4B7_VIDEO_ENCODER, NVB4B7_VIDEO_ENCODER, NVC7B0_VIDEO_DECODER,
                                     NVC7B7_VIDEO_ENCODER, NVC9B0_VIDEO_DECODER, NVC9B7_VIDEO_ENCODER, NVCFB0_VIDEO_DECODER,
                                     NVCFB7_VIDEO_ENCODER, NVC9D1_VIDEO_NVJPG, NVCFD1_VIDEO_NVJPG, NVC7FA_VIDEO_OFA,
                                     NVC9FA_VIDEO_OFA, NVCFFA_VIDEO_OFA}; /* and JPEG and optical flow */
    const NV_NVDEC_ALLOCATION_PARAMETERS engine = {.size = sizeof(engine), .engineInstance = 0},
                                        held = {.size = sizeof(held), .prohibitMultipleInstances = 1};
    for (unsigned i = 0; i < sizeof(video) / sizeof(*video); ++i) {
        const uint32_t made = child(d, g->control, g->root, g->channel, video[i], i & 1 ? &engine : NULL, i & 1 ? sizeof(engine) : 0);
        OK(made);
        OK(!child(d, g->control, g->root, g->channel, video[i], &held, sizeof(held)));
        OK(!child(d, g->control, g->root, g->device, video[i], NULL, 0));
        OK(!child(d, g->control, g->root, g->group, video[i], &engine, sizeof(engine)));
        OK(!child(d, g->control, g->root, g->channel, video[i], &engine, sizeof(engine) - 4)); /* not its record */
        OK(!ask(d, RK_NV_FREE_CHILD, g->control, (uint64_t)g->root << 32 | made, 0, NULL, 0, NULL));
    }
    OK(!child(d, g->control, g->root, g->channel, 0xb8d1 /* NVB8D1_VIDEO_NVJPG, a Hopper card */, NULL, 0)); /* not a shape */
    OK(!child(d, g->control, g->root, g->channel, 0xc6fa /* NVC6FA_VIDEO_OFA, no card of these lists */, NULL, 0));
    /* What an encoder tells RM about a session: under the subdevice, with its record, and in
     * version 1 with memory of this client that RM reads. Never without a record or with another's. */
    NVA0BC_ALLOC_PARAMETERS session = {.codecType = NVA0BC_NVENC_SESSION_CODEC_TYPE_HEVC, .hResolution = 1920, .vResolution = 1080,
                                       .version = NVA0BC_ALLOC_PARAMS_VER_1, .hMem = g->pages};
    uint32_t made = child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session));
    OK(made && !ask(d, RK_NV_FREE_CHILD, g->control, (uint64_t)g->root << 32 | made, 0, NULL, 0, NULL));
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, NULL, 0));
    OK(!child(d, g->control, g->root, g->device, NVENC_SW_SESSION, &session, sizeof(session)));
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session) - 4));
    session.hMem = g->registers; /* not memory */
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session)));
    session.hMem = 0x7654321; /* nobody's */
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session)));
    session.hMem = 0;
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session)));
    session.version = 2;
    session.hMem = g->pages;
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session)));
    session.version = NVA0BC_ALLOC_PARAMS_VER_0; /* no memory read: none may be named */
    OK(!child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session)));
    session.hMem = 0;
    made = child(d, g->control, g->root, g->sub, NVENC_SW_SESSION, &session, sizeof(session));
    OK(made && !ask(d, RK_NV_FREE_CHILD, g->control, (uint64_t)g->root << 32 | made, 0, NULL, 0, NULL));
    const NV00DE_ALLOC_PARAMETERS shared = {0};
    OK((g->shared = child(d, g->control, g->root, g->sub, RM_USER_SHARED_DATA, &shared, sizeof(shared))));
    OK((g->binapi = child(d, g->control, g->root, g->sub, NV2081_BINAPI, NULL, 0)));
}

static unsigned ranges(void)
{
    unsigned n = 0;
    for (SimUvm *u = sim.spaces; u; u = u->next) for (SimRange *r = u->ranges; r; r = r->next) ++n;
    return n;
}

/* Every word that a request does not use has to be zero. */
static void strays(Direct *d, const Graph *g, unsigned op, RKUvm good, const char *used)
{
    static const char *const fields[] = {"base", "base", "length", "length", "offset", "offset", "file", "file", "nonce", "nonce", "root", "object",
        "flags", "mapping", "caching", "format", "element", "compression", "uuid", "uuid", "uuid", "uuid", "answer", "zero"};
    _Static_assert(sizeof(RKUvm) == sizeof(fields) / sizeof(*fields) * 4, "one name for each word");
    OK(rk_uvm_plain(op, &good));
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        if (strstr(used, fields[i])) continue;
        uint32_t words[sizeof(RKUvm) / 4];
        memcpy(words, &good, sizeof(words));
        words[i] ^= 0x10000;
        RKUvm bad;
        memcpy(&bad, words, sizeof(bad));
        OK(!rk_uvm_plain(op, &bad) && uvm(d, g, op, bad, NULL) == -LKL_EACCES);
    }
}

static void requests(void)
{
    static Direct a, b;
    static Graph x, y;
    direct(&a);
    direct(&b);
    graph(&a, &x);
    graph(&b, &y);
    uint32_t status = 0;
    const uint64_t base = 0x300200000, size = 2 << 20;

    /* Only typed requests reach a UVM file, and UVM requests reach nothing else. */
    OK(ask(&a, RK_FS_READ, x.uvm, 0, 8, NULL, 0, NULL) == -LKL_EINVAL && ask(&a, RK_FS_WRITE, x.uvm, 0, 8, NULL, 0, NULL) == -LKL_EINVAL);
    OK(ask(&a, RK_FS_SEEK, x.uvm, 0, 0, NULL, 0, NULL) == -LKL_EINVAL);
    OK(ask(&a, RK_NV_QUERY, x.uvm, x.root, NV0000_CTRL_CMD_GPU_GET_PROBED_IDS, NULL, 0, NULL) == -LKL_EACCES);
    const RKUvm zero = {0};
    OK(ask(&a, RK_UVM_PAGEABLE, x.control, 0, 0, &zero, sizeof(zero), NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_PAGEABLE, x.uvm, 1, 0, &zero, sizeof(zero), NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_PAGEABLE, x.uvm, 0, 1, &zero, sizeof(zero), NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_BUILD, x.uvm, x.root, 0, NULL, 0, NULL) == -LKL_EACCES);
    for (unsigned op = RK_UVM_BLOCK_SIZE + 1; op <= RK_UVM_LAST; ++op) {
        OK(ask(&a, op, x.uvm, 0, 0, &zero, sizeof(zero), NULL) == -LKL_EACCES);
        OK(ask(&a, op, x.control, 0, 0, &zero, sizeof(zero), NULL) == -LKL_EOPNOTSUPP);
    }
    OK(!uvm(&a, &x, RK_UVM_PAGEABLE, zero, &status) && !status);
    RKUvm got;
    memcpy(&got, a.stage, sizeof(got));
    OK(!got.answer);

    /* The second file that libcuda opens. */
    Graph second = x;
    second.uvm = opened_file(&a, UVM);
    OK(!uvm(&a, &second, RK_UVM_MM, (RKUvm){.file = x.uvm}, &status) && status == NV_WARN_NOTHING_TO_DO);
    OK(uvm(&a, &second, RK_UVM_MM, (RKUvm){.file = second.uvm}, NULL) == -LKL_EACCES);
    OK(uvm(&a, &second, RK_UVM_MM, (RKUvm){.file = x.control}, NULL) == -LKL_EACCES);
    OK(uvm(&a, &second, RK_UVM_MM, (RKUvm){.file = y.uvm}, NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_MM, (RKUvm){.file = x.uvm}, NULL) == -LKL_EACCES);

    /* Fields, addresses and enumerations. */
    strays(&a, &x, RK_UVM_START, zero, "flags");
    strays(&a, &x, RK_UVM_PAGEABLE, zero, "");
    strays(&a, &x, RK_UVM_GPU_ON, (RKUvm){.uuid = sim_uuid}, "uuid");
    strays(&a, &x, RK_UVM_GPU_OFF, (RKUvm){.uuid = sim_uuid}, "uuid");
    strays(&a, &x, RK_UVM_SPACE_OFF, (RKUvm){.uuid = sim_uuid}, "uuid");
    strays(&a, &x, RK_UVM_SPACE_ON, named(&x, x.space, 0, 0), "uuid file root object");
    strays(&a, &x, RK_UVM_CHANNEL_ON, named(&x, x.channel, 0, 0), "uuid file root object");
    strays(&a, &x, RK_UVM_CHANNEL_OFF, (RKUvm){.root = x.root, .object = x.channel}, "root object");
    strays(&a, &x, RK_UVM_RANGE, (RKUvm){.base = base, .length = size}, "base length");
    strays(&a, &x, RK_UVM_CHECK, (RKUvm){.base = base, .length = size}, "base length");
    strays(&a, &x, RK_UVM_FREE_RANGE, (RKUvm){.base = base}, "base");
    strays(&a, &x, RK_UVM_UNMAP, (RKUvm){.base = base, .length = size, .uuid = sim_uuid}, "base length uuid");
    strays(&a, &x, RK_UVM_PARALLEL, (RKUvm){.base = base, .length = size, .uuid = sim_uuid}, "base length uuid");
    strays(&a, &x, RK_UVM_MAP, named(&x, x.video, base, size), "base length uuid file root object offset");
    strays(&a, &x, RK_UVM_POOL, (RKUvm){.base = base, .length = size, .uuid = sim_uuid, .nonce = 7}, "base length uuid nonce");
    static const uint64_t bad[][2] = {{0, 4096}, {4096, 0}, {4097, 4096}, {4096, 4095}, {1ull << 49, 4096}, {(1ull << 49) - 4096, 8192},
                                      {4096, 1ull << 49}, {UINT64_MAX - 4095, 8192}, {4096, UINT64_MAX - 4095}};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        OK(uvm(&a, &x, RK_UVM_RANGE, (RKUvm){.base = bad[i][0], .length = bad[i][1]}, NULL) == -LKL_EACCES);
        OK(uvm(&a, &x, RK_UVM_MAP, named(&x, x.video, bad[i][0], bad[i][1]), NULL) == -LKL_EACCES);
    }
    OK(uvm(&a, &x, RK_UVM_PARALLEL, (RKUvm){.base = base, .length = 12288, .uuid = sim_uuid}, NULL) == -LKL_EACCES);
    RKUvm map = named(&x, x.video, base, size);
    map.mapping = UvmGpuMappingTypeCount;
    OK(uvm(&a, &x, RK_UVM_MAP, map, NULL) == -LKL_EACCES);
    map.mapping = 0;
    map.caching = UvmGpuCachingTypeCount;
    OK(uvm(&a, &x, RK_UVM_MAP, map, NULL) == -LKL_EACCES);
    map.caching = 0;
    map.offset = 1;
    OK(uvm(&a, &x, RK_UVM_MAP, map, NULL) == -LKL_EACCES);
    OK(!uvm(&a, &x, RK_UVM_GPU_ON, (RKUvm){.uuid = {{1}}}, &status) && status); /* UVM knows one card */

    /* A pool needs the registered space. */
    RKUvm pool = {.base = base + 0x10000000, .length = size, .uuid = sim_uuid, .nonce = 7};
    OK(uvm(&a, &x, RK_UVM_POOL, pool, NULL) == -LKL_EACCES);
    OK(!uvm(&a, &x, RK_UVM_SPACE_ON, named(&x, x.space, 0, 0), &status) && !status);
    OK(!uvm(&a, &x, RK_UVM_CHANNEL_ON, named(&x, x.channel, 0, 0), &status) && !status);
    OK(!uvm(&b, &y, RK_UVM_SPACE_ON, named(&y, y.space, 0, 0), &status) && !status);
    OK(!uvm(&a, &x, RK_UVM_RANGE, (RKUvm){.base = base, .length = size}, &status) && !status);
    OK(!uvm(&a, &x, RK_UVM_RANGE, (RKUvm){.base = base, .length = 4096}, &status) && status == NV_ERR_UVM_ADDRESS_IN_USE);
    OK(!uvm(&b, &y, RK_UVM_RANGE, (RKUvm){.base = base, .length = size}, &status) && !status); /* another space, the same address */

    /* What is not memory, not a space, not a channel. */
    OK(uvm(&a, &x, RK_UVM_MAP, named(&x, x.registers, base, 65536), NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_MAP, named(&x, x.shared, base, 65536), NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_MAP, named(&x, x.device, base, 65536), NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_MAP, named(&x, x.channel, base, 65536), NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_SPACE_ON, named(&x, x.video, 0, 0), NULL) == -LKL_EACCES);
    OK(uvm(&a, &x, RK_UVM_CHANNEL_ON, named(&x, x.group, 0, 0), NULL) == -LKL_EACCES);

    /* Names of another client: files, aliases, and RM's own handles. */
    RmClient *inner = own_root(&b.session, y.root);
    RmChild *secret = object_for(inner, y.video);
    const RKUvm stolen[] = {
        {.file = y.control, .root = y.root, .object = y.video}, {.file = x.control, .root = y.root, .object = y.video},
        {.file = x.control, .root = x.root, .object = y.video}, {.file = x.control, .root = inner->handle, .object = secret->handle},
        {.file = x.control, .root = x.root, .object = secret->handle}, {.file = x.gpu, .root = x.root, .object = x.video},
        {.file = x.uvm, .root = x.root, .object = x.video},
    };
    for (unsigned i = 0; i < sizeof(stolen) / sizeof(*stolen); ++i) {
        for (unsigned op = RK_UVM_START; op <= RK_UVM_LAST; ++op) {
            if (op != RK_UVM_SPACE_ON && op != RK_UVM_CHANNEL_ON && op != RK_UVM_MAP) continue;
            RKUvm p = stolen[i];
            p.uuid = sim_uuid;
            if (op == RK_UVM_MAP) { p.base = base; p.length = 65536; }
            OK(uvm(&a, &x, op, p, NULL) == -LKL_EACCES);
        }
    }
    OK(uvm(&a, &x, RK_UVM_CHANNEL_OFF, (RKUvm){.root = y.root, .object = y.channel}, NULL) == -LKL_EACCES);
    Graph foreign = x;
    foreign.uvm = y.uvm;
    OK(uvm(&a, &foreign, RK_UVM_PAGEABLE, zero, NULL) == -LKL_EBADF);
    OK(!sim.foreign && !sim.leaked_names);

    /* The driver refuses what lies outside a range or the memory. */
    OK(!uvm(&a, &x, RK_UVM_MAP, named(&x, x.video, base, size), &status) && !status);
    OK(!uvm(&a, &x, RK_UVM_MAP, named(&x, x.video, base + size, 65536), &status) && status == NV_ERR_INVALID_ADDRESS);
    map = named(&x, x.video, base, size);
    map.offset = 65536;
    OK(!uvm(&a, &x, RK_UVM_MAP, map, &status) && status == NV_ERR_INVALID_ARGUMENT);
    OK(!uvm(&a, &x, RK_UVM_UNMAP, (RKUvm){.base = base, .length = size, .uuid = sim_uuid}, &status) && !status);

    /* A pool that cannot be shown to the client leaves nothing behind. Here
     * there is no port to lend it through. Then UVM itself says no. */
    const unsigned before = ranges();
    const uint64_t objects = a.worker.objects - a.worker.freed;
    OK(uvm(&a, &x, RK_UVM_POOL, pool, NULL) == -LKL_EACCES);
    OK(ranges() == before && a.worker.objects - a.worker.freed == objects);
    sim.fail_uvm = UVM_MAP_EXTERNAL_ALLOCATION;
    OK(!uvm(&a, &x, RK_UVM_POOL, pool, &status) && status == NV_ERR_NO_MEMORY);
    OK(ranges() == before && a.worker.objects - a.worker.freed == objects);
    sim.fail_uvm = UVM_CREATE_EXTERNAL_RANGE;
    OK(!uvm(&a, &x, RK_UVM_POOL, pool, &status) && status == NV_ERR_NO_MEMORY);
    OK(ranges() == before && a.worker.objects - a.worker.freed == objects);
    pool.caching = UvmGpuCachingTypeForceCached;
    OK(uvm(&a, &x, RK_UVM_POOL, pool, NULL) == -LKL_EACCES);
    pool.caching = 0;
    pool.length = RK_UVM_POOL_LIMIT + 65536;
    OK(uvm(&a, &x, RK_UVM_POOL, pool, NULL) == -LKL_EACCES);
    OK(!sim.scoped_by_uvm); /* UVM never allocates while the reserve is open */

    /* RM requests that only CUDA makes. */
    const uint64_t on_sub = (uint64_t)x.root << 32 | x.sub, on_group = (uint64_t)x.root << 32 | x.group, on_device = (uint64_t)x.root << 32 | x.device;
#define CONTROL_IS(target, cmd, record, answer) OK(ask(&a, RK_NV_QUERY_CHILD, x.control, target, cmd, &(record), sizeof(record), NULL) == (answer))
    const uint32_t nothing[64] = {0};
    NV2080_CTRL_BUS_GET_PCI_BAR_INFO_PARAMS bars = {.pciBarCount = 7, .pciBarInfo[0].barOffset = 1};
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO, bars, 0);
    memcpy(&bars, a.stage, sizeof(bars));
    OK(bars.pciBarCount == 3 && bars.pciBarInfo[1].barSizeBytes == 256 << 20);
    for (unsigned i = 0; i < NV2080_CTRL_BUS_MAX_PCI_BARS; ++i) OK(!bars.pciBarInfo[i].barOffset);
    CONTROL_IS(on_device, NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO, bars, -LKL_EACCES);
    sim.many_bars = true;
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_BUS_GET_PCI_BAR_INFO, bars, -LKL_EOVERFLOW);
    sim.many_bars = false;
    OK(!memcmp(a.stage, &bars, sizeof(bars))); /* the refused answer stays with the owner */
    uint32_t limits[83] = {1, 0x0d};
    CONTROL_IS(on_sub, RK_UVM_LIMITS, limits, -LKL_EACCES);
    limits[1] = 0x0c;
    CONTROL_IS(on_sub, RK_UVM_LIMITS, limits, 0);
    limits[82] = 1;
    CONTROL_IS(on_sub, RK_UVM_LIMITS, limits, -LKL_EACCES);
    limits[82] = 0;
    limits[0] = 42;
    CONTROL_IS(on_sub, RK_UVM_LIMITS, limits, -LKL_EACCES);
    /* The encoder sessions: the question and a session of kind 0 to 2 go to RM, on the client's own
     * subdevice only, with their exact records. RM's own status comes back (here: not supported). */
    const unsigned asked = sim.encoder_asked;
    uint8_t any = 7;
    uint32_t session = 0, far = 3;
    CONTROL_IS(on_sub, RK_ENCODER_OPEN, any, 0);
    CONTROL_IS(on_sub, RK_ENCODER_TAKE, session, 0);
    CONTROL_IS(on_sub, RK_ENCODER_LEAVE, session, 0);
    session = 2;
    CONTROL_IS(on_sub, RK_ENCODER_TAKE, session, 0);
    OK(sim.encoder_asked == asked + 4);
    CONTROL_IS(on_sub, RK_ENCODER_TAKE, far, -LKL_EACCES);
    CONTROL_IS(on_sub, RK_ENCODER_LEAVE, far, -LKL_EACCES);
    CONTROL_IS(on_device, RK_ENCODER_OPEN, any, -LKL_EACCES);
    CONTROL_IS(on_device, RK_ENCODER_TAKE, session, -LKL_EACCES);
    CONTROL_IS(on_group, RK_ENCODER_LEAVE, session, -LKL_EACCES);
    OK(sim.encoder_asked == asked + 4); /* none of the refused ones reached RM */
    /* Reads the firmware serves, which RM hands over as they are: on the client's own subdevice only,
     * with the record of the firmware's table. What the driver does not set never leaves the owner
     * (the made-up firmware counts every stray byte as foreign). */
    const uint64_t on_binapi = (uint64_t)x.root << 32 | x.binapi;
    unsigned sent = sim.firmware_asked;
    uint32_t pair[2] = {7, 7};
    const uint32_t kinds = sim.clock_kinds; /* SIM_CLOCK_KINDS, for the clients that follow */
    sim.clock_kinds = 0;
    CONTROL_IS(on_sub, RK_FW_CLOCK_DOMAINS, pair, 0);
    CONTROL_IS(on_sub, RK_FW_CLOCK_KINDS, pair, 0);
    OK(!((uint32_t *)a.stage)[0] && !((uint32_t *)a.stage)[1]);
    sim.clock_kinds = 5;
    CONTROL_IS(on_sub, RK_FW_CLOCK_KINDS, pair, 0);
    OK(((uint32_t *)a.stage)[1] == 5); /* the firmware's own answer comes back */
    sim.clock_kinds = kinds;
    CONTROL_IS(on_sub, RK_FW_GPU_FLAG, any, 0);
    static uint32_t clocks_of[RK_FW_CLOCK_BYTES / 4], perf[RK_FW_PERF_BYTES / 4];
    clocks_of[1] = 1;     /* one entry */
    clocks_of[2] = 1;     /* the clock asked about */
    clocks_of[2 + 4] = 9; /* beyond the entries in use */
    CONTROL_IS(on_sub, RK_FW_CLOCK_STATE, clocks_of, 0);
    CONTROL_IS(on_sub, RK_FW_CLOCK_FIXED, clocks_of, 0);
    OK(((uint32_t *)a.stage)[2] == 1 && !((uint32_t *)a.stage)[2 + 4]);
    clocks_of[1] = RK_FW_CLOCK_ENTRIES + 1;
    CONTROL_IS(on_sub, RK_FW_CLOCK_STATE, clocks_of, -LKL_EINVAL);
    perf[0] = 1;
    perf[2] = 1;                                 /* one entry in each of the first two lists */
    perf[RK_FW_PERF_FIRST / 4] = 3;
    perf[RK_FW_PERF_FIRST / 4 + 4] = 9;          /* beyond it */
    perf[RK_FW_PERF_SECOND / 4] = 4;
    perf[RK_FW_PERF_COUNT / 4] = 1;
    perf[RK_FW_PERF_THIRD / 4] = 5;
    perf[RK_FW_PERF_THIRD / 4 + 9] = 9;          /* beyond the one 36-byte entry */
    CONTROL_IS(on_sub, RK_FW_PERF_STATE, perf, 0);
    OK(((uint32_t *)a.stage)[RK_FW_PERF_FIRST / 4] == 3 && ((uint32_t *)a.stage)[RK_FW_PERF_SECOND / 4] == 4 &&
       ((uint32_t *)a.stage)[RK_FW_PERF_THIRD / 4] == 5 && !((uint32_t *)a.stage)[RK_FW_PERF_THIRD / 4 + 9]);
    perf[2] = RK_FW_PERF_ENTRIES + 1;
    CONTROL_IS(on_sub, RK_FW_PERF_STATE, perf, -LKL_EINVAL);
    perf[2] = 1;
    perf[RK_FW_PERF_COUNT / 4] = RK_FW_PERF_ENTRIES + 1;
    CONTROL_IS(on_sub, RK_FW_PERF_STATE, perf, -LKL_EINVAL);
    OK(sim.firmware_asked == sent + 7);
    CONTROL_IS(on_device, RK_FW_CLOCK_DOMAINS, pair, -LKL_EACCES);
    CONTROL_IS(on_group, RK_FW_CLOCK_KINDS, pair, -LKL_EACCES);
    CONTROL_IS(on_binapi, RK_FW_PERF_STATE, perf, -LKL_EACCES);
    CONTROL_IS(on_device, RK_FW_GPU_FLAG, any, -LKL_EACCES);
    /* The one order of that kind: a zero and 1 or 2. */
    uint32_t hint[2] = {0, 1};
    CONTROL_IS(on_sub, RK_FW_PERF_HINT, hint, 0);
    hint[1] = 2;
    CONTROL_IS(on_sub, RK_FW_PERF_HINT, hint, 0);
    OK(sim.hints == 2);
    CONTROL_IS(on_device, RK_FW_PERF_HINT, hint, -LKL_EACCES);
    hint[1] = 3;
    CONTROL_IS(on_sub, RK_FW_PERF_HINT, hint, -LKL_EACCES);
    hint[0] = hint[1] = 1;
    CONTROL_IS(on_sub, RK_FW_PERF_HINT, hint, -LKL_EACCES);
    OK(sim.hints == 2);
    /* The client's own NV2081_BINAPI object: the three controls the drivers send it, nothing else,
     * and none of them on another object. Of the two long ones only the one number goes in. */
    sent = sim.firmware_asked;
    static unsigned char longer[RK_FW_BINAPI_LONG_BYTES], shorter[RK_FW_BINAPI_SHORT_BYTES];
    uint16_t flag = 0x0707;
    const uint64_t key = 0x1122334455667788;
    memset(longer, 0x33, sizeof(longer));
    memset(shorter, 0x33, sizeof(shorter));
    memcpy(longer + RK_FW_BINAPI_LONG_KEY, &key, sizeof(key));
    memcpy(shorter + RK_FW_BINAPI_SHORT_KEY, &key, sizeof(key));
    CONTROL_IS(on_binapi, RK_FW_BINAPI_FLAG, flag, 0);
    CONTROL_IS(on_binapi, RK_FW_BINAPI_LONG, longer, 0);
    OK(!memcmp(a.stage + RK_FW_BINAPI_LONG_KEY, &key, sizeof(key)) && !a.stage[0] && !a.stage[RK_FW_BINAPI_LONG_KEY + 8]);
    CONTROL_IS(on_binapi, RK_FW_BINAPI_SHORT, shorter, 0);
    OK(!memcmp(a.stage + RK_FW_BINAPI_SHORT_KEY, &key, sizeof(key)) && !a.stage[0] && !a.stage[RK_FW_BINAPI_SHORT_KEY + 8]);
    OK(sim.firmware_asked == sent + 3);
    CONTROL_IS(on_sub, RK_FW_BINAPI_FLAG, flag, -LKL_EACCES);
    CONTROL_IS(on_device, RK_FW_BINAPI_LONG, longer, -LKL_EACCES);
    CONTROL_IS(on_binapi, 0x20810110u, nothing, -LKL_EACCES);      /* another of the firmware's, never sent by these drivers */
    CONTROL_IS(on_binapi, NV2080_CTRL_CMD_GPU_GET_ID, nothing, -LKL_EACCES); /* RM would send even this one to the firmware */
    CONTROL_IS(on_binapi, 0x20807f01u, nothing, -LKL_EACCES);
    OK(sim.firmware_asked == sent + 3);
    /* A command that is in no table of RM and is not the firmware's: RM's lookup fails, and the owner
     * says so for the client's own root, device and subdevice without asking RM. Elsewhere, and for
     * a firmware command it does not forward, it refuses and answers nothing. */
    unsigned controls = sim.controls;
    uint64_t said = 0;
    OK(rk_rm_unknown(0x20807f01u) && rk_rm_unknown(0x7f01u) && !rk_rm_unknown(0x20809062u) && rk_rm_firmware(0x20809062u));
    OK(!ask(&a, RK_NV_QUERY_CHILD, x.control, on_sub, 0x20807f01u, NULL, 0, &said) && said == NV_ERR_NOT_SUPPORTED);
    OK(!ask(&a, RK_NV_QUERY_CHILD, x.control, on_device, 0x00807f01u, NULL, 0, &said) && said == NV_ERR_NOT_SUPPORTED);
    OK(!ask(&a, RK_NV_QUERY, x.control, x.root, 0x7f01u, NULL, 0, &said) && said == NV_ERR_NOT_SUPPORTED);
    OK(ask(&a, RK_NV_QUERY_CHILD, x.control, on_group, 0x20807f01u, NULL, 0, NULL) == -LKL_EACCES);
    OK(ask(&a, RK_NV_QUERY_CHILD, x.control, on_sub, 0x20809062u, NULL, 0, NULL) == -LKL_EACCES);
    OK(ask(&a, RK_NV_QUERY_CHILD, x.control, (uint64_t)x.root << 32 | 0x7654321, 0x20807f01u, NULL, 0, NULL) == -LKL_EBADF);
    OK(ask(&a, RK_NV_QUERY, x.control, y.root, 0x7f01u, NULL, 0, NULL) == -LKL_EBADF);
    OK(ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_CHIPSET_INFO, NULL, 0, NULL) == -LKL_EOPNOTSUPP); /* RM has it */
    OK(sim.controls == controls);
    /* Root controls of libcuda. What two groups of cards can do together: only groups of the
     * client's one card. The memory limits of a cgroup: only the caller's own, never a descriptor. */
    static NV0000_CTRL_SYSTEM_GET_P2P_CAPS_MATRIX_PARAMS cards = {.grpACount = 1, .gpuIdGrpA = {SIM_GPU_ID}};
    OK(!ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX, &cards, sizeof(cards), &said) && !said);
    cards.grpBCount = 2;
    cards.gpuIdGrpB[0] = cards.gpuIdGrpB[1] = SIM_GPU_ID;
    OK(!ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX, &cards, sizeof(cards), &said) && !said);
    cards.gpuIdGrpB[1] = SIM_GPU_ID + 1;
    OK(ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX, &cards, sizeof(cards), NULL) == -LKL_EACCES);
    cards.grpBCount = NV0000_CTRL_SYSTEM_MAX_P2P_GROUP_GPUS + 1;
    OK(ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX, &cards, sizeof(cards), NULL) == -LKL_EACCES);
    cards.grpBCount = cards.grpACount = 0;
    OK(ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_CMD_SYSTEM_GET_P2P_CAPS_MATRIX, &cards, sizeof(cards), NULL) == -LKL_EACCES);
    static NV0000_CTRL_OS_UNIX_MEMACCT_GET_LIMITS_PARAMS budget = {.cgroupFd = NV0000_CTRL_CMD_OS_UNIX_MEMACCT_CURRENT_PROCESS, .count = 9};
    OK(!ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS, &budget, sizeof(budget), &said) &&
       said == NV_ERR_NOT_SUPPORTED); /* RM's answer where no limit is set */
    budget.cgroupFd = 5;
    OK(ask(&a, RK_NV_QUERY, x.control, x.root, NV0000_CTRL_OS_UNIX_CMD_MEMACCT_GET_LIMITS, &budget, sizeof(budget), NULL) == -LKL_EACCES);
    /* The NVLink ports of the card: only whether to read them anew goes in. */
    static NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS ports = {.enabledLinkMask = 7, .bSublinkStateInst = NV_TRUE, .enabledNvlpwMask = 7};
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS, ports, 0);
    OK(!((NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS_PARAMS *)a.stage)->enabledLinkMask);
    CONTROL_IS(on_device, NV2080_CTRL_CMD_NVLINK_GET_NVLINK_STATUS, ports, -LKL_EACCES);
    /* A name the root does not have: RM answers NV_OK to its release, and so does the owner, by itself.
     * A parent RM never reads is no reason to refuse either. */
    OK(!ask(&a, RK_NV_FREE_CHILD, x.control, (uint64_t)x.root << 32 | 0x7654321, 0, NULL, 0, &said) && !said);
    OK(!ask(&a, RK_NV_FREE_CHILD, x.control, (uint64_t)x.root << 32 | y.video, x.device, NULL, 0, &said) && !said);
    OK(ask(&a, RK_NV_FREE_CHILD, x.control, (uint64_t)y.root << 32 | y.video, 0, NULL, 0, NULL) == -LKL_EBADF); /* not its root */
    const uint32_t spare = memory(&a, &x, 65536, false);
    OK(!ask(&a, RK_NV_FREE_CHILD, x.control, (uint64_t)x.root << 32 | spare, 0x7654321, NULL, 0, &said) && !said);
    OK(object_for(own_root(&b.session, y.root), y.video) && !object_for(own_root(&a.session, x.root), spare));
    /* The numbers of an encoder session: the old record only without its address, the new one with
     * at most 60 time stamps, both on the session alone. */
    const NVA0BC_ALLOC_PARAMETERS stats = {.hResolution = 640, .vResolution = 480, .version = NVA0BC_ALLOC_PARAMS_VER_1, .hMem = x.pages};
    const uint32_t session_name = child(&a, x.control, x.root, x.sub, NVENC_SW_SESSION, &stats, sizeof(stats));
    OK(session_name);
    const uint64_t on_session = (uint64_t)x.root << 32 | session_name;
    NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_PARAMS update = {.hResolution = 1280, .vResolution = 720};
    CONTROL_IS(on_session, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO, update, 0);
    CONTROL_IS(on_sub, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO, update, -LKL_EACCES);
    update.timestampBuffer = (NvP64)(uintptr_t)&update;
    CONTROL_IS(on_session, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO, update, -LKL_EACCES);
    update.timestampBuffer = (NvP64)0;
    update.timestampBufferSize = 1;
    CONTROL_IS(on_session, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO, update, -LKL_EACCES);
    static NVA0BC_CTRL_NVENC_SW_SESSION_UPDATE_INFO_V2_PARAMS update2 = {.hResolution = 1280, .vResolution = 720,
                                                                         .timestampBufferSize = NVA0BC_CTRL_CMD_NVENC_MAX_BUFFER_ENTRIES};
    CONTROL_IS(on_session, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2, update2, 0);
    update2.timestampBufferSize = NVA0BC_CTRL_CMD_NVENC_MAX_BUFFER_ENTRIES + 1;
    CONTROL_IS(on_session, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2, update2, -LKL_EACCES);
    CONTROL_IS(on_device, NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO_V2, update2, -LKL_EACCES);
    OK(!ask(&a, RK_NV_FREE_CHILD, x.control, on_session, 0, NULL, 0, NULL));
    NVA06C_CTRL_TIMESLICE_PARAMS slice = {.timesliceUs = 2048};
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_SET_TIMESLICE, slice, 0);
    CONTROL_IS(on_sub, NVA06C_CTRL_CMD_SET_TIMESLICE, slice, -LKL_EACCES);
    slice.timesliceUs = 10001;
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_SET_TIMESLICE, slice, -LKL_EACCES);
    NVA06C_CTRL_GPFIFO_SCHEDULE_PARAMS run = {.bEnable = 1};
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, run, 0);
    run.bSkipSubmit = 1;
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, run, -LKL_EACCES);
    NVA06C_CTRL_PREEMPT_PARAMS preempt = {.bWait = 1};
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_PREEMPT, preempt, 0);
    preempt.bManualTimeout = 1;
    CONTROL_IS(on_group, NVA06C_CTRL_CMD_PREEMPT, preempt, -LKL_EACCES);
    NV2080_CTRL_FB_GET_INFO_V2_PARAMS fb = {.fbInfoListSize = 1, .fbInfoList = {{.index = NV2080_CTRL_FB_INFO_INDEX_HEAP_BASE_KB}}};
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_FB_GET_INFO_V2, fb, -LKL_EACCES);
    fb.fbInfoList[0].index = NV2080_CTRL_FB_INFO_INDEX_TOTAL_RAM_SIZE;
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_FB_GET_INFO_V2, fb, 0);
    fb.fbInfoListSize = NV2080_CTRL_FB_INFO_MAX_LIST_SIZE + 1;
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_FB_GET_INFO_V2, fb, -LKL_EINVAL);
    static NV2080_CTRL_GRMGR_GET_GR_FS_INFO_PARAMS units = {.numQueries = NV2080_CTRL_GRMGR_GR_FS_INFO_MAX_QUERIES + 1};
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_GRMGR_GET_GR_FS_INFO, units, -LKL_EINVAL);
    /* Asked by libnvcuvid: the old class list, count first, then the list; and GPU/CPU clock pairs. */
    struct { NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS head; uint32_t list[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE]; } classes = {{0}};
    CONTROL_IS(on_device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, classes.head, 0);
    OK(((NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS *)a.stage)->numClasses == sim_chip->count && !((NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS *)a.stage)->classList);
    classes.head.numClasses = sim_chip->count;
    OK(!ask(&a, RK_NV_QUERY_CHILD, x.control, on_device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &classes,
            sizeof(classes.head) + sim_chip->count * sizeof(uint32_t), NULL));
    OK(!memcmp(a.stage + sizeof(classes.head), sim_chip->classes, sim_chip->count * sizeof(uint32_t)) &&
       !((NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS *)a.stage)->classList);
    classes.head.numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE + 1;
    CONTROL_IS(on_device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, classes.head, -LKL_EINVAL);
    CONTROL_IS(on_sub, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, classes.head, -LKL_EACCES);
    NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS clocks = {.cpuClkId = NV2080_TIMER_GPU_CPU_TIME_CPU_CLK_ID_OSTIME, .sampleCount = 2};
    clocks.samples[5].gpuTime = 7; /* the owner sends only the two inputs */
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO, clocks, 0);
    memcpy(&clocks, a.stage, sizeof(clocks));
    OK(clocks.samples[1].gpuTime && clocks.samples[1].cpuTime && !clocks.samples[5].gpuTime);
    CONTROL_IS(on_device, NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO, clocks, -LKL_EACCES);
    clocks.sampleCount = NV2080_CTRL_TIMER_GPU_CPU_TIME_MAX_SAMPLES + 1;
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO, clocks, -LKL_EINVAL);
    clocks = (NV2080_CTRL_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO_PARAMS){.cpuClkId = 0x25, .sampleCount = 1};
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO, clocks, -LKL_EINVAL);
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_GPU_EXEC_REG_OPS, nothing, -LKL_EACCES);
    CONTROL_IS(on_sub, 0x20809062u, nothing, -LKL_EACCES); /* the firmware's too, and an order no driver was seen to send */
    CONTROL_IS(on_sub, NV2080_CTRL_CMD_FIFO_DISABLE_CHANNELS, nothing, -LKL_EACCES);
    CONTROL_IS(on_device, NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY, nothing, -LKL_EACCES);
    const NV83DE_ALLOC_PARAMETERS debug = {.hAppClient = x.root, .hClass3dObject = x.channel}, other = {.hAppClient = y.root, .hClass3dObject = x.channel},
        blank = {.hClass3dObject = x.channel};
    const uint32_t debugger = child(&a, x.control, x.root, x.device, GT200_DEBUGGER, &debug, sizeof(debug));
    OK(debugger && !child(&a, x.control, x.root, x.device, GT200_DEBUGGER, &other, sizeof(other)) &&
       !child(&a, x.control, x.root, x.device, GT200_DEBUGGER, &blank, sizeof(blank)));
    CONTROL_IS((uint64_t)x.root << 32 | debugger, NV83DE_CTRL_CMD_DEBUG_SET_EXCEPTION_MASK, nothing, 0);
    CONTROL_IS((uint64_t)x.root << 32 | debugger, NV83DE_CTRL_CMD_DEBUG_READ_MEMORY, nothing, -LKL_EACCES);
    CONTROL_IS((uint64_t)x.root << 32 | debugger, NV83DE_CTRL_CMD_DEBUG_WRITE_MEMORY, nothing, -LKL_EACCES);
    const NV_CONFIDENTIAL_COMPUTE_ALLOC_PARAMS conf = {.hClient = x.root}, conf2 = {.hClient = y.root};
    OK(child(&a, x.control, x.root, x.root, NV_CONFIDENTIAL_COMPUTE, &conf, sizeof(conf)) &&
       !child(&a, x.control, x.root, x.root, NV_CONFIDENTIAL_COMPUTE, &conf2, sizeof(conf2)) &&
       !child(&a, x.control, x.root, x.device, NV_CONFIDENTIAL_COMPUTE, &conf, sizeof(conf)));
    OK(!ask(&a, RK_UVM_BUILD, x.control, x.root, 0, NULL, 0, NULL) && !memcmp(((RKUvmBuild *)a.stage)->driver, "620.85.02", 10));
    OK(ask(&a, RK_UVM_BUILD, x.control, y.root, 0, NULL, 0, NULL) == -LKL_EBADF);
    RKUvmShare policy = {.target = x.root, .mask = 1, .type = RS_SHARE_TYPE_PID};
    OK(!ask(&a, RK_UVM_SHARE, x.control, x.root, 0, &policy, sizeof(policy), NULL));
    policy.type = RS_SHARE_TYPE_ALL;
    OK(ask(&a, RK_UVM_SHARE, x.control, x.root, 0, &policy, sizeof(policy), NULL) == -LKL_EACCES);
    policy = (RKUvmShare){.target = y.root, .mask = 1, .type = RS_SHARE_TYPE_PID};
    OK(ask(&a, RK_UVM_SHARE, x.control, x.root, 0, &policy, sizeof(policy), NULL) == -LKL_EACCES);
    /* NV_ESC_RM_SHARE, a policy for one object or for the root itself. RM takes any policy a process sets on
     * its own objects, and gets every one here with its own names. A target or an object this client does not
     * have gets RM's status for that, and RM is not asked: the number would be somebody else's there. */
    RmClient *mine = own_root(&a.session, x.root);
    unsigned shares = sim.shares;
#define SHARE_IS(object, policy, answer) OK(!ask(&a, RK_UVM_SHARE, x.control, x.root, object, &(policy), sizeof(policy), &said) && said == (answer))
    RKUvmShare open = {.target = x.root, .mask = 1, .type = RS_SHARE_TYPE_PID, .action = RS_SHARE_ACTION_FLAG_COMPOSE};
    SHARE_IS(x.video, open, NV_OK);
    OK(sim.shares == shares + 1 && sim.last_share.type == RS_SHARE_TYPE_PID && sim.last_share.target == mine->handle &&
       sim.last_share.action == RS_SHARE_ACTION_FLAG_COMPOSE);
    SHARE_IS(x.root, open, NV_OK); /* the root: every object in it */
    open = (RKUvmShare){.mask = 1, .type = RS_SHARE_TYPE_OS_SECURITY_TOKEN};
    SHARE_IS(x.pages, open, NV_OK);
    open = (RKUvmShare){.type = RS_SHARE_TYPE_NONE};
    SHARE_IS(x.pages, open, NV_OK);
    open = (RKUvmShare){.target = x.root, .mask = 1, .type = RS_SHARE_TYPE_CLIENT};
    SHARE_IS(x.video, open, NV_OK);
    OK(sim.shares == shares + 5 && sim.last_share.target == mine->handle);
    /* What libcuda sends for cuIpcGetMemHandle: everybody may duplicate this memory. */
    open = (RKUvmShare){.target = x.root, .mask = 1, .type = RS_SHARE_TYPE_ALL};
    SHARE_IS(x.video, open, NV_OK);
    OK(sim.shares == shares + 6 && sim.last_share.type == RS_SHARE_TYPE_ALL && sim.last_share.target == mine->handle);
    static const uint32_t wide[] = {RS_SHARE_TYPE_GPU, RS_SHARE_TYPE_SMC_PARTITION, RS_SHARE_TYPE_FM_CLIENT};
    for (unsigned i = 0; i < sizeof(wide) / sizeof(*wide); ++i) {
        open = (RKUvmShare){.target = 7, .mask = 1, .type = wide[i], .action = RS_SHARE_ACTION_FLAG_REQUIRE};
        SHARE_IS(x.root, open, NV_OK);
        OK(sim.last_share.type == wide[i] && sim.last_share.target == 7); /* a number RM only keeps */
    }
    OK(sim.shares == shares + 9);
    /* And still nobody else gets at it: another client cannot name this root or this memory, by its
     * own names or by RM's, to duplicate it, to map it for the GPU or to hand it to UVM. */
    const RmChild *opened = object_for(mine, x.video);
    const RKDup thefts[] = {{x.root, x.video, 0, 0}, {mine->handle, opened->handle, 0, 0}, {y.root, opened->handle, 0, 0}};
    for (unsigned i = 0; i < sizeof(thefts) / sizeof(*thefts); ++i)
        OK(ask(&b, RK_NV_DUP_OBJECT, y.control, (uint64_t)y.root << 32 | y.device, 0, &thefts[i], sizeof(thefts[i]), NULL) == -LKL_EACCES);
    OK(uvm(&b, &y, RK_UVM_MAP, (RKUvm){.base = base, .length = 65536, .file = y.control, .root = mine->handle, .object = opened->handle, .uuid = sim_uuid}, NULL) == -LKL_EACCES);
    OK(uvm(&b, &y, RK_UVM_MAP, (RKUvm){.base = base, .length = 65536, .file = y.control, .root = y.root, .object = opened->handle, .uuid = sim_uuid}, NULL) == -LKL_EACCES);
    open = (RKUvmShare){.mask = 1, .type = RS_SHARE_TYPE_ALL, .action = RS_SHARE_ACTION_FLAG_REVOKE};
    SHARE_IS(x.video, open, NV_OK);
    OK(sim.shares == shares + 10 && sim.last_share.action == RS_SHARE_ACTION_FLAG_REVOKE);
    open = (RKUvmShare){.target = y.root, .mask = 1, .type = RS_SHARE_TYPE_CLIENT}; /* another client's root, by its name there and by RM's */
    SHARE_IS(x.video, open, NV_ERR_INVALID_OBJECT_HANDLE);
    open.target = inner->handle;
    SHARE_IS(x.video, open, NV_ERR_INVALID_OBJECT_HANDLE);
    open.target = 0;
    SHARE_IS(x.video, open, NV_ERR_INVALID_OBJECT_HANDLE);
    open = (RKUvmShare){.mask = 1, .type = RS_SHARE_TYPE_MAX};
    SHARE_IS(x.video, open, NV_ERR_INVALID_ARGUMENT);
    open = (RKUvmShare){.target = x.root, .mask = 1, .type = RS_SHARE_TYPE_ALL};
    SHARE_IS(0x7654321, open, NV_ERR_OBJECT_NOT_FOUND);
    SHARE_IS(y.video, open, NV_ERR_OBJECT_NOT_FOUND);
    SHARE_IS(secret->handle, open, NV_ERR_OBJECT_NOT_FOUND);
    OK(sim.shares == shares + 10); /* none of those reached RM */
    OK(ask(&a, RK_UVM_SHARE, x.control, y.root, y.video, &open, sizeof(open), NULL) == -LKL_EBADF); /* not its root */
    OK(ask(&a, RK_UVM_SHARE, x.uvm, x.root, x.video, &open, sizeof(open), NULL) == -LKL_EACCES);     /* not RM's file */
    /* NV_ESC_SYS_PARAMS: the driver's one size of a memory block, as on Linux. The first caller sets it; the same
     * number is accepted again, from anybody, and another one is busy; on a file of the card the driver says no. */
    uint64_t block = 128 << 20, other_block = 256 << 20;
    OK(!sim.block_bytes && !ask(&a, RK_UVM_BLOCK_SIZE, x.control, 0, 0, &block, sizeof(block), NULL) && sim.block_bytes == block);
    OK(!ask(&a, RK_UVM_BLOCK_SIZE, x.control, 0, 0, &block, sizeof(block), NULL));
    OK(!ask(&b, RK_UVM_BLOCK_SIZE, y.control, 0, 0, &block, sizeof(block), NULL));
    OK(ask(&a, RK_UVM_BLOCK_SIZE, x.control, 0, 0, &other_block, sizeof(other_block), NULL) == -LKL_EBUSY);
    OK(ask(&b, RK_UVM_BLOCK_SIZE, y.control, 0, 0, &other_block, sizeof(other_block), NULL) == -LKL_EBUSY && sim.block_bytes == block);
    OK(ask(&a, RK_UVM_BLOCK_SIZE, x.gpu, 0, 0, &block, sizeof(block), NULL) == -LKL_EINVAL);
    OK(ask(&a, RK_UVM_BLOCK_SIZE, x.uvm, 0, 0, &block, sizeof(block), NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_BLOCK_SIZE, x.control, 1, 0, &block, sizeof(block), NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_BLOCK_SIZE, y.control, 0, 0, &block, sizeof(block), NULL) == -LKL_EBADF); /* another client's file */
    sim.block_bytes = 0; /* the clients that follow never ask: this kernel has no memory blocks */
    RKUvmChannels list = {.count = 1, .name = {x.channel}};
    OK(!ask(&a, RK_UVM_CHANNEL_IDS, x.control, on_device, 0, &list, sizeof(list), NULL) && ((RKUvmChannels *)a.stage)->name[0] == 8);
    list.name[0] = y.channel;
    OK(ask(&a, RK_UVM_CHANNEL_IDS, x.control, on_device, 0, &list, sizeof(list), NULL) == -LKL_EACCES);
    list = (RKUvmChannels){.count = RK_UVM_CHANNELS + 1, .name = {x.channel}};
    OK(ask(&a, RK_UVM_CHANNEL_IDS, x.control, on_device, 0, &list, sizeof(list), NULL) == -LKL_EINVAL);
    OK(!sim.leaked_names && !sim.foreign && !sim.unknown);

    /* An abnormal end: the channel and a mapping are live. UVM lets go first. */
    OK(!uvm(&a, &x, RK_UVM_MAP, named(&x, x.pages, base, size), &status) && !status);
    OK(sim.live_uvm == 3);
    OK(!uvm_end(&a.session) && !a.session.uvm);
    while (a.session.files) OK(!file_close(&a.session, &a.session.files));
    OK(!sim.late_uvm && sim.live_uvm == 1 && ranges() == 1); /* the other client's */
    OK(a.worker.objects == a.worker.freed && a.worker.sessions == a.worker.retired);

    /* The other way round, as a client may do it: RM's objects go first. */
    OK(!ask(&b, RK_NV_END_SESSION, y.control, y.root, 0, NULL, 0, NULL));
    OK(!uvm(&b, &y, RK_UVM_FREE_RANGE, (RKUvm){.base = base}, &status) && !status);
    OK(uvm(&b, &y, RK_UVM_MAP, named(&y, y.video, base, size), NULL) == -LKL_EACCES);
    OK(uvm(&b, &y, RK_UVM_POOL, (RKUvm){.base = base, .length = size, .uuid = sim_uuid, .nonce = 7}, NULL) == -LKL_EACCES);
    OK(!ask(&b, RK_FS_CLOSE, y.uvm, 0, 0, NULL, 0, NULL) && !b.session.uvm);
    OK(uvm(&b, &y, RK_UVM_PAGEABLE, zero, NULL) == -LKL_EBADF);
    while (b.session.files) OK(!file_close(&b.session, &b.session.files));
    OK(!sim.live_uvm && b.worker.objects == b.worker.freed);
    printf("UVM_REQUESTS foreign=%u names=%u scoped=%u unknown=%u controls=%u files=%u ok=1\n", sim.foreign, sim.leaked_names,
           sim.scoped_by_uvm, sim.unknown, sim.controls, sim.uvm_files);
}

/* --- Managed memory, request by request -------------------------------------------------------
 * The test is both clients here: it asks for views on their grant ports, with its own identity,
 * and a thread of its own plays each client's revocation thread. No answer is ever late here:
 * a late client is ended, and this process would be it (clients() proves that with a real one). */
typedef struct {
    Direct *d;
    RKRevokePage *page;
    pthread_t thread;
    _Atomic bool stop;
    _Atomic uint32_t done;
    uint32_t delay_ms;
    /* What the first revocation found while the owner waited for it. */
    uint64_t address;
    char *held;
    unsigned in_custody, given_back, reused;
} Revoker;

static SimClient *managed_client(const Direct *d)
{
    const Managed *m = d->session.managed;
    for (SimClient *c = sim_mm.clients; m && c; c = c->next) if (c->id == m->id) return c;
    return NULL;
}

static void *revoker(void *context)
{
    Revoker *r = context;
    bool first = true;
    while (!atomic_load(&r->stop)) {
        const uint32_t posted = atomic_load(&r->page->posted);
        if (posted == atomic_load(&r->done)) {
            (void)os_sync_wait_on_address_with_timeout(&r->page->posted, posted, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                       OS_CLOCK_MACH_ABSOLUTE_TIME, 20000000);
            continue;
        }
        if (first) {
            /* The owner waits now. The page stays in custody: the allocator never gives it out. */
            first = false;
            r->address = atomic_load(&r->page->entry[posted % RK_REVOKE_ENTRIES].address);
            pthread_mutex_lock(&sim_mm.lock);
            SimClient *c = managed_client(r->d);
            for (SimHeld *h = c ? c->held : NULL; h; h = h->next) { r->held = h->page; ++r->in_custody; }
            char *taken[40];
            unsigned got = 0;
            for (unsigned i = 0; c && i < 40; ++i) if ((taken[got] = sim_mm_alloc(c))) r->reused += taken[got++] == r->held;
            for (unsigned i = 0; i < got; ++i) sim_mm_put(taken[i]);
            r->given_back = got;
            pthread_mutex_unlock(&sim_mm.lock);
            usleep(r->delay_ms * 1000);
        }
        atomic_store(&r->done, posted);
        atomic_store(&r->page->acked, posted);
        (void)os_sync_wake_by_address_all(&r->page->acked, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
    }
    return NULL;
}

/* The test as a client: its grant port, its identity. */
static void managed_client_side(Direct *d, const char *scope)
{
    OK(!rk_grants_open(&d->worker.grants));
    OK(!mach_port_insert_right(mach_task_self(), d->worker.grants, d->worker.grants, MACH_MSG_TYPE_MAKE_SEND));
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    OK(!task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&d->worker.peer, &count));
    d->worker.task = (int)lkl_sys_getpid();
    d->worker.user = 0;
    d->session.scope_bytes = (int)strlen(scope);
    memcpy(d->session.scope, scope, strlen(scope) + 1);
}

static int managed_begin_direct(Direct *d, const Graph *g, Revoker *r)
{
    uint64_t nonce = 0x5eed0001 + (uint64_t)(uintptr_t)d % 997;
    mach_port_t reply = MACH_PORT_NULL;
    void *page = NULL;
    OK(!rk_view_request(d->worker.grants, nonce, &reply));
    const int rc = ask(d, RK_UVM_REVOKES, g->uvm, 0, 0, &nonce, sizeof(nonce), NULL);
    if (!rc) OK(!rk_view_receive(&reply, nonce, RK_REVOKE_BYTES, true, &page));
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    if (rc) return rc;
    *r = (Revoker){.d = d, .page = page};
    OK(!pthread_create(&r->thread, NULL, revoker, r));
    return 0;
}

/* One fault as the client asks it. The view, or the request's status. */
static int managed_touch(Direct *d, const Graph *g, uint64_t address, bool write, char **view, RKManagedFault *answer)
{
    RKManagedFault q = {.address = address, .write = write, .nonce = arc4random() | 1ull << 40};
    mach_port_t reply = MACH_PORT_NULL;
    OK(!rk_view_request(d->worker.grants, q.nonce, &reply));
    const int rc = ask(d, RK_UVM_FAULT, g->uvm, 0, 0, &q, sizeof(q), NULL);
    if (!rc) {
        memcpy(answer, d->stage, sizeof(*answer));
        OK(!rk_view_receive(&reply, q.nonce, RK_MANAGED_PAGE, answer->writable, (void **)view));
    }
    if (reply) (void)mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
    return rc;
}

static SimManaged *managed_range(const Direct *d, uint64_t address)
{
    const SimClient *c = managed_client(d);
    for (SimUvm *u = sim.spaces; c && u; u = u->next)
        for (SimManaged *m = u->managed; m; m = m->next) if (m->client == c && address - m->base < m->bytes) return m;
    return NULL;
}

static int managed_ask(Direct *d, const Graph *g, RKManaged call, uint32_t *status)
{
    uint64_t word = 0;
    const int rc = ask(d, RK_UVM_MANAGED_CALL, g->uvm, 0, 0, &call, sizeof(call), &word);
    *status = (uint32_t)word;
    return rc;
}

static void managed_requests(void)
{
    static Direct a, b;
    static Graph x, y;
    direct(&a);
    direct(&b);
    graph(&a, &x);
    graph(&b, &y);
    managed_client_side(&a, "11");
    managed_client_side(&b, "12");
    Revoker ra, rb;
    const uint64_t base = 0x5000000000, bytes = 4 << 20, other = 0x6000000000;
    uint32_t status = 0;
    char *view = NULL, *again = NULL, *theirs = NULL;
    RKManagedFault got;

    /* Before the page of revocations there is no managed memory, and it is asked once. */
    OK(ask(&a, RK_UVM_MANAGED, x.uvm, base, bytes, NULL, 0, NULL) == -LKL_EACCES);
    OK(ask(&a, RK_UVM_REVOKES, x.control, 0, 0, NULL, 0, NULL) == -LKL_EOPNOTSUPP);
    OK(ask(&a, RK_UVM_REVOKES, y.uvm, 0, 0, NULL, 0, NULL) == -LKL_EBADF); /* another client's file */
    OK(!managed_begin_direct(&a, &x, &ra));
    OK(managed_begin_direct(&a, &x, &rb) == -LKL_EBUSY);
    rk_grants_flush(a.worker.grants);
    setenv("READY_MANAGED_LIMIT_MB", "4", 1); /* two chunks for the second client */
    OK(!managed_begin_direct(&b, &y, &rb));
    unsetenv("READY_MANAGED_LIMIT_MB");

    /* Ranges: whole kernel pages of the client's own address space. Two clients may use the same
     * address: each has its own. */
    OK(ask(&a, RK_UVM_MANAGED, x.uvm, base + 4096, bytes, NULL, 0, NULL) == -LKL_EINVAL);
    OK(ask(&a, RK_UVM_MANAGED, x.uvm, 1ull << 47, bytes, NULL, 0, NULL) == -LKL_EINVAL);
    OK(ask(&a, RK_UVM_MANAGED, y.uvm, base, bytes, NULL, 0, NULL) == -LKL_EBADF);
    OK(!ask(&a, RK_UVM_MANAGED, x.uvm, base, bytes, NULL, 0, NULL));
    OK(!ask(&b, RK_UVM_MANAGED, y.uvm, base, bytes, NULL, 0, NULL));
    OK(!ask(&b, RK_UVM_MANAGED, y.uvm, other, 16 << 20, NULL, 0, NULL));

    /* A fault lends one page of the client's own reserve, where the fault was. */
    RKManagedFault bad = {.address = base, .nonce = 9, .pad = 1};
    OK(ask(&a, RK_UVM_FAULT, x.uvm, 0, 0, &bad, sizeof(bad), NULL) == -LKL_EINVAL);
    OK(!managed_touch(&a, &x, base, true, &view, &got) && got.writable);
    memset(view, 0xa5, RK_MANAGED_PAGE);
    SimManaged *ma = managed_range(&a, base);
    OK(ma && ma->client == managed_client(&a) && ma->cpu[0] && !memcmp(ma->cpu[0], view, RK_MANAGED_PAGE));
    OK(sim_mm_scope_of(ma->cpu[0]) == 11);
    /* The other client at the same address: its own page, with nothing of the first. */
    OK(!managed_touch(&b, &y, base, false, &theirs, &got) && !got.writable);
    OK(theirs[0] == 0 && theirs[RK_MANAGED_PAGE - 1] == 0);
    SimClient *cb = managed_client(&b);
    for (SimUvm *u = sim.spaces; u; u = u->next)
        for (SimManaged *m = u->managed; m; m = m->next) if (m->client == cb && m->base == base) OK(sim_mm_scope_of(m->cpu[0]) == 12);
    (void)rk_view_drop(theirs, RK_MANAGED_PAGE);
    /* Not mapped in this client's address space: none of the other's ranges is reachable. */
    OK(managed_touch(&a, &x, other, false, &theirs, &got) == -LKL_EFAULT);
    OK(managed_touch(&a, &x, base + bytes, false, &theirs, &got) == -LKL_EFAULT);
    rk_grants_flush(a.worker.grants);

    /* To the card: the CPU's PTE goes, the owner waits for the client, the page stays in custody
     * meanwhile and is never given out; the data arrive. */
    ra.delay_ms = 30;
    RKManaged move = {.command = RK_MANAGED_MIGRATE, .base = base, .length = bytes};
    memcpy(move.uuid, &sim_uuid, 16);
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    OK(!managed_ask(&a, &x, move, &status) && !status);
    const uint64_t waited_ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000;
    OK(ra.address == base && ra.in_custody == 1 && ra.held && !ra.reused && ra.given_back == 40 && waited_ms >= 30);
    OK(!sim_mm.reused_in_custody && !managed_client(&a)->custody && !ma->cpu[0] && ma->on_gpu[0]);
    OK((unsigned char)ma->gpu[0] == 0xa5 && (unsigned char)ma->gpu[RK_MANAGED_PAGE - 1] == 0xa5);
    (void)rk_view_drop(view, RK_MANAGED_PAGE); /* what the client's thread did when it answered */
    /* Back to the CPU by a read: read-only first, then a write takes it back once more. */
    OK(!managed_touch(&a, &x, base, false, &again, &got) && !got.writable && (unsigned char)again[7] == 0xa5);
    const uint32_t before = atomic_load(&ra.done);
    OK(!managed_touch(&a, &x, base, true, &view, &got) && got.writable && got.sequence == before + 1);
    OK(atomic_load(&ra.done) == before + 1); /* the read-only view was taken back first */
    (void)rk_view_drop(again, RK_MANAGED_PAGE);
    view[1] = 0x5a;
    OK(ma->cpu[0][1] == 0x5a);

    /* Advice and the other calls, in the client's own VA space; UVM's own answers. */
    RKManaged advice = {.command = RK_MANAGED_PREFER, .base = base, .length = bytes};
    memcpy(advice.uuid, &sim_uuid, 16);
    OK(!managed_ask(&a, &x, advice, &status) && !status);
    advice.command = RK_MANAGED_ACCESSED_BY;
    OK(!managed_ask(&a, &x, advice, &status) && !status);
    advice.uuid[0] ^= 1;
    OK(!managed_ask(&a, &x, advice, &status) && status == NV_ERR_INVALID_DEVICE);
    advice = (RKManaged){.command = RK_MANAGED_DUPLICATE, .base = base, .length = bytes};
    OK(!managed_ask(&a, &x, advice, &status) && !status);
    advice.base = other; /* the other client's range does not exist in this VA space */
    OK(!managed_ask(&a, &x, advice, &status) && status == NV_ERR_INVALID_ADDRESS);
    advice = (RKManaged){.command = RK_MANAGED_POPULATE, .base = base, .length = bytes};
    OK(!managed_ask(&a, &x, advice, &status) && status == NV_ERR_NOT_SUPPORTED);
    advice = (RKManaged){.command = RK_MANAGED_NOT_DUPLICATE, .base = base, .length = bytes, .semaphore = 64};
    OK(managed_ask(&a, &x, advice, &status) == -LKL_EINVAL); /* not a field of this call */
    advice = (RKManaged){.command = RK_MANAGED_COMMANDS, .base = base, .length = bytes};
    OK(managed_ask(&a, &x, advice, &status) == -LKL_EINVAL);
    advice = (RKManaged){.command = RK_MANAGED_MIGRATE, .base = base, .length = bytes, .flags = 8};
    OK(managed_ask(&a, &x, advice, &status) == -LKL_EINVAL);

    /* The second client's cap: two chunks, then UVM gets no memory, never common RAM. */
    unsigned lent = 0;
    int last = 0;
    for (uint64_t at = other; at < other + (16 << 20) && !last; at += RK_MANAGED_PAGE) {
        last = managed_touch(&b, &y, at, true, &theirs, &got);
        if (!last) { ++lent; (void)rk_view_drop(theirs, RK_MANAGED_PAGE); }
    }
    rk_grants_flush(b.worker.grants);
    OK(lent == 2 * SIM_CHUNK_PAGES - 1 && last == -LKL_EFAULT && sim_mm.refused); /* one page of the cap holds the first fault */

    /* Unmapped: the pages go, through custody, and the range with them. */
    OK(!ask(&a, RK_UVM_MANAGED_OFF, x.uvm, base, bytes, NULL, 0, NULL));
    OK(!managed_range(&a, base));
    (void)rk_view_drop(view, RK_MANAGED_PAGE);
    printf("UVM_MANAGED_REQUESTS waited_ms=%llu custody=%u given_back=%u reused=%u revocations=%u acks=%u refused=%u renewed=%u ok=1\n",
           waited_ms, ra.in_custody, ra.given_back, ra.reused, sim_mm.revocations, sim_mm.acks, sim_mm.refused, sim_mm.renewed);

    /* The end of both: no client mm, no range, no page held, no VA space left. */
    OK(!uvm_end(&a.session) && !uvm_end(&b.session));
    atomic_store(&ra.stop, true);
    atomic_store(&rb.stop, true);
    pthread_join(ra.thread, NULL);
    pthread_join(rb.thread, NULL);
    while (a.session.files) OK(!file_close(&a.session, &a.session.files));
    while (b.session.files) OK(!file_close(&b.session, &b.session.files));
    if (sim_mm.clients || sim.live_uvm || sim_mm.foreign || sim_mm.reused_in_custody)
        printf("UVM_MANAGED_LEFT clients=%d live=%u foreign=%u reused=%u\n", sim_mm.clients != NULL, sim.live_uvm, sim_mm.foreign,
               sim_mm.reused_in_custody);
    OK(!sim_mm.clients && !sim.live_uvm && !sim_mm.foreign && !sim_mm.reused_in_custody);
    for (unsigned i = 0; i < SIM_CHUNKS; ++i) for (unsigned k = 0; k < SIM_CHUNK_PAGES; ++k) OK(!sim_mm.chunk[i].refs[k]);
    rk_grants_close(&a.worker.grants);
    rk_grants_close(&b.worker.grants);
}

/* Real clients. `kill` names the step at which the first one dies. */
static int clients(const char *probe, const char *library, const char *icd, unsigned count, const char *death)
{
    enum { MOST = 2 };
    char directory[] = "./uvm.XXXXXXXX", owner[PATH_MAX], text[4][PATH_MAX + 64], card[64];
    if (count > MOST || !mkdtemp(directory) || !realpath("./shared-owner", owner)) return 1;
    ready_host_snprintf(text[0], sizeof(text[0]), "READY_NVIDIA_ICD=%s", icd);
    ready_host_snprintf(text[1], sizeof(text[1]), "READY_SHARED_OWNER=%s", owner);
    /* "silent": a client that never gives a managed page back, which the owner has to end. */
    if (death && !strcmp(death, "silent")) ready_host_snprintf(text[2], sizeof(text[2]), "READY_MANAGED_TEST_SILENT=1");
    else ready_host_snprintf(text[2], sizeof(text[2]), "CUDA_PROBE_KILL=%s", death ? death : "none");
    ready_host_snprintf(card, sizeof(card), "READY_SHARED_GPU=10de:%04x", sim_chip->device);
    /* nvcodec_probe.c on a made-up card: where it writes what it encoded and decoded. */
    const char *output = getenv("NVCODEC_PROBE_OUTPUT");
    if (output) ready_host_snprintf(text[3], sizeof(text[3]), "NVCODEC_PROBE_OUTPUT=%s", output);
    char *plain[] = {"PATH=/usr/bin:/bin", "HOME=.", "TMPDIR=./", card, "CUDA_PROBE_SIMULATED=1", text[0], text[1],
                     output ? text[3] : NULL, NULL};
    char *dying[] = {"PATH=/usr/bin:/bin", "HOME=.", "TMPDIR=./", card, "CUDA_PROBE_SIMULATED=1", text[0], text[1], text[2], NULL};
    char *args[] = {(char *)probe, (char *)library, NULL};
    RKServer server = {.generation = token(), .listener = -1, .program = args[0], .args = args};
    server.address.sun_family = AF_UNIX;
    ready_host_snprintf(server.address.sun_path, sizeof(server.address.sun_path), "%s/owner", directory);
    server.listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server.listener < 0 || bind(server.listener, (struct sockaddr *)&server.address, sizeof(server.address)) || listen(server.listener, 2)) return 2;
    RKAdmission in[MOST] = {0};
    RKControl work[MOST] = {0};
    pthread_t threads[MOST];
    RKRegisters registers = {.lock = PTHREAD_MUTEX_INITIALIZER};
    RKWindow window = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    for (unsigned i = 0; i < count; ++i) {
        server.env = !i && death ? dying : plain;
        server.wait_ms = 60000; /* 400 MB of libraries */
        const int rc = rk_admit(&server, &in[i], i, RK_DISCOVER);
        if (rc) { printf("UVM_ADMIT failed=%d\n", rc); return 3; }
        work[i] = (RKControl){.size = sizeof(work[i]), .socket = in[i].socket, .stage = in[i].stage, .join = in[i].join, .registers = &registers,
                              .window = &window, .grants = in[i].grants, .peer = in[i].peer};
        if (pthread_create(&threads[i], NULL, ready_lkl_control_v1, &work[i])) return 4;
    }
    int result = 0, codes[MOST];
    for (unsigned i = 0; i < count; ++i) {
        pthread_mutex_lock(&window.lock);
        while (!work[i].ended) pthread_cond_wait(&window.changed, &window.lock);
        pthread_mutex_unlock(&window.lock);
        while (waitpid(in[i].pid, &codes[i], 0) < 0 && errno == EINTR) {}
        close(in[i].socket);
        rk_grants_close(&in[i].grants);
        pthread_mutex_lock(&registers.lock);
        for (uint64_t n = 0; n < work[i].lent; ++n) rk_range_retire(&registers.range);
        pthread_mutex_unlock(&registers.lock);
    }
    unsigned outside = 0;
    bool clean = !window.object;
    for (unsigned i = 0; !clean && i < 500; ++i, usleep(10000))
        clean = rk_outside_references(window.alias, window.object, &outside) && outside == window.constant;
    const bool settled = registers.range.state == RK_RANGE_CLOSED || rk_range_settled(&registers.range, 3000);
    pthread_mutex_lock(&window.lock);
    window.open = true;
    pthread_cond_broadcast(&window.changed);
    pthread_mutex_unlock(&window.lock);
    for (unsigned i = 0; i < count; ++i) {
        pthread_join(threads[i], NULL);
        const bool dead = !i && death;
        const bool good = dead ? WIFSIGNALED(codes[i]) && WTERMSIG(codes[i]) == SIGKILL && work[i].result == -LKL_EPIPE : !codes[i] && work[i].result == -LKL_EPIPE;
        printf("UVM_CLIENT index=%u killed=%d exit=%d status=%d requests=%llu refused=%llu objects=%llu freed=%llu views=%llu channels=%llu ok=%d\n", i,
               dead, codes[i], work[i].result, work[i].requests, work[i].denied, work[i].objects, work[i].freed, work[i].shared_views, work[i].channels, good);
        if (!good || work[i].objects != work[i].freed || work[i].opened != work[i].closed || work[i].sessions != work[i].retired) result = 5;
    }
    if (registers.alias) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)registers.alias, registers.range.bytes);
    if (window.alias) (void)mach_vm_deallocate(mach_task_self(), (uintptr_t)window.alias, RK_RANGE_PAGE);
    close(server.listener);
    unlink(server.address.sun_path);
    rmdir(directory);
    unsigned left = 0;
    for (SimObject *o = sim.objects; o; o = o->next) ++left;
    printf("UVM_GROUP clients=%u clean=%d settled=%d foreign=%u names=%u scoped=%u faults=%u late=%u live=%u left=%u unknown=%u copies=%u releases=%u jobs=%u\n",
           count, clean, settled, sim.foreign, sim.leaked_names, sim.scoped_by_uvm, sim.faults, sim.late_uvm, sim.live_uvm, left, sim.unknown,
           sim.copies, sim.releases, sim.jobs);
    unsigned held = 0;
    for (unsigned i = 0; i < SIM_CHUNKS; ++i) for (unsigned k = 0; k < SIM_CHUNK_PAGES; ++k) held += sim_mm.chunk[i].refs[k] != 0;
    printf("UVM_MANAGED clients=%u silent=%d faults=%u gpu_faults=%u reached=%u migrations=%u advice=%u revocations=%u acks=%u late=%u held=%u "
           "foreign=%u reused_in_custody=%u mms=%d\n", count, death && !strcmp(death, "silent"), sim_mm.faults, sim_mm.gpu_faults, sim_mm.gpu_reached, sim_mm.migrations,
           sim_mm.advice, sim_mm.revocations, sim_mm.acks, sim_mm.lates, held, sim_mm.foreign, sim_mm.reused_in_custody, sim_mm.clients != NULL);
    if (!clean || !settled || sim.foreign || sim.leaked_names || sim.scoped_by_uvm || sim.live_uvm || left || sim.unknown || sim.late_uvm) result = 6;
    /* Every client used managed memory; only a silent one is late, and nothing stays held. */
    const bool managed = strstr(probe, "cuda-probe") != NULL; /* the probe that uses managed memory */
    if ((managed && (!sim_mm.faults || !sim_mm.revocations)) || held || sim_mm.foreign || sim_mm.reused_in_custody || sim_mm.clients ||
        sim_mm.lates != (death && !strcmp(death, "silent"))) result = 8;
    sim_mm.faults = sim_mm.gpu_faults = sim_mm.gpu_reached = sim_mm.migrations = sim_mm.advice = sim_mm.revocations = sim_mm.acks = sim_mm.lates = 0;
    if (!death && sim.faults) result = 7;
    sim.faults = sim.copies = sim.releases = sim.jobs = 0;
    sim.video_used = 0;
    return result;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    OK(!kernel_up() && !sim_begin());
    requests();
    managed_requests();
    int rc = 0;
    sim.late_uvm = 0;
    if (argc == 4 && getenv("NVCODEC_PROBE_OUTPUT")) {
        /* One client that encodes and decodes on the made-up card, as on the real one. */
        rc = clients(argv[1], argv[2], argv[3], 1, NULL);
    } else if (argc == 4 && getenv("SIM_CHIP")) {
        /* Another generation: one client, then two at work together. */
        rc = clients(argv[1], argv[2], argv[3], 1, NULL);
        if (!rc) rc = clients(argv[1], argv[2], argv[3], 2, NULL);
    } else if (argc == 4) {
        rc = clients(argv[1], argv[2], argv[3], 1, NULL);
        if (!rc) rc = clients(argv[1], argv[2], argv[3], 2, "context");
        if (!rc) rc = clients(argv[1], argv[2], argv[3], 2, "kernel");
        if (!rc) rc = clients(argv[1], argv[2], argv[3], 2, "silent");
    }
    sim_end();
    kernel_down();
    printf("UVM_TEST status=%d\n", rc);
    return rc;
}
