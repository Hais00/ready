/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Linux AArch64 user-mode CPU interface on Darwin arm64.
 *
 * 1. System registers. Linux lets user code read CTR_EL0 (cache geometry for
 *    JIT cache maintenance); XNU traps it. A SIGILL handler emulates that read
 *    and chains every other fault to the previous handler (Ready's crash
 *    rescue). The reported lines are 64 bytes: a stride no larger than the
 *    real 128-byte lines, so maintenance loops still cover every line.
 *
 * 2. long double. On Linux AArch64 it is IEEE binary128, passed in q0. The
 *    few libm entry points the NVIDIA libraries import are implemented on the
 *    bits, exactly, behind stubs that move q0 to x0/x1 and back.
 */
#include <signal.h>
#include <sys/ucontext.h>

#define LINUX_CTR_EL0 UINT64_C(0x8444c004) /* IminLine=DminLine=64 B, PIPT, ERG/CWG 64 B */

static struct sigaction previous_sigill;

static void sysreg_emulator(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    uint32_t instruction = 0;
    memcpy(&instruction, (const void *)uc->uc_mcontext->__ss.__pc, 4);
    if ((instruction & ~UINT32_C(0x1f)) == UINT32_C(0xd53b0020)) { /* mrs Xt, CTR_EL0 */
        const unsigned rt = instruction & 0x1f;
        if (rt < 29) uc->uc_mcontext->__ss.__x[rt] = LINUX_CTR_EL0;
        else if (rt == 29) uc->uc_mcontext->__ss.__fp = LINUX_CTR_EL0;
        else if (rt == 30) uc->uc_mcontext->__ss.__lr = LINUX_CTR_EL0;
        uc->uc_mcontext->__ss.__pc += 4;
        return;
    }
    if (previous_sigill.sa_flags & SA_SIGINFO) {
        if (previous_sigill.sa_sigaction) { previous_sigill.sa_sigaction(signal, info, context); return; }
    } else if (previous_sigill.sa_handler != SIG_DFL && previous_sigill.sa_handler != SIG_IGN &&
               previous_sigill.sa_handler) {
        previous_sigill.sa_handler(signal);
        return;
    }
    /* Default action: let the instruction fault again without us. */
    (void)sigaction(SIGILL, &previous_sigill, NULL);
}

__attribute__((unused)) static void linux_cpu_install(void)
{
    static bool installed;
    if (installed) return;
    installed = true;
    struct sigaction action = {0};
    action.sa_sigaction = sysreg_emulator;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGILL, &action, &previous_sigill);
}

/* --- binary128 ------------------------------------------------------------ */
typedef struct { uint64_t lo, hi; } linux_f128;

__attribute__((used, visibility("hidden"))) linux_f128 linux_floorl_bits(uint64_t lo, uint64_t hi);
__attribute__((used, visibility("hidden"))) linux_f128 linux_floorl_bits(uint64_t lo, uint64_t hi)
{
    const unsigned exponent = (unsigned)(hi >> 48) & 0x7fff;
    const bool negative = hi >> 63;
    unsigned __int128 bits = ((unsigned __int128)hi << 64) | lo;
    const unsigned __int128 magnitude_mask = ~((unsigned __int128)1 << 127);
    if (exponent == 0x7fff) return (linux_f128){lo, hi};                 /* inf, nan */
    if ((bits & magnitude_mask) == 0) return (linux_f128){lo, hi};       /* ±0 */
    const int unbiased = (int)exponent - 16383;
    if (unbiased < 0)                                                    /* |x| < 1 */
        return negative ? (linux_f128){0, UINT64_C(0xbfff000000000000)} : (linux_f128){0, 0};
    if (unbiased >= 112) return (linux_f128){lo, hi};                    /* already integral */
    const unsigned fraction_bits = 112 - (unsigned)unbiased;
    const unsigned __int128 fraction = ((unsigned __int128)1 << fraction_bits) - 1;
    const bool inexact = (bits & fraction) != 0;
    bits &= ~fraction;
    if (negative && inexact) {
        /* Away from zero by one unit at the integer position; a carry into
         * the exponent field is the correct renormalization. */
        bits += (unsigned __int128)1 << fraction_bits;
    }
    return (linux_f128){(uint64_t)bits, (uint64_t)(bits >> 64)};
}

__asm__(".section __TEXT,__text\n.p2align 2\n"
        ".private_extern _linux_floorl\n_linux_floorl:\n"
        "    stp x29, x30, [sp, #-16]!\n    mov x29, sp\n"
        "    fmov x0, d0\n    mov x1, v0.d[1]\n"
        "    bl _linux_floorl_bits\n"
        "    fmov d0, x0\n    mov v0.d[1], x1\n"
        "    ldp x29, x30, [sp], #16\n    ret\n");
extern char linux_floorl[];
