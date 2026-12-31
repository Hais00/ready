/* SPDX-License-Identifier: GPL-3.0-only
 * RADV, the real library, on a card that is not there.
 *
 * It takes the place of tests/lab_icd.c, SharedLKL/ClientBackend.c, DriverClient.c and Peer.c in the client's
 * sources: the ELF loader brings libvulkan_radeon.so up as in a game, and every Linux call it makes is answered
 * here by a small amdgpu of its own. What the card looks like (registers, shader engines, sizes) comes from
 * Mesa's table of real cards (src/amd/common/amdgpu_devices.c). No video memory is visible to the CPU, which is
 * what the owner tells its clients.
 *
 * Submitted command buffers are read back packet by packet, and the packets that matter for a barrier's signal
 * run: WRITE_DATA, RELEASE_MEM / EVENT_WRITE_EOP, ZPASS_DONE and WAIT_REG_MEM. A wait that nothing satisfies
 * would hang a real card and fails here. For each signal it notes in which memory it is. On GFX9 it also reads how a
 * barrier empties the L2 cache (RELEASE_MEM, ACQUIRE_MEM): everything, or with RADV_PERFTEST=ncl2 only the lines of
 * ordinary memory, and then never in the packet that empties the L1, which would do neither.
 *
 *   radv-offline LIBVULKAN_RADEON.so CARD vram|gtt       (vega10, polaris10, navi21, ...; what is expected)
 *
 * Built and run by Scripts/test_nvidia_lkl.py --amd-profile ... --mesa-source TREE; RADV_OFFLINE_TRACE=1 prints the
 * calls that are not answered. It says nothing about speed, and nothing about what a card draws. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <lkl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include "common/amdgpu_devices.h"

extern int linux_elf_vulkan_icd_open(const char *, void **, void **, void **);
bool rk_amd_client = true;
static const struct amdgpu_device *card;
static unsigned failures;
static bool trace;
#define FAIL(...) do { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } while (0)

/* --- files ------------------------------------------------------------------------------------------------- */
#define SYS "/sys/dev/char/226:128/device"
struct node { const char *path, *text; unsigned mode; };
static char pci_ids[4][16];
static const struct node nodes[] = {
    {"/dev/dri", NULL, LKL_S_IFDIR | 0755}, {"/dev/dri/renderD128", NULL, LKL_S_IFCHR | 0666},
    {SYS, NULL, LKL_S_IFDIR | 0755}, {SYS "/drm", NULL, LKL_S_IFDIR | 0755}, {SYS "/drm/renderD128", NULL, LKL_S_IFDIR | 0755},
    {SYS "/subsystem", "../../../../bus/pci", LKL_S_IFLNK | 0777},
    {SYS "/uevent", "DRIVER=amdgpu\nPCI_CLASS=30000\nPCI_SLOT_NAME=0000:04:00.0\n", LKL_S_IFREG | 0444},
    {SYS "/vendor", "0x1002\n", LKL_S_IFREG | 0444}, {SYS "/device", pci_ids[0], LKL_S_IFREG | 0444},
    {SYS "/subsystem_vendor", "0x1002\n", LKL_S_IFREG | 0444}, {SYS "/subsystem_device", "0x0001\n", LKL_S_IFREG | 0444},
    {SYS "/revision", pci_ids[1], LKL_S_IFREG | 0444},
};
enum { FILES = 256, FIRST = 100 };
static struct { const struct node *node; uint64_t at; } files[FILES];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static const struct node *find(const char *path)
{
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); ++i) if (!strcmp(nodes[i].path, path)) return &nodes[i];
    return NULL;
}
static long new_file(const struct node *node)
{
    for (int i = 0; i < FILES; ++i) if (!files[i].node) { files[i].node = node; files[i].at = 0; return FIRST + i; }
    return -LKL_EMFILE;
}
static void stat_of(const struct node *node, struct lkl_stat *out)
{
    memset(out, 0, sizeof(*out));
    out->st_mode = node->mode; out->st_nlink = 1; out->st_blksize = 4096;
    if ((node->mode & LKL_S_IFMT) == LKL_S_IFCHR) out->st_rdev = 226u << 8 | 128u;
    if (node->text) out->st_size = (long)strlen(node->text);
}
void lab_icd_refused(int ioctl_call) { FAIL("refused %s", ioctl_call ? "ioctl" : "mmap"); }

