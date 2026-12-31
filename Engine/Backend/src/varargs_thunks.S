// SPDX-License-Identifier: MIT
// Linux AArch64 passes variadic arguments in xN..x7, then on the stack.
// Darwin arm64 expects all unnamed arguments on the caller's stack.
// This thunk adapts snprintf's three named arguments.
.section __TEXT,__text
.p2align 2
.globl _lkl_linux_snprintf
_lkl_linux_snprintf:
    sub sp, sp, #144
    str x30, [sp, #128]
    stp x3, x4, [sp, #0]
    stp x5, x6, [sp, #16]
    str x7, [sp, #32]
    ldr x9, [sp, #144]
    str x9, [sp, #40]
    ldr x9, [sp, #152]
    str x9, [sp, #48]
    ldr x9, [sp, #160]
    str x9, [sp, #56]
    ldr x9, [sp, #168]
    str x9, [sp, #64]
    ldr x9, [sp, #176]
    str x9, [sp, #72]
    ldr x9, [sp, #184]
    str x9, [sp, #80]
    ldr x9, [sp, #192]
    str x9, [sp, #88]
    ldr x9, [sp, #200]
    str x9, [sp, #96]
    bl _snprintf
    ldr x30, [sp, #128]
    add sp, sp, #144
    ret
