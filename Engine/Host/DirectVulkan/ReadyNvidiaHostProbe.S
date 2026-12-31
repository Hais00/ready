// SPDX-License-Identifier: GPL-3.0-only
.text
.p2align 2
.globl _ready_nvidia_probe_x18
.globl _ready_nvidia_x18_wait_start
.globl _ready_nvidia_x18_wait_end
_ready_nvidia_probe_x18:
    // Called in a guest-compatible x18 mode with a nonzero iteration count.
    mov x10, x18
    mov x18, x1
    mov w9, #1
    stlr w9, [x2]
_ready_nvidia_x18_wait_start:
1:
    ldar w9, [x3]
    cbnz w9, 2f
    subs x0, x0, #1
    b.ne 1b
2:
    mov x0, x18
    // The SDK 11 compatibility probe returns to Darwin without a mode switch.
    cbz w4, 3f
    mov x18, x10
3:
_ready_nvidia_x18_wait_end:
    ret