static long call(long nr, long *a)
{
    const struct node *node = NULL;
    const bool path = nr == __lkl__NR_openat || nr == __lkl__NR_newfstatat || nr == __lkl__NR_faccessat || nr == __lkl__NR_readlinkat;
    if (path) {
        if (nr == __lkl__NR_newfstatat && !*(const char *)a[1] && a[0] >= FIRST && a[0] < FIRST + FILES) node = files[a[0] - FIRST].node;
        else node = find((const char *)a[1]);
        if (trace) printf("path nr=%ld %s %s\n", nr, (const char *)a[1], node ? "ok" : "-");
        if (!node) return -LKL_ENOENT;
        if (nr == __lkl__NR_openat) return new_file(node);
        if (nr == __lkl__NR_faccessat) return 0;
        if (nr == __lkl__NR_newfstatat) { stat_of(node, (void *)a[2]); return 0; }
        if ((node->mode & LKL_S_IFMT) != LKL_S_IFLNK) return -LKL_EINVAL;
        const long n = (long)strlen(node->text) < a[3] ? (long)strlen(node->text) : a[3];
        memcpy((void *)a[2], node->text, (size_t)n);
        return n;
    }
    const bool mine = a[0] >= FIRST && a[0] < FIRST + FILES && files[a[0] - FIRST].node;
    if (!mine) { if (trace) printf("call nr=%ld a0=%ld\n", nr, a[0]); return nr == __lkl__NR_close ? -LKL_EBADF : -LKL_ENOSYS; }
    const int slot = (int)a[0] - FIRST;
    node = files[slot].node;
    switch (nr) {
    case __lkl__NR_close: files[slot].node = NULL; return 0;
    case __lkl__NR_fstat: stat_of(node, (void *)a[1]); return 0;
    case __lkl__NR_fcntl:
        if (a[1] == LKL_F_DUPFD_CLOEXEC || a[1] == LKL_F_DUPFD) return new_file(node);
        return 0;
    case __lkl__NR_dup: return new_file(node);
    case __lkl__NR_lseek: files[slot].at = (uint64_t)a[1]; return a[1];
    case __lkl__NR_read: case __lkl__NR_pread64: {
        if (!node->text) return -LKL_EINVAL;
        const uint64_t from = nr == __lkl__NR_read ? files[slot].at : (uint64_t)a[3], size = strlen(node->text);
        const uint64_t n = from >= size ? 0 : size - from < (uint64_t)a[2] ? size - from : (uint64_t)a[2];
        memcpy((void *)a[1], node->text + from, n);
        if (nr == __lkl__NR_read) files[slot].at += n;
        return (long)n;
    }
    case __lkl__NR_getdents64: {
        if ((node->mode & LKL_S_IFMT) != LKL_S_IFDIR) return -LKL_ENOTDIR;
        if (files[slot].at++) return 0;
        long used = 0;
        const size_t prefix = strlen(node->path);
        for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); ++i) {
            const char *name = nodes[i].path + prefix + 1;
            if (strncmp(nodes[i].path, node->path, prefix) || nodes[i].path[prefix] != '/' || strchr(name, '/')) continue;
            const uint16_t length = (uint16_t)((19 + strlen(name) + 1 + 7) & ~7ul);
            char *record = (char *)a[1] + used;
            memset(record, 0, length);
            *(uint64_t *)(void *)record = i + 1;
            memcpy(record + 16, &length, 2);
            record[18] = (char)((nodes[i].mode & LKL_S_IFMT) >> 12);
            strcpy(record + 19, name);
            used += length;
        }
        return used;
    }
    default: if (trace) printf("call nr=%ld on %s\n", nr, node->path); return -LKL_ENOSYS;
    }
}
long lkl_syscall(long nr, long *a)
{
    pthread_mutex_lock(&lock);
    const long rc = call(nr, a);
    pthread_mutex_unlock(&lock);
    return rc;
}

/* --- memory ------------------------------------------------------------------------------------------------- */
enum { OBJECTS = 1 << 16 };
struct object { void *memory; uint64_t size, domains, flags, va; bool live, mapped; };
static struct object objects[OBJECTS];
static unsigned created, alive, signal_objects;

static struct object *at_va(uint64_t va, uint64_t bytes, uint64_t *offset)
{
    for (unsigned i = 1; i <= created; ++i)
        if (objects[i].live && objects[i].va && va >= objects[i].va && va + bytes <= objects[i].va + objects[i].size) {
            *offset = va - objects[i].va;
            return &objects[i];
        }
    return NULL;
}
static uint32_t *words(uint64_t va, uint64_t bytes)
{
    uint64_t offset = 0;
    struct object *o = at_va(va, bytes, &offset);
    return o ? (uint32_t *)(void *)((char *)o->memory + offset) : NULL;
}
static bool in_vram(const struct object *o)
{
    return (o->domains & AMDGPU_GEM_DOMAIN_VRAM) && (o->flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS); /* as the owner decides */
}

/* --- the command processor ----------------------------------------------------------------------------------- */
static struct {
    unsigned submissions, streams, packets, clears, signals, signals_vram, waits, waits_vram, counters, counters_vram, secondary, unmet;
} seen;
static struct { unsigned whole, ordinary; } emptied[2]; /* of the L2, on GFX9: graphics, compute */
static bool narrow, l1_due;
static void empties(bool compute, bool ordinary)
{
    ++*(ordinary ? &emptied[compute].ordinary : &emptied[compute].whole);
}
/* CP_COHER_CNTL on GFX9: bit 3 only ordinary memory (MTYPE_NC), 18 write the L2 back, 22 the L1, 23 empty the L2. */
static void acquire(uint32_t control, bool compute)
{
    if (card->hw_ip_gfx.hw_ip_version_major != 9) return;
    const bool l2 = control >> 23 & 1, ordinary = control >> 3 & 1, l1 = control >> 22 & 1;
    if (ordinary && l1) FAIL("ACQUIRE_MEM %#x: with the limit to ordinary memory the L1 needs its own packet", control);
    if (l2 && !(control >> 18 & 1)) FAIL("ACQUIRE_MEM %#x: the L2 would be emptied without writing it back", control);
    if (l2) empties(compute, ordinary);
    if (l2 && ordinary) l1_due = true;
    else if (l1) l1_due = false;
}
static const uint32_t *handles;
static uint32_t handle_count;

