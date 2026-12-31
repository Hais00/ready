// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
// See ReadyDeviceAccess.h. Darwin arm64 only.
#include "ReadyDeviceAccess.h"

#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* LKL's user window: Linux user mappings, RAM pages and BAR aliases alike.
 * Device pages are learned from their first alignment fault (only Device
 * memory takes alignment faults), at Linux page granularity. */
#define WINDOW_BASE UINT64_C(0x7000000000)
#define WINDOW_SHIFT 31
#define LINUX_PAGE_SHIFT 16
static uint8_t device_pages[1u << (WINDOW_SHIFT - LINUX_PAGE_SHIFT)];

static bool enabled, patching, statistics;
static unsigned zva_shift; /* log2 of the DC ZVA block in bytes */
static _Atomic uint64_t stat_faults, stat_emulated, stat_unsupported, stat_device_pages;
static _Atomic uint32_t stat_patched, stat_rej_macho, stat_rej_sp, stat_rej_scratch, stat_rej_pool,
    stat_rej_alias, stat_rej_known;
static os_unfair_lock patch_lock = OS_UNFAIR_LOCK_INIT;

/* ------------------------------------------------------------ decoding */
typedef enum { ACC_SINGLE, ACC_PAIR, ACC_ZVA } acc_kind;
typedef enum { MODE_OFFSET, MODE_PRE, MODE_POST, MODE_REG } addr_mode;
typedef struct {
    acc_kind kind;
    bool load, simd, sign, dest32;
    bool ordered;          /* acquire/release (RCpc, LDAR/STLR): keep it with a barrier */
    unsigned esize, rt, rt2, rn, rm, option, shift;
    addr_mode mode;
    int64_t imm;
} dev_access;

static unsigned log2u(unsigned v) { unsigned r = 0; while ((1u << r) < v) ++r; return r; }

