// SPDX-License-Identifier: GPL-3.0-only
// Register uses of one instruction word according to LLVM's instruction tables, for tests/tools/isa_llvm.rs.
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/MCTargetOptions.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/raw_ostream.h>
#include <cstring>
#include <string>
#include <vector>

using namespace llvm;

extern "C" void LLVMInitializeAArch64TargetInfo();
extern "C" void LLVMInitializeAArch64Target();
extern "C" void LLVMInitializeAArch64TargetMC();
extern "C" void LLVMInitializeAArch64Disassembler();

struct Description {
    uint32_t reads, writes;        // bit 31 is SP
    uint8_t fields[2][33];         // times each register is named: [64-bit][0-30, 31 SP, 32 ZR]
    uint8_t reads_flags, writes_flags;
    uint8_t load, store, branch, group;
    uint32_t opcode;
};

struct State {
    std::unique_ptr<MCRegisterInfo> registers;
    std::unique_ptr<MCAsmInfo> assembly;
    std::unique_ptr<MCInstrInfo> instructions;
    std::unique_ptr<MCSubtargetInfo> target;
    std::unique_ptr<MCContext> context;
    std::unique_ptr<MCDisassembler> disassembler;
    // Per register: kind (0 none, 1 W, 2 X, 3 group), number, mask of a group
    std::vector<uint8_t> kind, number;
    std::vector<uint32_t> mask;
    unsigned flags = 0;
};

static bool single(const std::string &t, uint8_t &kind, uint8_t &number) {
    if (t == "SP") return kind = 2, number = 31, true;
    if (t == "WSP") return kind = 1, number = 31, true;
    if (t == "XZR") return kind = 2, number = 32, true;
    if (t == "WZR") return kind = 1, number = 32, true;
    if (t == "FP") return kind = 2, number = 29, true;
    if (t == "LR") return kind = 2, number = 30, true;
    if (t.size() < 2 || (t[0] != 'X' && t[0] != 'W')) return false;
    for (size_t i = 1; i < t.size(); ++i) if (!isdigit(t[i])) return false;
    kind = t[0] == 'X' ? 2 : 1;
    number = uint8_t(atoi(t.c_str() + 1));
    return true;
}

static void name(State &s, unsigned reg) {
    std::string text = s.registers->getName(reg);
    if (text == "NZCV") s.flags = reg;
    if (single(text, s.kind[reg], s.number[reg])) {
        s.mask[reg] = s.number[reg] < 32 ? 1u << s.number[reg] : 0;
        return;
    }
    // X0_X1 and longer groups
    uint32_t mask = 0;
    size_t start = 0;
    bool all = text.find('_') != std::string::npos;
    while (all && start < text.size()) {
        size_t end = text.find('_', start);
        if (end == std::string::npos) end = text.size();
        uint8_t kind = 0, number = 0;
        all = single(text.substr(start, end - start), kind, number);
        if (number < 32) mask |= 1u << number;
        start = end + 1;
    }
    if (all) s.kind[reg] = 3, s.mask[reg] = mask;
}

extern "C" State *llvm_open(const char *features) {
    static bool once = (LLVMInitializeAArch64TargetInfo(), LLVMInitializeAArch64Target(),
                        LLVMInitializeAArch64TargetMC(), LLVMInitializeAArch64Disassembler(), true);
    (void)once;
    std::string error;
    Triple triple("aarch64-linux-gnu");
    const Target *target = TargetRegistry::lookupTarget(triple, error);
    if (!target) return errs() << error << "\n", nullptr;
    auto *s = new State;
    MCTargetOptions options;
    s->registers.reset(target->createMCRegInfo(triple));
    s->assembly.reset(target->createMCAsmInfo(*s->registers, triple, options));
    s->instructions.reset(target->createMCInstrInfo());
    s->target.reset(target->createMCSubtargetInfo(triple, "", features));
    s->context.reset(new MCContext(triple, *s->assembly, *s->registers, *s->target));
    s->disassembler.reset(target->createMCDisassembler(*s->target, *s->context));
    unsigned count = s->registers->getNumRegs();
    s->kind.resize(count), s->number.resize(count), s->mask.resize(count);
    for (unsigned reg = 1; reg < count; ++reg) name(*s, reg);
    return s;
}

extern "C" const char *llvm_opcode(State *s, uint32_t opcode) {
    return s->instructions->getName(opcode).data();
}

// 0 unknown, 1 known, 2 known but with fields that should have another value
extern "C" int llvm_describe(State *s, uint32_t word, Description *out) {
    uint8_t bytes[4];
    memcpy(bytes, &word, 4);
    MCInst instruction;
    uint64_t size = 0;
    auto status = s->disassembler->getInstruction(instruction, size, ArrayRef<uint8_t>(bytes, 4), 0, nulls());
    if (status == MCDisassembler::Fail) return 0;
    memset(out, 0, sizeof *out);
    const MCInstrDesc &d = s->instructions->get(instruction.getOpcode());
    out->opcode = instruction.getOpcode();
    for (unsigned i = 0; i < instruction.getNumOperands(); ++i) {
        const MCOperand &operand = instruction.getOperand(i);
        if (!operand.isReg() || !operand.getReg()) continue;
        unsigned reg = operand.getReg().id();
        if (!s->kind[reg]) continue;
        bool define = i < d.getNumDefs();
        // A use tied to a definition is the same field.
        bool tied = !define && i < d.getNumOperands() && d.getOperandConstraint(i, MCOI::TIED_TO) != -1;
        (define ? out->writes : out->reads) |= s->mask[reg];
        if (s->kind[reg] == 3) out->group = 1;
        else if (!tied) out->fields[s->kind[reg] == 2][s->number[reg]]++;
    }
    for (MCPhysReg reg : d.implicit_uses()) {
        if (reg == s->flags) out->reads_flags = 1;
        out->reads |= s->mask[reg];
    }
    for (MCPhysReg reg : d.implicit_defs()) {
        if (reg == s->flags) out->writes_flags = 1;
        out->writes |= s->mask[reg];
    }
    out->load = d.mayLoad(), out->store = d.mayStore();
    out->branch = d.isBranch() || d.isCall() || d.isReturn() || d.isBarrier();
    return status == MCDisassembler::SoftFail ? 2 : 1;
}