/* The submission must name every buffer, except those the kernel keeps valid by itself. */
static void listed(const struct object *o, const char *what)
{
    if (o->flags & AMDGPU_GEM_CREATE_VM_ALWAYS_VALID) return;
    const uint32_t *entry = handles;
    for (uint32_t i = 0; i < handle_count; ++i, entry += 2) if (entry[0] == (uint32_t)(o - objects)) return;
    FAIL("%s in a buffer the submission does not name", what);
}
static void write_word(uint64_t va, uint32_t value, const char *what)
{
    uint64_t offset = 0;
    struct object *o = at_va(va, 4, &offset);
    if (!o) { FAIL("%s at %#llx: no memory there", what, (unsigned long long)va); return; }
    listed(o, what);
    *(uint32_t *)(void *)((char *)o->memory + offset) = value;
}
static void signal_at(uint64_t va, uint32_t value, unsigned select)
{
    if (!select) return; /* the second event of the GFX7-8 workaround may write nothing */
    uint64_t offset = 0;
    struct object *o = at_va(va, 4, &offset);
    if (!o) { FAIL("signal at %#llx: no memory there", (unsigned long long)va); return; }
    ++seen.signals; seen.signals_vram += in_vram(o);
    if (select > 2) return;
    /* The card writes later than it reads this: an old value that is as large would let the wait pass at once. */
    const uint32_t old = *(uint32_t *)(void *)((char *)o->memory + offset);
    if (value && old >= value) FAIL("signal %u over %u: the memory was not cleared", value, old);
    write_word(va, value, "signal");
}
static void run(uint64_t va, uint32_t count, bool compute, unsigned depth)
{
    for (;;) {
        const uint32_t *p = words(va, count * 4ull), *end;
        ++seen.streams;
        if (!p || depth > 3) { FAIL("command buffer at %#llx, %u words: not mapped", (unsigned long long)va, count); return; }
        uint64_t offset = 0;
        listed(at_va(va, 4, &offset), "command buffer");
        uint64_t next = 0; uint32_t next_count = 0;
        for (end = p + count; p < end;) {
            const uint32_t header = *p;
            if (header >> 30 == 2) { ++p; continue; }
            if (header >> 30 != 3) { FAIL("packet %#x", header); return; }
            const uint32_t *b = p + 1, body = ((header >> 16) & 0x3fff) + 1, op = (header >> 8) & 0xff;
            if (header == 0xffff1000) { ++p; continue; } /* a NOP of one word */
            if (b + body > end) { FAIL("packet %#x past the end", header); return; }
            ++seen.packets;
            const uint64_t address = body >= 3 ? (uint64_t)b[2] << 32 | b[1] : 0;
            if (l1_due && op != 0x58) { l1_due = false; FAIL("packet %#x before the L1 was emptied too", header); }
            switch (op) {
            case 0x58: /* ACQUIRE_MEM */
                acquire(b[0], compute);
                break;
            case 0x37: /* WRITE_DATA */
                if (((b[0] >> 8) & 15) == 5 || ((b[0] >> 8) & 15) == 2 || ((b[0] >> 8) & 15) == 1)
                    for (uint32_t i = 3; i < body; ++i) write_word(address + (i - 3) * 4, b[i], "write");
                ++seen.clears;
                break;
            case 0x46: /* EVENT_WRITE: ZPASS_DONE, 16 bytes of each render backend */
                if ((b[0] & 63) == 0x15 && body >= 3) {
                    uint64_t o = 0;
                    const uint64_t bytes = 16ull * card->dev.num_rb_pipes;
                    struct object *where = at_va(address, bytes, &o);
                    if (!where) FAIL("counters at %#llx: no memory there", (unsigned long long)address);
                    else {
                        ++seen.counters; seen.counters_vram += in_vram(where); listed(where, "counters");
                        memset((char *)where->memory + o, 0xff, bytes); /* over a signal, its wait would never end */
                    }
                }
                break;
            case 0x47: /* EVENT_WRITE_EOP (GFX7-8 graphics) */
                signal_at((uint64_t)(b[2] & 0xffff) << 32 | b[1], b[3], b[2] >> 29);
                break;
            case 0x49: { /* RELEASE_MEM */
                const uint64_t where = (uint64_t)b[3] << 32 | b[2];
                signal_at(where, b[4], b[1] >> 29);
                if (card->hw_ip_gfx.hw_ip_version_major == 9 && b[0] >> 17 & 1 && b[0] >> 15 & 1) empties(compute, b[0] >> 19 & 1);
                break;
            }
            case 0x3c: { /* WAIT_REG_MEM */
                if (!(b[0] & 0x10)) break;
                uint64_t o = 0;
                struct object *where = at_va(address, 4, &o);
                const uint32_t *value = words(address, 4);
                if (!where) { FAIL("wait at %#llx: no memory there", (unsigned long long)address); break; }
                ++seen.waits; seen.waits_vram += in_vram(where);
                listed(where, "wait");
                if ((b[0] & 7) == 3 && (*value & b[4]) != b[3]) { ++seen.unmet; FAIL("wait for %u finds %u: the card would hang", b[3], *value); }
                break;
            }
            case 0x3f: { /* INDIRECT_BUFFER */
                const uint64_t target = (uint64_t)b[1] << 32 | b[0];
                const uint32_t size = b[2] & 0xfffff;
                if (b[2] & (1u << 20)) { next = target; next_count = size; p = end; continue; } /* chain */
                ++seen.secondary;
                run(target, size, compute, depth + 1);
                break;
            }
            default: break;
            }
            p += 1 + body;
        }
        if (!next) return;
        va = next; count = next_count;
    }
}

