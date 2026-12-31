// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
// The code the ELF loader generates or wraps elsewhere, for libraries translated ahead of time (elf_aot.inc).
// There is no x18 to keep: the libraries have it in a thread slot that no Darwin code touches.
.section __TEXT,__text
.p2align 3
// One entry for each import without an answer. Its number goes to nvml_report_unresolved in x17.
.globl _elf_unresolved_pool
.private_extern _elf_unresolved_pool
_elf_unresolved_pool:
.set index, 0
.rept 1024                         // ELF_UNRESOLVED
    mov w17, #index
    b _nvml_unresolved_entry
.set index, index + 1
.endr

// abort() as a library calls it: its return address and its frame.
.p2align 2
.globl _elf_abort_capture
.private_extern _elf_abort_capture
_elf_abort_capture:
    mov x0, x30
    mov x1, x29
    b _elf_abort_with_guest_lr

// TLS descriptor: x0 = { this function, argument }, returns the variable's distance from TPIDRRO_EL0 in x0 and
// preserves everything else. The argument is struct tlsdesc_argument { image, offset, slot }: the block of this thread
// is the value of a pthread key, read where macOS keeps it.
.p2align 4
.globl _elf_tlsdesc_veneer
.private_extern _elf_tlsdesc_veneer
_elf_tlsdesc_veneer:
    stp x1, x2, [sp, #-32]!
    str x3, [sp, #16]
    ldr x1, [x0, #8]
    mrs x2, tpidrro_el0
    ldp x1, x3, [x1, #8]            // offset, slot
    ldr x3, [x2, x3]
    cbz x3, 1f                      // the first use on this thread
    add x0, x3, x1
    sub x0, x0, x2
    ldr x3, [sp, #16]
    ldp x1, x2, [sp], #32
    ret

1:  sub sp, sp, #704
    stp x29, x30, [sp, #0]
    mov x29, sp
    stp x4, x5, [sp, #16]
    stp x6, x7, [sp, #32]
    stp x8, x9, [sp, #48]
    stp x10, x11, [sp, #64]
    stp x12, x13, [sp, #80]
    stp x14, x15, [sp, #96]
    stp x16, x17, [sp, #112]
    mrs x9, nzcv
    str x9, [sp, #128]
    stp q0, q1, [sp, #144]
    stp q2, q3, [sp, #176]
    stp q4, q5, [sp, #208]
    stp q6, q7, [sp, #240]
    stp q8, q9, [sp, #272]
    stp q10, q11, [sp, #304]
    stp q12, q13, [sp, #336]
    stp q14, q15, [sp, #368]
    stp q16, q17, [sp, #400]
    stp q18, q19, [sp, #432]
    stp q20, q21, [sp, #464]
    stp q22, q23, [sp, #496]
    stp q24, q25, [sp, #528]
    stp q26, q27, [sp, #560]
    stp q28, q29, [sp, #592]
    stp q30, q31, [sp, #624]
    mov x1, x2
    bl _tlsdesc_resolver_with_tp
    ldp q0, q1, [sp, #144]
    ldp q2, q3, [sp, #176]
    ldp q4, q5, [sp, #208]
    ldp q6, q7, [sp, #240]
    ldp q8, q9, [sp, #272]
    ldp q10, q11, [sp, #304]
    ldp q12, q13, [sp, #336]
    ldp q14, q15, [sp, #368]
    ldp q16, q17, [sp, #400]
    ldp q18, q19, [sp, #432]
    ldp q20, q21, [sp, #464]
    ldp q22, q23, [sp, #496]
    ldp q24, q25, [sp, #528]
    ldp q26, q27, [sp, #560]
    ldp q28, q29, [sp, #592]
    ldp q30, q31, [sp, #624]
    ldr x9, [sp, #128]
    msr nzcv, x9
    ldp x4, x5, [sp, #16]
    ldp x6, x7, [sp, #32]
    ldp x8, x9, [sp, #48]
    ldp x10, x11, [sp, #64]
    ldp x12, x13, [sp, #80]
    ldp x14, x15, [sp, #96]
    ldp x16, x17, [sp, #112]
    ldp x29, x30, [sp, #0]
    add sp, sp, #704
    ldr x3, [sp, #16]
    ldp x1, x2, [sp], #32
    ret
