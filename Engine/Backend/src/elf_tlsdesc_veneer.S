// SPDX-License-Identifier: MIT
// The AArch64 TLSDESC ABI preserves every GPR and SIMD register except x0,
// x1, x30. The Linux caller may keep live values in x8 (among others).
// Capture the thread pointer before entering the Darwin TLS resolver. Linux
// code reads TPIDR_EL0, which XNU repurposes as the CPU number; the loader
// rewrites those reads to TPIDRRO_EL0, the stable per-thread value used here.
.section __TEXT,__text
.p2align 2
.globl _elf_tlsdesc_veneer
_elf_tlsdesc_veneer:
    sub sp, sp, #816
    str x0, [sp, #0]
    str x1, [sp, #24]
    stp x2, x3, [sp, #64]
    stp x4, x5, [sp, #80]
    stp x6, x7, [sp, #96]
    stp x8, x9, [sp, #112]
    stp x10, x11, [sp, #128]
    stp x12, x13, [sp, #144]
    stp x14, x15, [sp, #160]
    stp x16, x17, [sp, #176]
    stp q0, q1, [sp, #256]
    stp q2, q3, [sp, #288]
    stp q4, q5, [sp, #320]
    stp q6, q7, [sp, #352]
    stp q8, q9, [sp, #384]
    stp q10, q11, [sp, #416]
    stp q12, q13, [sp, #448]
    stp q14, q15, [sp, #480]
    stp q16, q17, [sp, #512]
    stp q18, q19, [sp, #544]
    stp q20, q21, [sp, #576]
    stp q22, q23, [sp, #608]
    stp q24, q25, [sp, #640]
    stp q26, q27, [sp, #672]
    stp q28, q29, [sp, #704]
    stp q30, q31, [sp, #736]
    mrs x9, tpidrro_el0
    str x9, [sp, #8]
    stp x18, x30, [sp, #208]
#ifndef LEGACY_X18
    mov w0, #0
#ifdef READY_ISOLATED_ICD_LAB
    bl _ready_lab_x18_swap
    str w0, [sp, #32]
#else
    bl _os_set_custom_x18_abi_enabled
#endif
#endif
    ldr x0, [sp, #0]
    ldr x1, [sp, #8]
    bl _tlsdesc_resolver_with_tp
    str x0, [sp, #16]
#ifndef LEGACY_X18
#ifdef READY_ISOLATED_ICD_LAB
    ldr w0, [sp, #32]
    bl _ready_lab_x18_swap
#else
    mov w0, #1
    bl _os_set_custom_x18_abi_enabled
#endif
#endif
    ldr x1, [sp, #24]
    ldp x2, x3, [sp, #64]
    ldp x4, x5, [sp, #80]
    ldp x6, x7, [sp, #96]
    ldp x8, x9, [sp, #112]
    ldp x10, x11, [sp, #128]
    ldp x12, x13, [sp, #144]
    ldp x14, x15, [sp, #160]
    ldp x16, x17, [sp, #176]
    ldp q0, q1, [sp, #256]
    ldp q2, q3, [sp, #288]
    ldp q4, q5, [sp, #320]
    ldp q6, q7, [sp, #352]
    ldp q8, q9, [sp, #384]
    ldp q10, q11, [sp, #416]
    ldp q12, q13, [sp, #448]
    ldp q14, q15, [sp, #480]
    ldp q16, q17, [sp, #512]
    ldp q18, q19, [sp, #544]
    ldp q20, q21, [sp, #576]
    ldp q22, q23, [sp, #608]
    ldp q24, q25, [sp, #640]
    ldp q26, q27, [sp, #672]
    ldp q28, q29, [sp, #704]
    ldp q30, q31, [sp, #736]
    ldr x0, [sp, #16]
    ldp x18, x30, [sp, #208]
    add sp, sp, #816
    ret