/* --- the kernel driver ---------------------------------------------------------------------------------------- */
enum { SYNCOBJS = 1 << 16 };
static uint64_t points[SYNCOBJS]; /* of the timelines: everything submitted is done at once */
static uint32_t syncobjs = 1, contexts = 1;
static uint64_t fences;

static int info(struct drm_amdgpu_info *q)
{
    void *out = (void *)(uintptr_t)q->return_pointer;
    const uint32_t room = q->return_size;
#define ANSWER(value) do { __auto_type v__ = (value); memset(out, 0, room); memcpy(out, &v__, sizeof(v__) < room ? sizeof(v__) : room); return 0; } while (0)
    switch (q->query) {
    case AMDGPU_INFO_ACCEL_WORKING: ANSWER((uint32_t)1);
    case AMDGPU_INFO_HW_IP_INFO:
        if (q->query_hw_ip.type == AMDGPU_HW_IP_GFX) ANSWER(card->hw_ip_gfx);
        if (q->query_hw_ip.type == AMDGPU_HW_IP_COMPUTE) ANSWER(card->hw_ip_compute);
        if (q->query_hw_ip.type == AMDGPU_HW_IP_DMA) { /* not in the table: the copy engine of that generation */
            static const uint8_t version[13] = {[6] = 1, [7] = 2, [8] = 3, [9] = 4, [10] = 5, [11] = 6, [12] = 7};
            struct drm_amdgpu_info_hw_ip dma = {.hw_ip_version_major = version[card->hw_ip_gfx.hw_ip_version_major % 13], .ib_start_alignment = 256, .ib_size_alignment = 32, .available_rings = 1};
            ANSWER(dma);
        }
        memset(out, 0, room); return 0;
    case AMDGPU_INFO_HW_IP_COUNT: ANSWER((uint32_t)(q->query_hw_ip.type <= AMDGPU_HW_IP_DMA));
    case AMDGPU_INFO_FW_VERSION:
        if (q->query_fw.fw_type == AMDGPU_INFO_FW_GFX_ME) ANSWER(card->fw_gfx_me);
        if (q->query_fw.fw_type == AMDGPU_INFO_FW_GFX_PFP) ANSWER(card->fw_gfx_pfp);
        if (q->query_fw.fw_type == AMDGPU_INFO_FW_GFX_MEC) ANSWER(card->fw_gfx_mec);
        memset(out, 0, room); return 0;
    case AMDGPU_INFO_READ_MMR_REG:
        for (uint32_t i = 0; i < q->read_mmr_reg.count; ++i) {
            uint32_t value = 0;
            for (uint32_t j = 0; j < card->mmr_reg_count; ++j) {
                const uint32_t *t = &card->mmr_regs[j * 3];
                if (t[0] == q->read_mmr_reg.dword_offset + i && t[1] == q->read_mmr_reg.instance) { value = t[2]; break; }
            }
            ((uint32_t *)out)[i] = value;
        }
        return 0;
    case AMDGPU_INFO_DEV_INFO: {
        struct drm_amdgpu_info_device d = card->dev;
        d.virtual_address_alignment = d.gart_page_size = 65536; /* the pages of Ready's kernel */
        if (!d.pcie_gen) { d.pcie_gen = 3; d.pcie_num_lanes = 16; } /* the table lacks it for some; RADV looks at it to choose the memory */
        ANSWER(d);
    }
    case AMDGPU_INFO_MEMORY: {
        struct drm_amdgpu_memory_info m = card->mem;
        m.vram.usable_heap_size = m.vram.total_heap_size; m.vram.heap_usage = 0;
        m.gtt.usable_heap_size = m.gtt.total_heap_size; m.gtt.heap_usage = 0;
        memset(&m.cpu_accessible_vram, 0, sizeof(m.cpu_accessible_vram)); /* AMDSession.inc amd_info_policy() */
        ANSWER(m);
    }
    case AMDGPU_INFO_VRAM_GTT: {
        struct drm_amdgpu_info_vram_gtt m = {.vram_size = card->mem.vram.total_heap_size, .gtt_size = card->mem.gtt.total_heap_size};
        ANSWER(m);
    }
    case AMDGPU_INFO_VRAM_USAGE: case AMDGPU_INFO_GTT_USAGE: case AMDGPU_INFO_VIS_VRAM_USAGE: case AMDGPU_INFO_TIMESTAMP: ANSWER((uint64_t)0);
    case AMDGPU_INFO_VIDEO_CAPS: memset(out, 0, room); return 0;
    default: if (trace) printf("info %#x\n", q->query); return -LKL_EINVAL;
    }
}

