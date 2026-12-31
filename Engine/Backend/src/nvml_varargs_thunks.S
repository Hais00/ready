// SPDX-License-Identifier: MIT
// Linux AArch64 passes variadic arguments in x2..x7, then on its stack.
// Darwin arm64 expects all unnamed arguments on the caller's stack.
.section __TEXT,__text
.p2align 2
.globl _nvml_linux_fscanf
_nvml_linux_fscanf:
    sub sp, sp, #144
    str x30, [sp, #128]
    stp x2, x3, [sp, #0]
    stp x4, x5, [sp, #16]
    stp x6, x7, [sp, #32]
    ldr x9, [sp, #144]
    str x9, [sp, #48]
    ldr x9, [sp, #152]
    str x9, [sp, #56]
    ldr x9, [sp, #160]
    str x9, [sp, #64]
    ldr x9, [sp, #168]
    str x9, [sp, #72]
    ldr x9, [sp, #176]
    str x9, [sp, #80]
    ldr x9, [sp, #184]
    str x9, [sp, #88]
    ldr x9, [sp, #192]
    str x9, [sp, #96]
    bl _fscanf
    ldr x30, [sp, #128]
    add sp, sp, #144
    ret

.p2align 2
.globl _nvml_linux_sscanf
_nvml_linux_sscanf:
    sub sp, sp, #144
    str x30, [sp, #128]
    stp x2, x3, [sp, #0]
    stp x4, x5, [sp, #16]
    stp x6, x7, [sp, #32]
    ldr x9, [sp, #144]
    str x9, [sp, #48]
    ldr x9, [sp, #152]
    str x9, [sp, #56]
    ldr x9, [sp, #160]
    str x9, [sp, #64]
    ldr x9, [sp, #168]
    str x9, [sp, #72]
    ldr x9, [sp, #176]
    str x9, [sp, #80]
    ldr x9, [sp, #184]
    str x9, [sp, #88]
    ldr x9, [sp, #192]
    str x9, [sp, #96]
    // The C library's vsscanf with the arguments just laid out (a Darwin
    // va_list is a pointer to them): inside ReadyGPU.dylib "_sscanf" is LKL's
    // kernel sscanf, which does not read glibc formats such as "%*[^0-9]%d".
    mov x2, sp
    bl _nvml_host_vsscanf
    ldr x30, [sp, #128]
    add sp, sp, #144
    ret

.p2align 2
.globl _nvml_linux_fprintf
_nvml_linux_fprintf:
    sub sp, sp, #144
    str x30, [sp, #128]
    stp x2, x3, [sp, #0]
    stp x4, x5, [sp, #16]
    stp x6, x7, [sp, #32]
    ldr x9, [sp, #144]
    str x9, [sp, #48]
    ldr x9, [sp, #152]
    str x9, [sp, #56]
    ldr x9, [sp, #160]
    str x9, [sp, #64]
    ldr x9, [sp, #168]
    str x9, [sp, #72]
    ldr x9, [sp, #176]
    str x9, [sp, #80]
    ldr x9, [sp, #184]
    str x9, [sp, #88]
    ldr x9, [sp, #192]
    str x9, [sp, #96]
    bl _fprintf
    ldr x30, [sp, #128]
    add sp, sp, #144
    ret
