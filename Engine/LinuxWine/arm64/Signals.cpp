// SPDX-License-Identifier: GPL-3.0-only
#include "Machine.h"

#include <lkd/syscall_nr.h>
#include <cstddef>

extern "C" int64_t lkd_dispatch(lkd_task*, const lkd_sysreq*);

namespace arm64 {
namespace {
// Linux v6.12, arch/arm64/include/uapi/asm/{ucontext,sigcontext}.h.
// The only vector extension advertised by this CPU is ASIMD.
constexpr uint32_t fpsimdMagic = 0x46508001;
struct alignas(16) Extensions {
    uint32_t magic, size, fpsr, fpcr;
    decltype(Registers::q) q;
    uint8_t end[4096 - 528];
};
struct Context {
    uint64_t address;
    decltype(Registers::x) x;
    uint64_t sp, pc, pstate;
    Extensions ext;
};
struct UserContext {
    uint64_t flags, link;
    lx_stack_t stack;
    uint64_t mask[16];
    Context cpu;
};
struct Frame {
    lx_siginfo info;
    UserContext uc;
    uint64_t fp, lr;
};
static_assert(offsetof(Extensions, end) == 528);
static_assert(offsetof(Context, ext) == 288);
static_assert(offsetof(UserContext, cpu) == 176);
static_assert(offsetof(Frame, fp) == 4688);
uint64_t restorer;
} // namespace

bool installRestorer(lkd_task* task)
{
    // One small read/execute trampoline per image. Never place code on a guest stack.
    const lkd_sysreq map { LKD_NR_mmap, { 0, 4096, LX_PROT_READ | LX_PROT_WRITE,
                                        LX_MAP_PRIVATE | LX_MAP_ANONYMOUS, UINT64_MAX } };
    auto addr = lkd_dispatch(task, &map);
    if (addr < 0)
        return false;
    restorer = addr;
    const uint32_t rtSigreturn[] { 0xd2801168, 0xd4000001 }; // mov x8,#139; svc #0
    const lkd_sysreq protect { LKD_NR_mprotect, { restorer, 4096, LX_PROT_READ | LX_PROT_EXEC } };
    return !lkd_user_write(restorer, rtSigreturn, sizeof(rtSigreturn)) && !lkd_dispatch(task, &protect);
}

int deliver(Registers& regs, const lkd_delivery& action)
{
    auto& stack = action.altstack;
    uint64_t top = regs.sp;
    if (action.use_altstack && __builtin_add_overflow(stack.ss_sp, stack.ss_size, &top))
        return -LX_EFAULT;
    if (top < sizeof(Frame))
        return -LX_EFAULT;
    const uint64_t sp = (top - sizeof(Frame)) & ~15ULL;
    const bool onStack = regs.sp > stack.ss_sp && regs.sp - stack.ss_sp <= stack.ss_size;
    if ((action.use_altstack || onStack) && sp < stack.ss_sp)
        return -LX_EFAULT;

    Frame frame {};
    frame.info = action.info;
    frame.fp = regs.x[29];
    frame.lr = regs.x[30];
    frame.uc.stack = stack;
    if (onStack && !stack.ss_flags)
        frame.uc.stack.ss_flags = LX_SS_ONSTACK;
    frame.uc.mask[0] = action.old_mask;
    auto& cpu = frame.uc.cpu;
    if (action.signo == LX_SIGSEGV || action.signo == LX_SIGBUS)
        cpu.address = action.info.u.fault.addr;
    cpu.x = regs.x;
    cpu.sp = regs.sp;
    cpu.pc = regs.pc;
    cpu.pstate = regs.pstate;
    cpu.ext = { fpsimdMagic, 528, regs.fpsr, regs.fpcr, regs.q };
    if (lkd_user_write(sp, &frame, sizeof(frame)))
        return -LX_EFAULT;
    regs.x[0] = action.signo;
    if (action.flags & LX_SA_SIGINFO) {
        regs.x[1] = sp;
        regs.x[2] = sp + offsetof(Frame, uc);
    }
    regs.x[29] = sp + offsetof(Frame, fp);
    regs.x[30] = action.flags & LX_SA_RESTORER ? action.restorer : restorer;
    regs.sp = sp;
    regs.pc = action.handler;
    return 0;
}

int restore(Registers& regs, uint64_t& mask, lx_stack_t& stack)
{
    Frame frame;
    if ((regs.sp & 15) || lkd_user_read(regs.sp, &frame, offsetof(Frame, fp)))
        return -LX_EFAULT;
    const auto& cpu = frame.uc.cpu;
    if (cpu.ext.magic != fpsimdMagic || cpu.ext.size != 528 || (cpu.pstate & 0x1f))
        return -LX_EINVAL;
    regs.x = cpu.x;
    regs.sp = cpu.sp;
    regs.pc = cpu.pc;
    regs.pstate = cpu.pstate & 0xf0000000;
    regs.q = cpu.ext.q;
    regs.fpcr = cpu.ext.fpcr;
    regs.fpsr = cpu.ext.fpsr;
    mask = frame.uc.mask[0];
    stack = frame.uc.stack;
    return 0;
}

} // namespace arm64