static int submit(union drm_amdgpu_cs *cs)
{
    const uint64_t *chunks = (const uint64_t *)(uintptr_t)cs->in.chunks;
    ++seen.submissions;
    handles = NULL; handle_count = 0;
    for (uint32_t i = 0; i < cs->in.num_chunks; ++i) {
        const struct drm_amdgpu_cs_chunk *c = (const void *)(uintptr_t)chunks[i];
        if (c->chunk_id != AMDGPU_CHUNK_ID_BO_HANDLES) continue;
        const struct drm_amdgpu_bo_list_in *list = (const void *)(uintptr_t)c->chunk_data;
        handles = (const void *)(uintptr_t)list->bo_info_ptr; handle_count = list->bo_number;
    }
    for (uint32_t i = 0; i < cs->in.num_chunks; ++i) {
        const struct drm_amdgpu_cs_chunk *c = (const void *)(uintptr_t)chunks[i];
        if (c->chunk_id != AMDGPU_CHUNK_ID_IB) continue;
        const struct drm_amdgpu_cs_chunk_ib *ib = (const void *)(uintptr_t)c->chunk_data;
        if (ib->ip_type <= AMDGPU_HW_IP_COMPUTE) run(ib->va_start, ib->ib_bytes / 4, ib->ip_type == AMDGPU_HW_IP_COMPUTE, 0);
    }
    for (uint32_t i = 0; i < cs->in.num_chunks; ++i) {
        const struct drm_amdgpu_cs_chunk *c = (const void *)(uintptr_t)chunks[i];
        if (c->chunk_id != AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL) continue;
        const struct drm_amdgpu_cs_chunk_syncobj *s = (const void *)(uintptr_t)c->chunk_data;
        for (uint32_t j = 0; j < c->length_dw * 4 / sizeof(*s); ++j) points[s[j].handle % SYNCOBJS] = s[j].point;
    }
    cs->out.handle = ++fences;
    return 0;
}

