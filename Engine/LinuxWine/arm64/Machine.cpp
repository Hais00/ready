// SPDX-License-Identifier: GPL-3.0-only
#include "Machine.h"

#include <bit>
#include <type_traits>
#include <ctime>

extern "C" int fexdarwin_lkd_vma_at(uint64_t, uint64_t*, uint64_t*, uint32_t*);
extern "C" int lkd_mm_check_range(uint64_t, size_t, int);

namespace arm64 {

Machine::Machine() : jit_(config()) {}

Dynarmic::A64::UserConfig Machine::config()
{
    Dynarmic::A64::UserConfig config {};
    config.callbacks = this;
    config.global_monitor = &monitor_;
    config.tpidr_el0 = &tls_;
    config.tpidrro_el0 = &readOnlyTLS_;
    config.check_halt_on_memory_access = true;
    config.cntfrq_el0 = 1000000000;
    config.code_cache_size = 64 * 1024 * 1024;
    return config;
}

uint64_t Machine::GetCNTPCT()
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

Event Machine::run(Registers& state)
{
    event_ = {};
    tls_ = state.tls;
    jit_.SetRegisters(state.x);
    jit_.SetVectors(state.q);
    jit_.SetPC(state.pc);
    jit_.SetSP(state.sp);
    jit_.SetPstate(state.pstate);
    jit_.SetFpcr(state.fpcr);
    jit_.SetFpsr(state.fpsr);
    jit_.ClearExclusiveState();
    jit_.Run();
    state.pc = jit_.GetPC();
    state.sp = jit_.GetSP();
    state.tls = tls_;
    state.pstate = jit_.GetPstate();
    state.fpcr = jit_.GetFpcr();
    state.fpsr = jit_.GetFpsr();
    state.x = jit_.GetRegisters();
    state.q = jit_.GetVectors();
    return event_;
}

void Machine::interrupt()
{
    jit_.HaltExecution();
}

void Machine::invalidate(uint64_t start, uint64_t length)
{
    if (length)
        jit_.InvalidateCacheRange(start, length);
}

void Machine::reset()
{
    jit_.ClearCache();
    jit_.Reset();
}

void Machine::CallSVC(uint32_t)
{
    event_.kind = Event::Kind::Syscall;
    jit_.HaltExecution();
}

void Machine::fault(uint64_t address)
{
    uint64_t start, end;
    uint32_t prot;
    int code = fexdarwin_lkd_vma_at(address, &start, &end, &prot) ? LX_SEGV_MAPERR : LX_SEGV_ACCERR;
    event_ = { Event::Kind::Fault, LX_SIGSEGV, code, address };
    jit_.HaltExecution(Dynarmic::HaltReason::MemoryAbort);
}

std::optional<uint32_t> Machine::MemoryReadCode(uint64_t address)
{
    uint64_t start, end;
    uint32_t prot, instruction;
    if ((address & 3) || fexdarwin_lkd_vma_at(address, &start, &end, &prot) ||
        !(prot & LX_PROT_EXEC) || lkd_user_read(address, &instruction, sizeof(instruction)))
        return std::nullopt;
    return instruction;
}

template<class T>
T Machine::read(uint64_t address)
{
    T value {};
    if (lkd_user_read(address, &value, sizeof(value)))
        fault(address);
    return value;
}

template<class T>
void Machine::write(uint64_t address, T value)
{
    if (lkd_user_write(address, &value, sizeof(value)))
        fault(address);
}

template<class T>
bool Machine::exclusive(uint64_t address, T value, T expected)
{
    if ((address & (sizeof(T) - 1)) || lkd_mm_check_range(address, sizeof(T), 1)) {
        fault(address);
        return false;
    }
    // Mapping changes take the CPU lock, and the monitor already checked
    // this task's reservation. The compare-exchange also covers shared files.
    using Word = std::conditional_t<sizeof(T) == 16, unsigned __int128, T>;
    Word compare = std::bit_cast<Word>(expected);
    return __atomic_compare_exchange_n(static_cast<Word*>(lkd_g2h(address)), &compare,
                                       std::bit_cast<Word>(value), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

void Machine::InterpreterFallback(uint64_t pc, size_t)
{
    event_ = { Event::Kind::Fault, LX_SIGILL, LX_ILL_ILLOPC, pc };
    jit_.HaltExecution();
}

void Machine::ExceptionRaised(uint64_t pc, Dynarmic::A64::Exception exception)
{
    using Exception = Dynarmic::A64::Exception;
    if (exception == Exception::NoExecuteFault)
        fault(pc);
    else if (exception == Exception::Breakpoint)
        event_ = { Event::Kind::Fault, LX_SIGTRAP, LX_TRAP_BRKPT, pc };
    else
        event_ = { Event::Kind::Fault, LX_SIGILL, LX_ILL_ILLOPC, pc };
    jit_.HaltExecution();
}

void Machine::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, uint64_t address)
{
    if (op == Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU)
        invalidate(address & ~63ULL, 64);
    else
        jit_.ClearCache();
}

} // namespace arm64
