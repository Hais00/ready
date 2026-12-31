// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <lkd/lkd.h>

namespace arm64 {

constexpr uint64_t guestSize = 1ULL << 46;

struct Registers {
    std::array<uint64_t, 31> x {};
    uint64_t pc {}, sp {}, tls {};
    uint32_t pstate {}, fpcr {}, fpsr {};
    std::array<Dynarmic::A64::Vector, 32> q {};
};

bool startSupervisor(pid_t owner);
bool installRestorer(lkd_task* task);
int deliver(Registers& regs, const lkd_delivery& action);
int restore(Registers& regs, uint64_t& mask, lx_stack_t& stack);

struct Event {
    enum class Kind { Yield, Syscall, Fault };
    Kind kind = Kind::Yield;
    int signal {};
    int code {};
    uint64_t address {};
};

// One CPU per LKD address space. Guest tasks time-share it and release it
// before entering potentially blocking Linux calls.
class Machine final : private Dynarmic::A64::UserCallbacks {
public:
    Machine();
    Event run(Registers& state);
    void interrupt();
    void invalidate(uint64_t start, uint64_t length);
    void reset();

private:
    using Vector = Dynarmic::A64::Vector;
    Dynarmic::A64::UserConfig config();
    void fault(uint64_t address);
    std::optional<uint32_t> MemoryReadCode(uint64_t address) override;
    template<class T> T read(uint64_t address);
    template<class T> void write(uint64_t address, T value);
    template<class T> bool exclusive(uint64_t address, T value, T expected);

    uint8_t MemoryRead8(uint64_t address) override { return read<uint8_t>(address); }
    uint16_t MemoryRead16(uint64_t address) override { return read<uint16_t>(address); }
    uint32_t MemoryRead32(uint64_t address) override { return read<uint32_t>(address); }
    uint64_t MemoryRead64(uint64_t address) override { return read<uint64_t>(address); }
    Vector MemoryRead128(uint64_t address) override { return read<Vector>(address); }

    void MemoryWrite8(uint64_t address, uint8_t value) override { write(address, value); }
    void MemoryWrite16(uint64_t address, uint16_t value) override { write(address, value); }
    void MemoryWrite32(uint64_t address, uint32_t value) override { write(address, value); }
    void MemoryWrite64(uint64_t address, uint64_t value) override { write(address, value); }
    void MemoryWrite128(uint64_t address, Vector value) override { write(address, value); }

    bool MemoryWriteExclusive8(uint64_t address, uint8_t value, uint8_t expected) override
    { return exclusive(address, value, expected); }
    bool MemoryWriteExclusive16(uint64_t address, uint16_t value, uint16_t expected) override
    { return exclusive(address, value, expected); }
    bool MemoryWriteExclusive32(uint64_t address, uint32_t value, uint32_t expected) override
    { return exclusive(address, value, expected); }
    bool MemoryWriteExclusive64(uint64_t address, uint64_t value, uint64_t expected) override
    { return exclusive(address, value, expected); }
    bool MemoryWriteExclusive128(uint64_t address, Vector value, Vector expected) override
    { return exclusive(address, value, expected); }

    void InterpreterFallback(uint64_t pc, size_t count) override;
    void CallSVC(uint32_t immediate) override;
    void ExceptionRaised(uint64_t pc, Dynarmic::A64::Exception exception) override;
    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, uint64_t address) override;
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 100000; }
    uint64_t GetCNTPCT() override;

    Event event_;
    uint64_t tls_ = 0;
    uint64_t readOnlyTLS_ = 0;
    Dynarmic::ExclusiveMonitor monitor_ { 1 };
    Dynarmic::A64::Jit jit_;
};

} // namespace arm64