static unsigned fail_signal_memory; /* refuse the next small invisible buffers: the driver must go on with the old place */
static int gem_create(union drm_amdgpu_gem_create *g)
{
    const uint64_t size = g->in.bo_size, domains = g->in.domains, flags = g->in.domain_flags;
    const bool small = size <= 4096 && (domains & AMDGPU_GEM_DOMAIN_VRAM) && (flags & AMDGPU_GEM_CREATE_NO_CPU_ACCESS);
    if (small && fail_signal_memory) { --fail_signal_memory; return -LKL_ENOMEM; }
    if (created + 1 >= OBJECTS) return -LKL_ENOMEM;
    struct object *o = &objects[++created];
    *o = (struct object){.size = (size + 0xffff) & ~0xffffull, .domains = domains, .flags = flags, .live = true};
    o->memory = mmap(NULL, o->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (o->memory == MAP_FAILED) { o->live = false; return -LKL_ENOMEM; }
    memset(o->memory, 0xa5, o->size < 65536 ? o->size : 65536); /* video memory is not zero when it is given */
    ++alive; signal_objects += small;
    memset(g, 0, sizeof(*g));
    g->out.handle = created;
    return 0;
}

static int request(unsigned nr, void *arg)
{
    if (nr >= DRM_COMMAND_BASE && nr < 0xa0) switch (nr - DRM_COMMAND_BASE) {
    case DRM_AMDGPU_GEM_CREATE: return gem_create(arg);
    case DRM_AMDGPU_GEM_MMAP: {
        union drm_amdgpu_gem_mmap *m = arg;
        const uint32_t handle = m->in.handle;
        m->out.addr_ptr = (uint64_t)handle << 40;
        return 0;
    }
    case DRM_AMDGPU_CTX: {
        union drm_amdgpu_ctx *c = arg;
        const uint32_t op = c->in.op;
        memset(c, 0, sizeof(*c));
        if (op == AMDGPU_CTX_OP_ALLOC_CTX) c->out.alloc.ctx_id = contexts++;
        return 0;
    }
    case DRM_AMDGPU_CS: return submit(arg);
    case DRM_AMDGPU_INFO: return info(arg);
    case DRM_AMDGPU_GEM_VA: {
        const struct drm_amdgpu_gem_va *v = arg;
        if (trace) printf("va op=%u handle=%u va=%#llx size=%#llx\n", v->operation, v->handle, (unsigned long long)v->va_address, (unsigned long long)v->map_size);
        if (v->va_address % 65536 || v->map_size % 65536) { FAIL("mapping not on a page"); return -LKL_EINVAL; }
        if (v->operation == AMDGPU_VA_OP_MAP && v->handle)
            for (unsigned i = 1; i <= created; ++i)
                if (objects[i].live && objects[i].va && i != v->handle && v->va_address < objects[i].va + objects[i].size && objects[i].va < v->va_address + v->map_size) {
                    FAIL("mapping over another"); return -LKL_EINVAL;
                }
        if ((v->operation == AMDGPU_VA_OP_MAP || v->operation == AMDGPU_VA_OP_REPLACE) && v->handle && v->handle <= created && !v->offset_in_bo &&
            !objects[v->handle].va) objects[v->handle].va = v->va_address;
        return 0;
    }
    case DRM_AMDGPU_WAIT_CS: case DRM_AMDGPU_WAIT_FENCES: case DRM_AMDGPU_GEM_WAIT_IDLE: memset(arg, 0, 8); return 0;
    case DRM_AMDGPU_BO_LIST: case DRM_AMDGPU_GEM_METADATA: case DRM_AMDGPU_GEM_OP: case DRM_AMDGPU_VM: case DRM_AMDGPU_SCHED: return 0;
    default: if (trace) printf("amdgpu request %#x\n", nr - DRM_COMMAND_BASE); return -LKL_EINVAL;
    }
    switch (nr) {
    case 0x00: { /* DRM_IOCTL_VERSION */
        struct { int major, minor, patch; uint64_t name_len; char *name; uint64_t date_len; char *date; uint64_t desc_len; char *desc; } *v = arg;
        v->major = 3; v->minor = 63; v->patch = 0;
        const uint64_t n = v->name ? (v->name_len < 6 ? v->name_len : 6) : 0;
        if (n) memcpy(v->name, "amdgpu", n);
        v->name_len = 6; v->date_len = 0; v->desc_len = 0;
        return 0;
    }
    case 0x09: { /* GEM_CLOSE */
        const uint32_t handle = *(uint32_t *)arg;
        if (!handle || handle > created || !objects[handle].live) return -LKL_EINVAL;
        munmap(objects[handle].memory, objects[handle].size);
        objects[handle].live = false; --alive;
        return 0;
    }
    case 0x0c: { /* GET_CAP: syncobj, timelines, prime */
        uint64_t *c = arg;
        c[1] = c[0] == 0x13 || c[0] == 0x14 ? 1 : c[0] == 0x5 ? 3 : 0;
        return 0;
    }
    case 0xbf: points[syncobjs % SYNCOBJS] = 0; *(uint32_t *)arg = syncobjs++; return 0; /* SYNCOBJ_CREATE */
    case 0xcb: case 0xcd: { /* SYNCOBJ_QUERY, SYNCOBJ_TIMELINE_SIGNAL */
        const struct { uint64_t handles, points; uint32_t count, flags; } *t = arg;
        const uint32_t *handle = (const void *)(uintptr_t)t->handles;
        uint64_t *point = (void *)(uintptr_t)t->points;
        for (uint32_t i = 0; i < t->count; ++i)
            if (nr == 0xcb) point[i] = points[handle[i] % SYNCOBJS]; else points[handle[i] % SYNCOBJS] = point[i];
        return 0;
    }
    case 0xc0: case 0xc3: case 0xc4: case 0xc5: case 0xca: case 0xcc: return 0;
    default: if (trace) printf("drm request %#x\n", nr); return -LKL_EINVAL;
    }
}
int rk_elf_ioctl(int fd, unsigned long number, void *arg)
{
    pthread_mutex_lock(&lock);
    const int rc = fd >= FIRST && fd < FIRST + FILES && files[fd - FIRST].node ? request((unsigned)(number & 0xff), arg) : -LKL_ENOTTY;
    pthread_mutex_unlock(&lock);
    return rc;
}
bool rk_elf_mmap(void *address, int fd, size_t length, int prot, int flags, int64_t offset, void **out)
{
    const uint64_t handle = (uint64_t)offset >> 40;
    if (!handle || handle > created) return false;
    struct object *o = &objects[handle];
    if (address || length > o->size) return false;
    if (in_vram(o)) FAIL("the CPU maps invisible video memory");
    o->mapped = true;
    /* A view of its own: the driver unmaps it, and the buffer stays. */
    mach_vm_address_t view = 0;
    vm_prot_t now, most;
    if (mach_vm_remap(mach_task_self(), &view, length, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (mach_vm_address_t)(uintptr_t)o->memory, FALSE, &now, &most,
                      VM_INHERIT_NONE)) return false;
    *out = (void *)(uintptr_t)view;
    return true;
}
void rk_elf_unmapped(void *address, size_t length) { (void)address; (void)length; }
int lkl_darwin_mmu_adopt(void *base, size_t length) { (void)base; (void)length; return -1; }
void lkl_darwin_mmu_disown(void *base, size_t length) { (void)base; (void)length; }
int ready_linux_gpu_emergency_release_v1(void) { return -1; }

/* --- the program ------------------------------------------------------------------------------------------------ */
static PFN_vkGetInstanceProcAddr get;
static VkInstance instance;
static VkDevice device;
static VkPhysicalDevice physical;
#define VK(name) ((PFN_##name)get(instance, #name))
#define OK(expression) do { const VkResult r__ = (expression); if (r__) { FAIL("%s = %d (line %d)", #expression, r__, __LINE__); } } while (0)

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties p;
    VK(vkGetPhysicalDeviceMemoryProperties)(physical, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i) if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    FAIL("no memory type");
    return 0;
}
static VkBuffer buffer; static VkImage image; static VkQueue queues[2]; static uint32_t families[2], queue_count;

static void barrier(VkCommandBuffer c, bool compute)
{
    /* What a game does between a pass and its reader; on GFX9 the flush of the colour and depth caches takes a signal. */
    const VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = compute ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
    VK(vkCmdPipelineBarrier)(c, compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    VK(vkCmdFillBuffer)(c, buffer, 0, 256, 7); /* the driver flushes before the next work */
}
static void image_barrier(VkCommandBuffer c, VkImageLayout from, VkImageLayout to)
{
    const VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .oldLayout = from, .newLayout = to, .image = image,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK(vkCmdPipelineBarrier)(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void begin(VkCommandBuffer c, bool secondary, VkCommandBufferUsageFlags usage)
{
    const VkCommandBufferInheritanceInfo inherit = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    const VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = usage, .pInheritanceInfo = secondary ? &inherit : NULL};
    OK(VK(vkBeginCommandBuffer)(c, &b));
}
static void submit_all(unsigned queue, uint32_t count, const VkCommandBuffer *c)
{
    const VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = count, .pCommandBuffers = c};
    OK(VK(vkQueueSubmit)(queues[queue], 1, &s, VK_NULL_HANDLE));
    OK(VK(vkQueueWaitIdle)(queues[queue]));
}
static VkCommandPool new_pool(unsigned queue)
{
    VkCommandPool pool = VK_NULL_HANDLE;
    const VkCommandPoolCreateInfo p = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                       .queueFamilyIndex = families[queue]};
    OK(VK(vkCreateCommandPool)(device, &p, NULL, &pool));
    return pool;
}
static void allocate(VkCommandPool pool, bool secondary, uint32_t count, VkCommandBuffer *out)
{
    const VkCommandBufferAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = secondary ? VK_COMMAND_BUFFER_LEVEL_SECONDARY : VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = count};
    OK(VK(vkAllocateCommandBuffers)(device, &a, out));
}

