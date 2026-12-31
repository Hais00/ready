/* SPDX-License-Identifier: GPL-3.0-only
 * Freestanding x86-64 CPU guest. Eight typed version queries. */
#include "ReadyThunk.h"
.text
.globl _start
_start:
    sub $32, %rsp
    movl $8, 16(%rsp)
again:
    movq $0, (%rsp)
    mov %rsp, %rdi
    call query
    mov $39, %edi
    cmpl $0, (%rsp)
    jne done
    cmpl $0x00400000, 4(%rsp)
    jb done
    subl $1, 16(%rsp)
    jnz again
    mov $37, %edi
done:
    mov $231, %eax
    syscall
    ud2
query:
    .byte 0x0f,0x3f
    .byte READY_VERSION_HASH
