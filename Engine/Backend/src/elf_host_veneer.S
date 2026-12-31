// SPDX-License-Identifier: MIT
// Linux AArch64 -> Darwin boundary.  The caller is in custom-x18 mode;
// toggle to the Darwin ABI for the host call, then restore Linux x18.
.section __TEXT,__text
.p2align 3
.globl _elf_host_veneer_template
_elf_host_veneer_template:
    sub sp, sp, #400
    stp x0, x1, [sp, #128]
    stp x2, x3, [sp, #144]
    stp x4, x5, [sp, #160]
    stp x6, x7, [sp, #176]
    str x8, [sp, #192]
    stp q0, q1, [sp, #208]
    stp q2, q3, [sp, #240]
    stp q4, q5, [sp, #272]
    stp q6, q7, [sp, #304]
    stp x18, x30, [sp, #336]
    add x11, sp, #400
    ldp x9, x10, [x11, #0]
    stp x9, x10, [sp, #0]
    ldp x9, x10, [x11, #16]
    stp x9, x10, [sp, #16]
    ldp x9, x10, [x11, #32]
    stp x9, x10, [sp, #32]
    ldp x9, x10, [x11, #48]
    stp x9, x10, [sp, #48]
    ldp x9, x10, [x11, #64]
    stp x9, x10, [sp, #64]
    ldp x9, x10, [x11, #80]
    stp x9, x10, [sp, #80]
    ldp x9, x10, [x11, #96]
    stp x9, x10, [sp, #96]
    ldp x9, x10, [x11, #112]
    stp x9, x10, [sp, #112]
    mov w0, #0
    ldr x16, _elf_host_veneer_toggle
    blr x16
#if defined(READY_ISOLATED_ICD_LAB) && !defined(LEGACY_X18)
    // Darwin callbacks can reenter a veneer on a thread already using
    // the Darwin ABI. Save the actual mode in the unused word after x8.
    str w0, [sp, #200]
#endif
    ldp x0, x1, [sp, #128]
    ldp x2, x3, [sp, #144]
    ldp x4, x5, [sp, #160]
    ldp x6, x7, [sp, #176]
    ldr x8, [sp, #192]
    ldp q0, q1, [sp, #208]
    ldp q2, q3, [sp, #240]
    ldp q4, q5, [sp, #272]
    ldp q6, q7, [sp, #304]
    ldr x16, _elf_host_veneer_target
    blr x16
    stp x0, x1, [sp, #352]
    stp q0, q1, [sp, #368]
#if defined(READY_ISOLATED_ICD_LAB) && !defined(LEGACY_X18)
    ldr w0, [sp, #200]
#else
    mov w0, #1
#endif
    ldr x16, _elf_host_veneer_toggle
    blr x16
    ldp x0, x1, [sp, #352]
    ldp q0, q1, [sp, #368]
    ldp x18, x30, [sp, #336]
    add sp, sp, #400
    ret
.p2align 3
.globl _elf_host_veneer_target
_elf_host_veneer_target:
    .quad 0
.globl _elf_host_veneer_toggle
_elf_host_veneer_toggle:
    .quad 0
.globl _elf_host_veneer_end
_elf_host_veneer_end:

// Diagnostic abort shim: the outer veneer saved the ELF caller LR at sp+344.
.section __TEXT,__text
.p2align 2
.globl _elf_abort_capture
_elf_abort_capture:
    ldr x0, [sp, #344]
    mov x1, x29
    b _elf_abort_with_guest_lr
