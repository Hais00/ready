// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
.text
.p2align 2
.globl _nvml_unresolved_entry
_nvml_unresolved_entry:
    mov x0, x17
    b _nvml_report_unresolved