static bool decode(uint32_t insn, dev_access *a)
{
    memset(a, 0, sizeof(*a));
    if ((insn & 0xFFFFFFE0u) == 0xD50B7420u) {                 /* DC ZVA, Xt */
        a->kind = ACC_ZVA;
        a->rt = a->rn = insn & 31;
        a->esize = 1u << zva_shift;
        return true;
    }
    /* Ordered single accesses, base register only or with an unscaled
     * offset. Emulated translators use them for every guest access on a
     * strongly ordered guest (x86 TSO under FEX), so device memory sees them. */
    if ((insn & 0x3F200C00u) == 0x19000000u) {                 /* STLUR/LDAPUR/LDAPURS (FEAT_LRCPC2) */
        const unsigned size = insn >> 30, opc = (insn >> 22) & 3;
        int imm9 = (int)((insn >> 12) & 0x1FF);
        if (imm9 & 0x100) imm9 -= 0x200;
        a->kind = ACC_SINGLE; a->ordered = true; a->mode = MODE_OFFSET; a->imm = imm9;
        a->rt = insn & 31; a->rn = (insn >> 5) & 31; a->esize = 1u << size;
        switch (opc) {
        case 0: break;                                          /* STLUR{B,H,,} */
        case 1: a->load = true; a->dest32 = size < 3; break;    /* LDAPUR{B,H,,} */
        case 2: if (size == 3) return false;                    /* LDAPURS{B,H,W} to Xt */
                a->load = true; a->sign = true; break;
        default: if (size >= 2) return false;                   /* LDAPURS{B,H} to Wt */
                 a->load = true; a->sign = true; a->dest32 = true; break;
        }
        return true;
    }
    if ((insn & 0x3FFFFC00u) == 0x38BFC000u ||                 /* LDAPR{B,H,,} (FEAT_LRCPC) */
        (insn & 0x3FFF7C00u) == 0x08DF7C00u ||                 /* LDAR, LDLAR */
        (insn & 0x3FFF7C00u) == 0x089F7C00u) {                 /* STLR, STLLR */
        a->kind = ACC_SINGLE; a->ordered = true; a->mode = MODE_OFFSET;
        a->rt = insn & 31; a->rn = (insn >> 5) & 31; a->esize = 1u << (insn >> 30);
        a->load = (insn & 0x3FFFFC00u) == 0x38BFC000u || ((insn >> 22) & 1);
        a->dest32 = a->load && a->esize < 8;
        return true;
    }
    if ((insn & 0x3A000000u) == 0x28000000u) {                 /* load/store pair */
        const unsigned opc = insn >> 30, v = (insn >> 26) & 1, mode = (insn >> 23) & 3, l = (insn >> 22) & 1;
        int imm7 = (int)((insn >> 15) & 0x7F);
        if (imm7 & 0x40) imm7 -= 0x80;
        a->kind = ACC_PAIR; a->load = l; a->simd = v;
        a->rt = insn & 31; a->rn = (insn >> 5) & 31; a->rt2 = (insn >> 10) & 31;
        if (v) { if (opc == 3) return false; a->esize = 4u << opc; }
        else if (opc == 0) { a->esize = 4; a->dest32 = true; }
        else if (opc == 2) a->esize = 8;
        else if (opc == 1 && l) { a->esize = 4; a->sign = true; }  /* LDPSW */
        else return false;                                      /* STGP */
        a->imm = (int64_t)imm7 * a->esize;
        a->mode = mode == 1 ? MODE_POST : mode == 3 ? MODE_PRE : MODE_OFFSET;
        return true;
    }
    if ((insn & 0x3A000000u) == 0x38000000u) {                 /* load/store register */
        const unsigned size = insn >> 30, v = (insn >> 26) & 1, opc = (insn >> 22) & 3;
        a->kind = ACC_SINGLE; a->simd = v; a->rt = insn & 31; a->rn = (insn >> 5) & 31;
        bool uimm = false;
        if (insn & (1u << 24)) { uimm = true; a->mode = MODE_OFFSET; }
        else if (!((insn >> 21) & 1)) {
            int imm9 = (int)((insn >> 12) & 0x1FF);
            if (imm9 & 0x100) imm9 -= 0x200;
            a->imm = imm9;
            const unsigned kind = (insn >> 10) & 3;
            if (kind == 0) a->mode = MODE_OFFSET;
            else if (kind == 1) a->mode = MODE_POST;
            else if (kind == 3) a->mode = MODE_PRE;
            else return false;                                  /* unprivileged */
        } else {
            if (((insn >> 10) & 3) != 2) return false;          /* atomics etc. */
            a->mode = MODE_REG; a->rm = (insn >> 16) & 31; a->option = (insn >> 13) & 7;
            a->shift = (insn >> 12) & 1;
            if (!(a->option & 2)) return false;
        }
        if (v) {
            a->load = opc & 1;
            if (opc & 2) { if (size) return false; a->esize = 16; }
            else a->esize = 1u << size;
        } else switch (opc) {
            case 0: a->esize = 1u << size; break;
            case 1: a->load = true; a->esize = 1u << size; a->dest32 = size < 3; break;
            case 2: if (size == 3) return false;                /* PRFM */
                    a->load = true; a->sign = true; a->esize = 1u << size; break;
            default: if (size >= 2) return false;
                     a->load = true; a->sign = true; a->dest32 = true; a->esize = 1u << size; break;
        }
        if (uimm) a->imm = (int64_t)((insn >> 10) & 0xFFF) * a->esize;
        if (a->mode == MODE_REG) a->shift = a->shift ? log2u(a->esize) : 0;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------ registers */
static uint64_t get_x(ucontext_t *uc, unsigned r)
{
    if (r == 31) return 0;
    if (r == 29) return uc->uc_mcontext->__ss.__fp;
    if (r == 30) return uc->uc_mcontext->__ss.__lr;
    return uc->uc_mcontext->__ss.__x[r];
}
static void set_x(ucontext_t *uc, unsigned r, uint64_t v)
{
    if (r == 31) return;
    if (r == 29) uc->uc_mcontext->__ss.__fp = v;
    else if (r == 30) uc->uc_mcontext->__ss.__lr = v;
    else uc->uc_mcontext->__ss.__x[r] = v;
}
static uint64_t get_base(ucontext_t *uc, unsigned r) { return r == 31 ? uc->uc_mcontext->__ss.__sp : get_x(uc, r); }
static void set_base(ucontext_t *uc, unsigned r, uint64_t v)
{
    if (r == 31) uc->uc_mcontext->__ss.__sp = v; else set_x(uc, r, v);
}

static uint64_t address_of(ucontext_t *uc, const dev_access *a)
{
    if (a->kind == ACC_ZVA) return get_x(uc, a->rt) & ~((UINT64_C(1) << zva_shift) - 1);
    const uint64_t base = get_base(uc, a->rn);
    switch (a->mode) {
    case MODE_POST: return base;
    case MODE_REG: {
        uint64_t m = get_x(uc, a->rm);
        switch (a->option) {
        case 2: m = (uint32_t)m; break;
        case 6: m = (uint64_t)(int64_t)(int32_t)m; break;
        default: break;
        }
        return base + (m << a->shift);
    }
    default: return base + (uint64_t)a->imm;
    }
}

/* Device memory accepts accesses aligned to their own size. */
static void device_write(uintptr_t at, const uint8_t *src, size_t n)
{
    while (n) {
        if (!(at & 7) && n >= 8) { uint64_t v; memcpy(&v, src, 8); *(volatile uint64_t *)at = v; at += 8; src += 8; n -= 8; }
        else if (!(at & 3) && n >= 4) { uint32_t v; memcpy(&v, src, 4); *(volatile uint32_t *)at = v; at += 4; src += 4; n -= 4; }
        else if (!(at & 1) && n >= 2) { uint16_t v; memcpy(&v, src, 2); *(volatile uint16_t *)at = v; at += 2; src += 2; n -= 2; }
        else { *(volatile uint8_t *)at = *src; at += 1; src += 1; n -= 1; }
    }
}
static void device_read(uint8_t *dst, uintptr_t at, size_t n)
{
    while (n) {
        if (!(at & 7) && n >= 8) { uint64_t v = *(volatile uint64_t *)at; memcpy(dst, &v, 8); at += 8; dst += 8; n -= 8; }
        else if (!(at & 3) && n >= 4) { uint32_t v = *(volatile uint32_t *)at; memcpy(dst, &v, 4); at += 4; dst += 4; n -= 4; }
        else if (!(at & 1) && n >= 2) { uint16_t v = *(volatile uint16_t *)at; memcpy(dst, &v, 2); at += 2; dst += 2; n -= 2; }
        else { *dst = *(volatile uint8_t *)at; at += 1; dst += 1; n -= 1; }
    }
}

static void element(ucontext_t *uc, const dev_access *a, unsigned reg, uintptr_t at)
{
    uint8_t bytes[16] = {0};
    if (!a->load) {
        if (a->simd) memcpy(bytes, &uc->uc_mcontext->__ns.__v[reg], a->esize);
        else { const uint64_t v = get_x(uc, reg); memcpy(bytes, &v, a->esize); }
        device_write(at, bytes, a->esize);
        return;
    }
    device_read(bytes, at, a->esize);
    if (a->simd) {
        __uint128_t v = 0;
        memcpy(&v, bytes, a->esize);
        uc->uc_mcontext->__ns.__v[reg] = v;
        return;
    }
    uint64_t v = 0;
    memcpy(&v, bytes, a->esize);
    if (a->sign && a->esize < 8) {
        const unsigned bits = a->esize * 8;
        v = (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
    }
    if (a->dest32) v &= UINT64_C(0xFFFFFFFF);
    set_x(uc, reg, v);
}

static void emulate(ucontext_t *uc, const dev_access *a, uintptr_t at)
{
    if (a->kind == ACC_ZVA) {
        for (uintptr_t p = at; p < at + a->esize; p += 8) *(volatile uint64_t *)p = 0;
    } else {
        if (a->ordered && !a->load) __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* release */
        element(uc, a, a->rt, at);
        if (a->kind == ACC_PAIR) element(uc, a, a->rt2, at + a->esize);
        if (a->ordered && a->load) __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* acquire */
        if (a->mode == MODE_PRE || a->mode == MODE_POST)
            set_base(uc, a->rn, get_base(uc, a->rn) + (uint64_t)a->imm);
    }
    uc->uc_mcontext->__ss.__pc += 4;
}

/* ------------------------------------------------------------ trampolines */
typedef struct { uintptr_t exec; uint8_t *write; size_t size, used; } pool;
static pool pools[256];
static unsigned pool_count;
#define POOL_BYTES (1u << 20)
#define BRANCH_REACH (UINT64_C(120) << 20)

static bool in_pool(uintptr_t pc)
{
    for (unsigned i = 0; i < pool_count; ++i)
        if (pc >= pools[i].exec && pc < pools[i].exec + pools[i].size) return true;
    return false;
}

/* A writable alias of executable memory: the code stays executable while it
 * is rewritten (no window where another thread could fault on it). */
static uint8_t *writable_alias(uintptr_t address, size_t size)
{
    mach_vm_address_t alias = 0;
    vm_prot_t cur = 0, max = 0;
    if (mach_vm_remap(mach_task_self(), &alias, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), address, FALSE,
                      &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) return NULL;
    if (mach_vm_protect(mach_task_self(), alias, size, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_SUCCESS) {
        mach_vm_deallocate(mach_task_self(), alias, size);
        return NULL;
    }
    return (uint8_t *)(uintptr_t)alias;
}

static pool *pool_near(uintptr_t pc, size_t need)
{
    for (unsigned i = 0; i < pool_count; ++i) {
        const uintptr_t start = pools[i].exec;
        const uint64_t distance = start > pc ? start - pc : pc - start;
        if (distance < BRANCH_REACH && pools[i].used + need <= pools[i].size) return &pools[i];
    }
    if (pool_count == sizeof(pools) / sizeof(pools[0])) return NULL;
    const uintptr_t anchor = pc & ~(uintptr_t)(POOL_BYTES - 1);
    for (int step = 1; step <= 28; ++step) {
        for (int sign = -1; sign <= 1; sign += 2) {
            mach_vm_address_t at = anchor + (uintptr_t)((int64_t)sign * step * (4 << 20));
            if (mach_vm_allocate(mach_task_self(), &at, POOL_BYTES, VM_FLAGS_FIXED) != KERN_SUCCESS) continue;
            uint8_t *write = writable_alias(at, POOL_BYTES);
            if (!write || mach_vm_protect(mach_task_self(), at, POOL_BYTES, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) !=
                              KERN_SUCCESS) {
                if (write) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)write, POOL_BYTES);
                mach_vm_deallocate(mach_task_self(), at, POOL_BYTES);
                continue;
            }
            pools[pool_count] = (pool){(uintptr_t)at, write, POOL_BYTES, 0};
            return &pools[pool_count++];
        }
    }
    return NULL;
}

typedef struct { uint32_t *w; uintptr_t x; unsigned n; } emitter;
static void put(emitter *e, uint32_t v) { e->w[e->n++] = v; }
static int32_t rel(const emitter *e, unsigned from, uintptr_t target) { return (int32_t)(((int64_t)target - (int64_t)(e->x + 4u * from)) / 4); }

/* A64 encodings (64-bit forms unless noted). */
static uint32_t i_add_imm(unsigned d, unsigned n, unsigned imm, bool lsl12) { return 0x91000000u | (lsl12 ? 1u << 22 : 0) | (imm << 10) | (n << 5) | d; }
static uint32_t i_sub_imm(unsigned d, unsigned n, unsigned imm, bool lsl12) { return 0xD1000000u | (lsl12 ? 1u << 22 : 0) | (imm << 10) | (n << 5) | d; }
static uint32_t i_add_reg(unsigned d, unsigned n, unsigned m) { return 0x8B000000u | (m << 16) | (n << 5) | d; }
static uint32_t i_sub_reg(unsigned d, unsigned n, unsigned m) { return 0xCB000000u | (m << 16) | (n << 5) | d; }
static uint32_t i_add_ext(unsigned d, unsigned n, unsigned m, unsigned option, unsigned amount) { return 0x8B200000u | (m << 16) | (option << 13) | (amount << 10) | (n << 5) | d; }
static uint32_t i_mov(unsigned d, unsigned m) { return 0xAA0003E0u | (m << 16) | d; }
static uint32_t i_movz(unsigned d, unsigned imm16, unsigned hw) { return 0xD2800000u | (hw << 21) | (imm16 << 5) | d; }
static uint32_t i_movk(unsigned d, unsigned imm16, unsigned hw) { return 0xF2800000u | (hw << 21) | (imm16 << 5) | d; }
static uint32_t i_lsr(unsigned d, unsigned n, unsigned s) { return 0xD340FC00u | (s << 16) | (n << 5) | d; }
static uint32_t i_lsl(unsigned d, unsigned n, unsigned s) { return 0xD3400000u | (((64 - s) & 63) << 16) | ((63 - s) << 10) | (n << 5) | d; }
static uint32_t i_orr_lsl(unsigned d, unsigned n, unsigned m, unsigned s) { return 0xAA000000u | (m << 16) | (s << 10) | (n << 5) | d; }
static uint32_t i_ldrb_reg(unsigned t, unsigned n, unsigned m) { return 0x38606800u | (m << 16) | (n << 5) | t; }
static uint32_t i_strb_post1(unsigned t, unsigned n) { return 0x38001400u | (n << 5) | t; }
static uint32_t i_ldrb_post1(unsigned t, unsigned n) { return 0x38401400u | (n << 5) | t; }
static uint32_t i_strx_post8(unsigned t, unsigned n) { return 0xF8008400u | (n << 5) | t; }
static uint32_t i_ldr_lit(unsigned t, int32_t words) { return 0x58000000u | (((uint32_t)words & 0x7FFFF) << 5) | t; }
static uint32_t i_cbz_w(unsigned t, int32_t words) { return 0x34000000u | (((uint32_t)words & 0x7FFFF) << 5) | t; }
static uint32_t i_cbnz_x(unsigned t, int32_t words) { return 0xB5000000u | (((uint32_t)words & 0x7FFFF) << 5) | t; }
static uint32_t i_tbnz(unsigned t, unsigned bit, int32_t words) { return 0x37000000u | ((bit & 31) << 19) | (((uint32_t)words & 0x3FFF) << 5) | t; }
static uint32_t i_b(int32_t words) { return 0x14000000u | ((uint32_t)words & 0x3FFFFFF); }
static uint32_t i_fmov_x_d(unsigned d, unsigned n) { return 0x9E660000u | (n << 5) | d; }
static uint32_t i_fmov_d_x(unsigned d, unsigned n) { return 0x9E670000u | (n << 5) | d; }
static uint32_t i_fmov_s_w(unsigned d, unsigned n) { return 0x1E270000u | (n << 5) | d; }
static uint32_t i_umov_d1(unsigned d, unsigned n) { return 0x4E183C00u | (n << 5) | d; }
static uint32_t i_ins_d1(unsigned d, unsigned n) { return 0x4E181C00u | (n << 5) | d; }
static uint32_t i_mov_w(unsigned d, unsigned m) { return 0x2A0003E0u | (m << 16) | d; }

/* d = n + imm (d may equal n), using t as temporary for large values. */
static void emit_add_imm(emitter *e, unsigned d, unsigned n, int64_t imm, unsigned t)
{
    const uint64_t mag = imm < 0 ? (uint64_t)-imm : (uint64_t)imm;
    if (mag < 4096) { put(e, imm < 0 ? i_sub_imm(d, n, (unsigned)mag, false) : i_add_imm(d, n, (unsigned)mag, false)); return; }
    if (!(mag & 0xFFF) && mag < (UINT64_C(1) << 24)) {
        put(e, imm < 0 ? i_sub_imm(d, n, (unsigned)(mag >> 12), true) : i_add_imm(d, n, (unsigned)(mag >> 12), true));
        return;
    }
    put(e, i_movz(t, (unsigned)(mag & 0xFFFF), 0));
    if (mag >> 16) put(e, i_movk(t, (unsigned)((mag >> 16) & 0xFFFF), 1));
    put(e, imm < 0 ? i_sub_reg(d, n, t) : i_add_reg(d, n, t));
}

static void emit_push(emitter *e, unsigned s0, unsigned s1, unsigned s2)
{
    put(e, 0xA9BE0000u | (s1 << 10) | (31 << 5) | s0);           /* stp s0, s1, [sp, #-32]! */
    put(e, 0xF9000BE0u | s2);                                     /* str s2, [sp, #16] */
}
static void emit_pop(emitter *e, unsigned s0, unsigned s1, unsigned s2)
{
    put(e, 0xF9400BE0u | s2);                                     /* ldr s2, [sp, #16] */
    put(e, 0xA8C20000u | (s1 << 10) | (31 << 5) | s0);           /* ldp s0, s1, [sp], #32 */
}

/* Device-safe slow path for one element; s0 walks the address. */
static void emit_element(emitter *e, const dev_access *a, unsigned reg, unsigned s0, unsigned s1, unsigned s2)
{
    const unsigned chunks = a->esize > 8 ? 2 : 1, chunk = a->esize > 8 ? 8 : a->esize;
    for (unsigned c = 0; c < chunks; ++c) {
        if (!a->load) {
            if (a->simd) put(e, c == 0 ? i_fmov_x_d(s1, reg) : i_umov_d1(s1, reg));
            else put(e, reg == 31 ? i_movz(s1, 0, 0) : i_mov(s1, reg));
            for (unsigned b = 0; b < chunk; ++b) {
                put(e, i_strb_post1(s1, s0));
                if (b + 1 < chunk) put(e, i_lsr(s1, s1, 8));
            }
        } else {
            put(e, i_movz(s1, 0, 0));
            for (unsigned b = 0; b < chunk; ++b) {
                put(e, i_ldrb_post1(s2, s0));
                put(e, i_orr_lsl(s1, s1, s2, 8 * b));
            }
            if (a->simd) {
                if (c == 1) put(e, i_ins_d1(reg, s1));
                else if (a->esize >= 8) put(e, i_fmov_d_x(reg, s1));
                else put(e, i_fmov_s_w(reg, s1));
            } else if (reg != 31) {
                if (a->sign && a->esize < 8) {
                    const uint32_t sx64[] = {0, 0x93401C00u, 0x93403C00u, 0, 0x93407C00u};
                    const uint32_t sx32[] = {0, 0x13001C00u, 0x13003C00u};
                    put(e, (a->dest32 ? sx32[a->esize] : sx64[a->esize]) | (s1 << 5) | s1);
                }
                put(e, a->dest32 ? i_mov_w(reg, s1) : i_mov(reg, s1));
            }
        }
    }
}

typedef enum { PATCH_OK, PATCH_MACHO, PATCH_SP, PATCH_SCRATCH, PATCH_POOL, PATCH_ALIAS } patch_result;

static patch_result patch_site(uint32_t *site, uint32_t insn, const dev_access *a)
{
    Dl_info info;
    if (dladdr(site, &info) && info.dli_fname) return PATCH_MACHO;    /* signed Mach-O text */
    if (a->kind != ACC_ZVA && a->rn == 31) return PATCH_SP;            /* stack: never device */
    if (a->load && (a->mode == MODE_PRE || a->mode == MODE_POST) &&
        !a->simd && (a->rt == a->rn || (a->kind == ACC_PAIR && a->rt2 == a->rn))) return PATCH_SCRATCH;
    unsigned scratch[3], found = 0;
    for (unsigned r = 9; r <= 17 && found < 3; ++r) {
        if (r == a->rn || (a->mode == MODE_REG && r == a->rm)) continue;
        if (!a->simd && (r == a->rt || (a->kind == ACC_PAIR && r == a->rt2))) continue;
        if (a->kind == ACC_ZVA && r == a->rt) continue;
        scratch[found++] = r;
    }
    if (found < 3) return PATCH_SCRATCH;
    const unsigned s0 = scratch[0], s1 = scratch[1], s2 = scratch[2];

    uint32_t buffer[160];
    emitter e = {buffer, 0, 0};
    pool *p = pool_near((uintptr_t)site, sizeof(buffer));
    if (!p) return PATCH_POOL;
    e.x = p->exec + p->used;
    e.w = (uint32_t *)(p->write + p->used);

    emit_push(&e, s0, s1, s2);
    if (a->kind == ACC_ZVA) { put(&e, i_lsr(s0, a->rt, zva_shift)); put(&e, i_lsl(s0, s0, zva_shift)); }
    else if (a->mode == MODE_POST) put(&e, i_mov(s0, a->rn));
    else if (a->mode == MODE_REG) put(&e, i_add_ext(s0, a->rn, a->rm, a->option, a->shift));
    else emit_add_imm(&e, s0, a->rn, a->imm, s2);
    /* RAM or BAR: window, then the learned device-page map (flags untouched). */
    const unsigned lit_window = e.n; put(&e, 0);
    put(&e, i_sub_reg(s1, s0, s1));
    put(&e, i_lsr(s2, s1, WINDOW_SHIFT));
    const unsigned to_ram1 = e.n; put(&e, 0);
    put(&e, i_lsr(s2, s1, LINUX_PAGE_SHIFT));
    const unsigned lit_map = e.n; put(&e, 0);
    put(&e, i_ldrb_reg(s1, s1, s2));
    const unsigned to_ram2 = e.n; put(&e, 0);
    /* Device: aligned accesses run as they are (DC ZVA never does). */
    unsigned align_checks[4], checks = 0;
    if (a->kind != ACC_ZVA) {
        for (unsigned bit = 0; bit < log2u(a->esize); ++bit) { align_checks[checks++] = e.n; put(&e, 0); }
        emit_pop(&e, s0, s1, s2);
        put(&e, insn);
        put(&e, i_b(rel(&e, e.n, (uintptr_t)(site + 1))));
    }
    const unsigned slow = e.n;
    if (a->kind == ACC_ZVA) {
        for (unsigned i = 0; i < (1u << zva_shift) / 8; ++i) put(&e, i_strx_post8(31, s0));
    } else {
        if (a->ordered && !a->load) put(&e, 0xD5033BBFu);                /* dmb ish: release */
        emit_element(&e, a, a->rt, s0, s1, s2);
        if (a->kind == ACC_PAIR) emit_element(&e, a, a->rt2, s0, s1, s2);
        if (a->ordered && a->load) put(&e, 0xD5033BBFu);                 /* dmb ish: acquire */
        if (a->mode == MODE_PRE || a->mode == MODE_POST) emit_add_imm(&e, a->rn, a->rn, a->imm, s2);
    }
    emit_pop(&e, s0, s1, s2);
    put(&e, i_b(rel(&e, e.n, (uintptr_t)(site + 1))));
    const unsigned ram = e.n;
    emit_pop(&e, s0, s1, s2);
    put(&e, insn);
    put(&e, i_b(rel(&e, e.n, (uintptr_t)(site + 1))));
    if (e.n & 1) put(&e, 0xD503201Fu);                                /* nop: 8-byte literals */
    const unsigned literals = e.n;
    put(&e, (uint32_t)WINDOW_BASE); put(&e, (uint32_t)(WINDOW_BASE >> 32));
    put(&e, (uint32_t)(uintptr_t)device_pages); put(&e, (uint32_t)((uintptr_t)device_pages >> 32));
    if (e.n * 4 > sizeof(buffer)) abort();

    e.w[lit_window] = i_ldr_lit(s1, (int32_t)(literals - lit_window));
    e.w[lit_map] = i_ldr_lit(s1, (int32_t)(literals + 2 - lit_map));
    e.w[to_ram1] = i_cbnz_x(s2, (int32_t)(ram - to_ram1));
    e.w[to_ram2] = i_cbz_w(s1, (int32_t)(ram - to_ram2));
    for (unsigned i = 0; i < checks; ++i) e.w[align_checks[i]] = i_tbnz(s0, i, (int32_t)(slow - align_checks[i]));

    const uintptr_t trampoline = e.x;
    p->used += (e.n * 4 + 15) & ~(size_t)15;
    sys_icache_invalidate((void *)trampoline, e.n * 4);

    /* Point the site at the trampoline through an alias of its page. */
    const uintptr_t page = (uintptr_t)site & ~(uintptr_t)(vm_page_size - 1);
    uint8_t *alias = writable_alias(page, vm_page_size);
    if (!alias) return PATCH_ALIAS;
    const int64_t words = ((int64_t)trampoline - (int64_t)(uintptr_t)site) / 4;
    *(volatile uint32_t *)(alias + ((uintptr_t)site - page)) = i_b((int32_t)words);
    mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)alias, vm_page_size);
    sys_icache_invalidate(site, 4);
    return PATCH_OK;
}

