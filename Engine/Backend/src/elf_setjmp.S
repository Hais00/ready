// SPDX-License-Identifier: MIT
// setjmp/longjmp for Linux AArch64 libraries loaded by the ELF loader.
// glibc's jmp_buf is 312 bytes; this layout uses 184 of them:
//   0..88   x19..x30      96  sp      104..160  d8..d15
//   168     "signal mask saved" flag (int)      176  host signal mask
// These must be entered directly (never through a host-call veneer): setjmp
// records its caller's frame, and returns twice into it.
.section __TEXT,__text
.p2align 2
.globl _elf_linux_setjmp          // _setjmp, setjmp: no signal mask (glibc)
_elf_linux_setjmp:
    mov w1, #0
.globl _elf_linux_sigsetjmp       // __sigsetjmp, sigsetjmp(buf, savemask)
_elf_linux_sigsetjmp:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x2, sp
    str x2, [x0, #96]
    stp d8, d9, [x0, #104]
    stp d10, d11, [x0, #120]
    stp d12, d13, [x0, #136]
    stp d14, d15, [x0, #152]
    str w1, [x0, #168]
    cbz w1, 1f
    mov x19, x0
    bl _elf_jmp_save_mask
    ldr x30, [x19, #88]
    ldr x19, [x19, #0]
1:  mov w0, #0
    ret

.globl _elf_linux_longjmp         // longjmp, _longjmp, siglongjmp, __longjmp_chk
_elf_linux_longjmp:
    mov x19, x0
    mov w20, w1
    bl _elf_longjmp_prepare       // signal mask (if saved), alternate-stack state
    mov x0, x19
    mov w1, w20
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x2, [x0, #96]
    ldp d8, d9, [x0, #104]
    ldp d10, d11, [x0, #120]
    ldp d12, d13, [x0, #136]
    ldp d14, d15, [x0, #152]
    ldp x19, x20, [x0, #0]
    mov sp, x2
    cmp w1, #0
    csinc w0, w1, wzr, ne
    ret
