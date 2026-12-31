/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The lab kernel has no external symbols for loadable modules, no
 * built-in device firmware, and never invokes the module loader. */
.section __DATA,__data
.p2align 3
.globl ___start___ksymtab
.globl ___stop___ksymtab
.globl ___start___ksymtab_gpl
.globl ___stop___ksymtab_gpl
.globl ___start___kcrctab
.globl ___start___kcrctab_gpl
.globl ___start_builtin_fw
.globl ___end_builtin_fw
___start___ksymtab:
___stop___ksymtab:
___start___ksymtab_gpl:
___stop___ksymtab_gpl:
___start___kcrctab:
___start___kcrctab_gpl:
___start_builtin_fw:
___end_builtin_fw:
    .quad 0