/* Sites already handled (patched or refused), so each is tried once. */
#define SITE_SLOTS 65536u
static uintptr_t known_sites[SITE_SLOTS];
static bool site_seen(uintptr_t pc)
{
    uint32_t slot = (uint32_t)((pc >> 2) * 2654435761u) % SITE_SLOTS;
    for (uint32_t probe = 0; probe < SITE_SLOTS; ++probe, slot = (slot + 1) % SITE_SLOTS) {
        if (known_sites[slot] == pc) return true;
        if (!known_sites[slot]) { known_sites[slot] = pc; return false; }
    }
    return true;
}

/* ------------------------------------------------------------ entry */
static void report_unsupported(uintptr_t pc, uint32_t insn)
{
    static _Atomic unsigned logged;
    if (atomic_fetch_add(&logged, 1) >= 16) return;
    Dl_info info = {0};
    (void)dladdr((void *)pc, &info);
    fprintf(stderr, "READY_DEVACCESS unsupported pc=0x%lx insn=%08x image=%s\n", (unsigned long)pc, insn,
            info.dli_fname ? info.dli_fname : "(not Mach-O)");
}

bool ready_device_access_fault(siginfo_t *info, ucontext_t *uc)
{
    (void)info;
    if (!enabled || !uc) return false;
    const uint32_t esr = uc->uc_mcontext->__es.__esr;
    const unsigned ec = esr >> 26, dfsc = esr & 0x3F;
    if ((ec != 0x24 && ec != 0x25) || dfsc != 0x21) return false;     /* data abort, alignment fault */
    atomic_fetch_add(&stat_faults, 1);
    const uintptr_t pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    const uint32_t insn = *(const uint32_t *)pc;
    dev_access a;
    if (!decode(insn, &a)) { atomic_fetch_add(&stat_unsupported, 1); report_unsupported(pc, insn); return false; }
    const uintptr_t at = (uintptr_t)address_of(uc, &a);
    const uint64_t far = uc->uc_mcontext->__es.__far;
    /* Ordered accesses (acquire/release) take alignment faults on any memory
     * when unaligned: there they belong to whoever issued them (FEX handles
     * its own, rewriting the access). Only those on Linux's mappings, where
     * device memory lives, are completed here. */
    if (a.ordered && ((far - WINDOW_BASE) >> WINDOW_SHIFT) != 0) return false;
    if (((far - WINDOW_BASE) >> WINDOW_SHIFT) == 0) {
        uint8_t *mark = &device_pages[(far - WINDOW_BASE) >> LINUX_PAGE_SHIFT];
        if (!*mark) { *mark = 1; atomic_fetch_add(&stat_device_pages, 1); }
    }
    emulate(uc, &a, at);
    atomic_fetch_add(&stat_emulated, 1);
    if (patching) {
        os_unfair_lock_lock(&patch_lock);
        if (!in_pool(pc) && !site_seen(pc)) {
            switch (patch_site((uint32_t *)pc, insn, &a)) {
            case PATCH_OK: atomic_fetch_add(&stat_patched, 1); break;
            case PATCH_MACHO: atomic_fetch_add(&stat_rej_macho, 1); break;
            case PATCH_SP: atomic_fetch_add(&stat_rej_sp, 1); break;
            case PATCH_SCRATCH: atomic_fetch_add(&stat_rej_scratch, 1); break;
            case PATCH_POOL: atomic_fetch_add(&stat_rej_pool, 1); break;
            case PATCH_ALIAS: atomic_fetch_add(&stat_rej_alias, 1); break;
            }
        }
        os_unfair_lock_unlock(&patch_lock);
    }
    return true;
}