static bool make_device(void)
{
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "radv-offline", .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = ((PFN_vkCreateInstance)get(NULL, "vkCreateInstance"))(&ci, NULL, &instance);
    if (r) { FAIL("instance %d", r); return false; }
    uint32_t count = 1;
    r = VK(vkEnumeratePhysicalDevices)(instance, &count, &physical);
    if ((r && r != VK_INCOMPLETE) || !count) { FAIL("no card: %d, %u", r, count); return false; }
    VkPhysicalDeviceProperties p;
    VK(vkGetPhysicalDeviceProperties)(physical, &p);
    printf("CARD %s\n", p.deviceName);
    VkQueueFamilyProperties family[8]; count = 8;
    VK(vkGetPhysicalDeviceQueueFamilyProperties)(physical, &count, family);
    families[0] = families[1] = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        if (family[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { if (families[0] == UINT32_MAX) families[0] = i; }
        else if ((family[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && families[1] == UINT32_MAX) families[1] = i;
    }
    if (families[0] == UINT32_MAX) { FAIL("queues"); return false; }
    queue_count = families[1] == UINT32_MAX ? 1 : 2; /* Mesa gives GFX6 no compute queue here */
    const float priority = 1;
    const VkDeviceQueueCreateInfo q[2] = {{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = families[0], .queueCount = 1, .pQueuePriorities = &priority},
                                          {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = families[1], .queueCount = 1, .pQueuePriorities = &priority}};
    const VkDeviceCreateInfo d = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = queue_count, .pQueueCreateInfos = q};
    r = VK(vkCreateDevice)(physical, &d, NULL, &device);
    if (r) { FAIL("device %d", r); return false; }
    for (unsigned i = 0; i < queue_count; ++i) VK(vkGetDeviceQueue)(device, families[i], 0, &queues[i]);
    return true;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    trace = getenv("RADV_OFFLINE_TRACE") != NULL;
    if (argc != 4) { fprintf(stderr, "usage: radv-offline LIBVULKAN_RADEON.so CARD vram|gtt\n"); return 2; }
    for (size_t i = 0; i < num_amdgpu_devices; ++i) if (!strcasecmp(amdgpu_devices[i].name, argv[2])) card = &amdgpu_devices[i];
    if (!card) { fprintf(stderr, "no such card\n"); return 2; }
    const bool vram = !strcmp(argv[3], "vram");
    const char *options = getenv("RADV_PERFTEST");
    narrow = options && strstr(options, "ncl2");
    snprintf(pci_ids[0], sizeof(pci_ids[0]), "0x%04x\n", card->dev.device_id);
    snprintf(pci_ids[1], sizeof(pci_ids[1]), "0x%02x\n", card->dev.pci_rev);
    void *negotiate = NULL, *gipa = NULL, *gpdpa = NULL;
    if (linux_elf_vulkan_icd_open(argv[1], &negotiate, &gipa, &gpdpa) || !gipa) { fprintf(stderr, "the driver did not load\n"); return 2; }
    uint32_t version = 7;
    ((int (*)(uint32_t *))negotiate)(&version);
    get = (PFN_vkGetInstanceProcAddr)gipa;
    if (!make_device()) return 1;

    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    OK(VK(vkCreateBuffer)(device, &bi, NULL, &buffer));
    const VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {256, 256, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    OK(VK(vkCreateImage)(device, &ii, NULL, &image));
    VkMemoryRequirements need[2]; VkDeviceMemory memory[2];
    VK(vkGetBufferMemoryRequirements)(device, buffer, &need[0]);
    VK(vkGetImageMemoryRequirements)(device, image, &need[1]);
    for (unsigned i = 0; i < 2; ++i) {
        const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need[i].size, .memoryTypeIndex = memory_type(need[i].memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        OK(VK(vkAllocateMemory)(device, &ai, NULL, &memory[i]));
    }
    OK(VK(vkBindBufferMemory)(device, buffer, memory[0], 0));
    OK(VK(vkBindImageMemory)(device, image, memory[1], 0));

    for (unsigned q = 0; q < queue_count; ++q) { /* what the queues make the first time */
        VkCommandPool pool = new_pool(q);
        VkCommandBuffer c;
        allocate(pool, false, 1, &c);
        begin(c, false, 0); barrier(c, q == 1); OK(VK(vkEndCommandBuffer)(c));
        submit_all(q, 1, &c);
        VK(vkDestroyCommandPool)(device, pool, NULL);
    }
    memset(&seen, 0, sizeof(seen));
    const unsigned before = alive, before_signals = signal_objects;
    enum { MANY = 40, AGAIN = 5 };
    for (unsigned q = 0; q < queue_count; ++q) {
        const bool compute = q == 1;
        VkCommandPool pool = new_pool(q);
        VkCommandBuffer c[MANY], second[2];
        allocate(pool, false, MANY, c);
        allocate(pool, true, 2, second);
        for (unsigned again = 0; again < AGAIN; ++again) {
            for (unsigned i = 0; i < 2; ++i) {
                begin(second[i], true, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
                barrier(second[i], compute); barrier(second[i], compute);
                OK(VK(vkEndCommandBuffer)(second[i]));
            }
            for (unsigned i = 0; i < MANY; ++i) {
                begin(c[i], false, 0);
                if (!compute) image_barrier(c[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                for (unsigned n = 0; n < 1 + i % 7; ++n) barrier(c[i], compute);
                if (!compute) image_barrier(c[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                if (i % 5 == 0) VK(vkCmdExecuteCommands)(c[i], 2, second);
                if (i % 10 == 0) VK(vkCmdExecuteCommands)(c[i], 1, second); /* the same one twice in a buffer */
                barrier(c[i], compute);
                OK(VK(vkEndCommandBuffer)(c[i]));
            }
            submit_all(q, MANY, c);
            submit_all(q, MANY, c); /* again without recording: every signal starts from the last value of the time before */
            /* After the first time nothing new is taken for the signals: the buffers stay with their command buffer. */
            const unsigned graphics = card->hw_ip_gfx.hw_ip_version_major < 11 ? MANY + 2 : 0; /* GFX11 graphics counts on the chip */
            if (again && signal_objects != before_signals + (vram ? graphics + q * (MANY + 2) : 0))
                FAIL("signal buffers %u after recording %u times", signal_objects - before_signals, again + 1);
            if (again == 2) OK(VK(vkResetCommandPool)(device, pool, 0));
            if (again == 3) { VK(vkFreeCommandBuffers)(device, pool, MANY, c); allocate(pool, false, MANY, c); }
        }
        VK(vkDestroyCommandPool)(device, pool, NULL);
    }
    if (alive != before) FAIL("%d buffers left after the pools", (int)(alive - before));

    printf("SEEN submissions=%u streams=%u secondary=%u packets=%u writes=%u signals=%u signals_vram=%u waits=%u waits_vram=%u counters=%u counters_vram=%u signal_buffers=%u\n",
           seen.submissions, seen.streams, seen.secondary, seen.packets, seen.clears, seen.signals, seen.signals_vram, seen.waits, seen.waits_vram, seen.counters,
           seen.counters_vram, signal_objects - before_signals);
    const unsigned major = card->hw_ip_gfx.hw_ip_version_major;
    printf("L2 graphics whole=%u ordinary=%u compute whole=%u ordinary=%u\n", emptied[0].whole, emptied[0].ordinary, emptied[1].whole, emptied[1].ordinary);
    if (major == 9 && (!(narrow ? emptied[0].ordinary : emptied[0].whole) || (narrow ? emptied[0].whole : emptied[0].ordinary) || !emptied[1].whole || emptied[1].ordinary))
        FAIL("the L2 is not emptied as RADV_PERFTEST says");
    if (major == 9 && (!seen.signals || !seen.waits || !seen.counters)) FAIL("no signal was seen");
    if (vram && (seen.signals_vram != seen.signals || seen.waits_vram != seen.waits || seen.counters_vram != seen.counters)) FAIL("a signal is not in video memory");
    if (!vram && (seen.signals_vram || seen.waits_vram || signal_objects != before_signals)) FAIL("a signal is in video memory");

    if (vram) { /* No room in video memory: the driver goes on as before, with no error. */
        const unsigned signals = seen.signals, in = seen.signals_vram, counters = seen.counters_vram;
        fail_signal_memory = 100;
        VkCommandPool pool = new_pool(0);
        VkCommandBuffer c[3];
        allocate(pool, false, 3, c);
        for (unsigned i = 0; i < 3; ++i) { begin(c[i], false, 0); barrier(c[i], false); barrier(c[i], false); OK(VK(vkEndCommandBuffer)(c[i])); }
        submit_all(0, 3, c);
        if (major < 11 && fail_signal_memory == 100) FAIL("no signal buffer was asked for");
        if (seen.signals_vram != in || seen.counters_vram != counters || (major == 9 && seen.signals == signals)) FAIL("without video memory the signals did not go back to the upload buffer");
        fail_signal_memory = 0;
        /* With room again, the same command buffers take it. */
        for (unsigned i = 0; i < 3; ++i) { begin(c[i], false, 0); barrier(c[i], false); OK(VK(vkEndCommandBuffer)(c[i])); }
        submit_all(0, 3, c);
        if (major == 9 && seen.signals_vram == in) FAIL("the signals did not return to video memory");
        VK(vkDestroyCommandPool)(device, pool, NULL);
        if (alive != before) FAIL("%d buffers left after the refusals", (int)(alive - before));
    }
    VK(vkDestroyImage)(device, image, NULL);
    VK(vkDestroyBuffer)(device, buffer, NULL);
    for (unsigned i = 0; i < 2; ++i) VK(vkFreeMemory)(device, memory[i], NULL);
    VK(vkDestroyDevice)(device, NULL);
    VK(vkDestroyInstance)(instance, NULL);
    if (alive) FAIL("%u buffers left at the end", alive);
    printf("RADV_OFFLINE card=%s expected=%s unmet=%u failures=%u\n", argv[2], argv[3], seen.unmet, failures);
    return failures != 0;
}