void ready_device_access_report(const char *when)
{
    if (!enabled) return;
    fprintf(stderr, "READY_DEVACCESS %s faults=%llu emulated=%llu unsupported=%llu device_pages=%llu "
            "patched_sites=%u refused: macho=%u sp=%u scratch=%u pool=%u alias=%u pools=%u\n", when,
            (unsigned long long)atomic_load(&stat_faults), (unsigned long long)atomic_load(&stat_emulated),
            (unsigned long long)atomic_load(&stat_unsupported), (unsigned long long)atomic_load(&stat_device_pages),
            atomic_load(&stat_patched), atomic_load(&stat_rej_macho), atomic_load(&stat_rej_sp),
            atomic_load(&stat_rej_scratch), atomic_load(&stat_rej_pool), atomic_load(&stat_rej_alias), pool_count);
}

void ready_device_access_init(void)
{
    const char *on = getenv("READY_DEVACCESS"), *patch = getenv("READY_DEVACCESS_PATCH"),
               *stats = getenv("READY_DEVACCESS_STATS");
    enabled = !(on && on[0] == '0');
    patching = enabled && !(patch && patch[0] == '0');
    statistics = enabled && stats && stats[0] == '1';
    uint64_t dczid = 0;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
    zva_shift = (unsigned)(dczid & 0xF) + 2;                      /* words of 4 bytes */
    (void)stat_rej_known;
    if (statistics) {
        dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                         dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), 5 * NSEC_PER_SEC,
                                  NSEC_PER_SEC / 2);
        dispatch_source_set_event_handler(timer, ^{ ready_device_access_report("periodic"); });
        dispatch_resume(timer);
    }
    fprintf(stderr, "READY_DEVACCESS enabled=%d patching=%d zva_block=%u\n", enabled, patching, 1u << zva_shift);
}
