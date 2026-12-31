// SPDX-License-Identifier: GPL-3.0-only
// A second proof of the dylibs ready-elf-aot makes. It shares no code with the crate: LLVM decodes the instructions and
// reads .eh_frame, and control flow, liveness and the comparison are written again here.
//
//   sites_llvm ELF DYLIB [--mutate N] [--tables FILE] [--explain] [--random]
//
// Every changed function is followed twice at once, the original by its bytes in the ELF and the translation by the
// bytes in the dylib, wherever its jumps lead. For each place of the translation (x0 to x30, the thread slot, the 16
// bytes below the stack pointer) a set says which registers of the original have the same value there. An instruction
// of the translation either only moves values between such places, or is the original's next one: same opcode, same
// other operands, and in each register it reads the value that the original reads. At calls, returns and jumps away every
// register that the other side can read must be in its own place; what it can read is worked out over the whole library.
// What this assumes: the ABI for calls through pointers and to other libraries, and that a register a call may change
// holds nothing afterwards.
//
// --mutate changes one random word of the translation at a time and counts how many of the changes are noticed.
// --tables writes each jump table's jump and destinations, to be compared with another reader's; "and more" where the
// code shows no end of the table, so that the last ones may belong to what follows it. --explain says for a
// register that differs who reads it. --random is for the libraries of sites_random.rs: no function there means anything
// by x9 to x18 at a call, and code that nothing leads to is not looked at.
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/DebugInfo/DWARF/DWARFDebugFrame.h>
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCDisassembler/MCDisassembler.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/MCTargetOptions.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <llvm/Support/raw_ostream.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace llvm;

extern "C" void LLVMInitializeAArch64TargetInfo();
extern "C" void LLVMInitializeAArch64Target();
extern "C" void LLVMInitializeAArch64TargetMC();
extern "C" void LLVMInitializeAArch64Disassembler();

[[noreturn]] static void die(const Twine &why) { errs() << "sites_llvm: " << why << "\n"; exit(2); }

// ---------------------------------------------------------------------------------------------- instructions
constexpr uint32_t bit(unsigned r) { return UINT32_C(1) << r; }
constexpr uint32_t SP = bit(31), LOW = 0x7ffff /* x0 to x18 */, SAVED = 0x3ff80000 /* x19 to x29 */, LINK = bit(30);
constexpr uint32_t PARAMETERS = 0x1ff /* x0 to x8 */, RESULTS = 3;

enum Flow : uint8_t { NEXT, JUMP, BRANCH, CALL, CALL_REGISTER, JUMP_REGISTER, RETURN, STOP };
struct Operand { uint8_t kind = 0 /* 0 no general register, 1 W, 2 X, 3 several */, number = 0; bool define = false; };
struct Word {
    bool known = false, load = false, store = false, exclusive = false, clears = false, updates = false /* its address */;
    Flow flow = NEXT;
    uint16_t opcode = 0;
    uint8_t count = 0;
    uint32_t reads = 0, writes = 0, implied_reads = 0, implied_writes = 0;
    int64_t distance = 0; // of a branch, ADR or ADRP (bytes)
    std::array<Operand, 12> operands{};
};

struct Decoder {
    std::unique_ptr<MCRegisterInfo> registers;
    std::unique_ptr<MCAsmInfo> assembly;
    std::unique_ptr<MCInstrInfo> instructions;
    std::unique_ptr<MCSubtargetInfo> target;
    std::unique_ptr<MCContext> context;
    std::unique_ptr<MCDisassembler> disassembler;
    std::vector<uint8_t> kind, number;
    std::vector<uint32_t> mask;
    std::unordered_map<uint32_t, Word> known;
    unsigned ADR = 0, ADRP = 0, MRS = 0, BRK = 0, B = 0, BL = 0, BR = 0, BLR = 0, ADDXri = 0, LDRXui = 0, STRXui = 0, LDURXi = 0, STURXi = 0,
             LDPXi = 0, STPXi = 0, ORRXrs = 0, MOVZXi = 0, MOVKXi = 0;

    static bool single(StringRef t, uint8_t &kind, uint8_t &number) {
        if (t == "SP" || t == "WSP") return kind = t == "SP" ? 2 : 1, number = 31, true;
        if (t == "XZR" || t == "WZR") return kind = t == "XZR" ? 2 : 1, number = 32, true;
        if (t == "FP" || t == "LR") return kind = 2, number = t == "FP" ? 29 : 30, true;
        unsigned value;
        if (t.size() < 2 || (t[0] != 'X' && t[0] != 'W') || t.drop_front().getAsInteger(10, value)) return false;
        return kind = t[0] == 'X' ? 2 : 1, number = uint8_t(value), true;
    }
    Decoder() {
        std::string error;
        Triple triple("aarch64-linux-gnu");
        const Target *t = TargetRegistry::lookupTarget(triple, error);
        if (!t) die(error);
        MCTargetOptions options;
        registers.reset(t->createMCRegInfo(triple));
        assembly.reset(t->createMCAsmInfo(*registers, triple, options));
        instructions.reset(t->createMCInstrInfo());
        target.reset(t->createMCSubtargetInfo(triple, "", "+all"));
        context.reset(new MCContext(triple, *assembly, *registers, *target));
        disassembler.reset(t->createMCDisassembler(*target, *context));
        const unsigned count = registers->getNumRegs();
        kind.resize(count), number.resize(count), mask.resize(count);
        for (unsigned reg = 1; reg < count; ++reg) {
            StringRef text = registers->getName(reg);
            if (single(text, kind[reg], number[reg])) {
                mask[reg] = number[reg] < 32 ? bit(number[reg]) : 0;
                continue;
            }
            SmallVector<StringRef, 8> parts;
            text.split(parts, '_');
            uint32_t several = 0;
            bool all = parts.size() > 1;
            for (StringRef part : parts) {
                uint8_t k = 0, n = 0;
                all = all && single(part, k, n);
                if (all && n < 32) several |= bit(n);
            }
            if (all) kind[reg] = 3, mask[reg] = several;
        }
        for (unsigned o = 0; o < instructions->getNumOpcodes(); ++o) {
            StringRef n = instructions->getName(o);
#define NAME(x) if (n == #x) x = o;
            NAME(ADR) NAME(ADRP) NAME(MRS) NAME(BRK) NAME(B) NAME(BL) NAME(BR) NAME(BLR) NAME(ADDXri) NAME(LDRXui) NAME(STRXui) NAME(LDURXi) NAME(STURXi)
            NAME(LDPXi) NAME(STPXi) NAME(ORRXrs) NAME(MOVZXi) NAME(MOVKXi)
#undef NAME
        }
    }
    bool decode(uint32_t word, MCInst &out) const {
        uint8_t bytes[4] = {uint8_t(word), uint8_t(word >> 8), uint8_t(word >> 16), uint8_t(word >> 24)};
        uint64_t size = 0;
        return disassembler->getInstruction(out, size, ArrayRef<uint8_t>(bytes, 4), 0, nulls()) != MCDisassembler::Fail;
    }
    const Word &operator()(uint32_t word) {
        auto [place, fresh] = known.try_emplace(word);
        Word &w = place->second;
        MCInst in;
        if (!fresh || !decode(word, in)) return w;
        w.known = true;
        w.opcode = uint16_t(in.getOpcode());
        const MCInstrDesc &d = instructions->get(in.getOpcode());
        if (in.getNumOperands() > w.operands.size()) die("an instruction of many operands");
        w.count = uint8_t(in.getNumOperands());
        for (unsigned i = 0; i < in.getNumOperands(); ++i) {
            const MCOperand &o = in.getOperand(i);
            if (!o.isReg() || !o.getReg()) continue;
            const unsigned reg = o.getReg().id();
            const bool define = i < d.getNumDefs();
            w.operands[i] = {kind[reg], number[reg], define};
            (define ? w.writes : w.reads) |= mask[reg];
        }
        for (unsigned i = d.getNumDefs(); i < d.getNumOperands(); ++i) w.updates |= (d.mayLoad() || d.mayStore()) && d.getOperandConstraint(i, MCOI::TIED_TO) != -1;
        for (MCPhysReg reg : d.implicit_uses()) w.implied_reads |= mask[reg];
        for (MCPhysReg reg : d.implicit_defs()) w.implied_writes |= mask[reg];
        w.reads |= w.implied_reads, w.writes |= w.implied_writes;
        w.load = d.mayLoad(), w.store = d.mayStore();
        const StringRef name = instructions->getName(in.getOpcode());
        if (w.opcode == B) w.flow = JUMP;
        else if (w.opcode == BL) w.flow = CALL;
        else if (d.isReturn()) w.flow = RETURN;
        else if (d.isCall() && d.isBranch() == false && name.starts_with("BLR")) w.flow = CALL_REGISTER;
        else if (d.isIndirectBranch()) w.flow = JUMP_REGISTER;
        else if (d.isConditionalBranch()) w.flow = BRANCH;
        else if (name == "BRK" || name == "HLT" || name == "UDF") w.flow = STOP;
        else if (d.isBranch() || d.isCall() || name == "SVC" || name == "HVC" || name == "SMC") {
            if (name == "SVC" || name == "HVC" || name == "SMC") w.known = false; // none belongs in a program of macOS
            else if (!name.starts_with("TLSDESC")) die("a branch of another kind: " + name);
        }
        w.exclusive = (name.starts_with("LDX") || name.starts_with("LDAX") || name.starts_with("STX") || name.starts_with("STLX")) && !name.starts_with("LDXRO");
        w.clears = name == "CLREX";
        if (w.flow == JUMP || w.flow == CALL) w.distance = int64_t(int32_t(word << 6)) >> 6 << 2;
        else if (w.flow == BRANCH) {
            const bool tests = name.starts_with("TB");
            w.distance = tests ? int64_t(int32_t(word << 13)) >> 18 << 2 : int64_t(int32_t(word << 8)) >> 13 << 2;
            if (name.starts_with("CB") && !name.starts_with("CBZ") && !name.starts_with("CBNZ")) w.known = false; // FEAT_CMPBR, in no driver yet
        } else if (w.opcode == ADR || w.opcode == ADRP) {
            const int64_t value = int64_t(int32_t((word >> 5 & 0x7ffff) << 13)) >> 11 | (word >> 29 & 3);
            w.distance = w.opcode == ADR ? value : value * 4096;
        }
        return w;
    }
    // The same opcode, the same operands that are no general registers, registers of the same width.
    bool alike(uint32_t a, uint32_t b) const {
        MCInst x, y;
        if (!decode(a, x) || !decode(b, y) || x.getOpcode() != y.getOpcode() || x.getNumOperands() != y.getNumOperands()) return false;
        for (unsigned i = 0; i < x.getNumOperands(); ++i) {
            const MCOperand &p = x.getOperand(i), &q = y.getOperand(i);
            if (p.isReg() && q.isReg()) {
                const unsigned r = p.getReg().id(), s = q.getReg().id();
                if (r == s) continue;
                const bool swapped = kind[r] && kind[r] == kind[s] && kind[r] != 3 && number[r] < 31 && number[s] < 31;
                if (!swapped) return false;
            } else if (p.isImm() && q.isImm() && p.getImm() == q.getImm()) continue;
            else if (p.isReg() || q.isReg() || !p.isImm() || !q.isImm()) return false;
            else return false;
        }
        return true;
    }
};

// ---------------------------------------------------------------------------------------------- files
struct Load { uint64_t vaddr, size, offset; bool code, writable; };
struct Library {
    std::string elf, dylib;
    std::unique_ptr<MemoryBuffer> elf_bytes, dylib_bytes;
    std::vector<Load> loads;
    std::vector<uint8_t> image;             // of the dylib, from ELF address 0
    std::vector<std::pair<uint64_t, uint64_t>> ranges; // functions
    std::vector<uint64_t> landings, stored; // landing pads; code addresses that relocations store
    std::set<uint64_t> descriptors;         // GOT places with a TLS descriptor
    uint64_t plt = 0, plt_end = 0;
    std::set<uint64_t> ends;                // stubs of imports that do not return
    int64_t sequences = 0;                  // address of the out-of-line code, as the ELF counts
    std::vector<uint32_t> moved;            // that code
    unsigned odd_frames = 0;                // frame descriptions that name x18 or a frame in another register than x29 and SP
    std::vector<std::string> notes;

    const uint8_t *at(uint64_t vaddr, uint64_t bytes) const {
        for (const Load &l : loads)
            if (vaddr >= l.vaddr && vaddr - l.vaddr <= l.size && bytes <= l.size - (vaddr - l.vaddr))
                return reinterpret_cast<const uint8_t *>(elf_bytes->getBufferStart()) + l.offset + (vaddr - l.vaddr);
        return nullptr;
    }
    uint32_t word(uint64_t vaddr) const {
        const uint8_t *p = at(vaddr, 4);
        return p ? support::endian::read32le(p) : 0;
    }
    uint32_t now(uint64_t vaddr) const { return support::endian::read32le(&image[vaddr]); }
    bool moved_code(int64_t address) const { return address >= sequences && address < sequences + int64_t(moved.size()) * 4 && !(address & 3); }
};

static uint64_t uleb(const uint8_t *&p) { unsigned n; uint64_t v = decodeULEB128(p, &n); return p += n, v; }

// The landing pads of one language-specific data area (Itanium C++ ABI). Encodings beside udata4 and uleb128 are refused.
static void landing_pads(const Library &l, uint64_t area, uint64_t start, std::vector<uint64_t> &out) {
    const uint8_t *p = l.at(area, 4);
    if (!p) die("a data area outside the file");
    uint64_t base = start;
    if (*p++ != 0xff) die("landing pads from another base");
    if (*p++ != 0xff) (void)uleb(p);
    const uint8_t encoding = *p++;
    const uint64_t length = uleb(p);
    auto value = [&]() -> uint64_t {
        if (encoding == 1) return uleb(p);
        if (encoding == 3) return p += 4, support::endian::read32le(p - 4);
        die("call sites in another form");
    };
    for (const uint8_t *end = p + length; p < end;) {
        value(), value();
        if (const uint64_t pad = value()) out.push_back(base + pad);
        (void)uleb(p);
    }
}

static void open(Library &l) {
    auto read = [](const std::string &path) {
        auto file = MemoryBuffer::getFile(path);
        if (!file) die(path + ": " + file.getError().message());
        return std::move(*file);
    };
    l.elf_bytes = read(l.elf), l.dylib_bytes = read(l.dylib);
    auto object = object::ObjectFile::createObjectFile(l.elf_bytes->getMemBufferRef());
    if (!object) die(toString(object.takeError()));
    auto *elf = dyn_cast<object::ELF64LEObjectFile>(object->get());
    if (!elf) die("not a 64-bit ELF");
    auto headers = elf->getELFFile().program_headers();
    if (!headers) die(toString(headers.takeError()));
    uint64_t end = 0;
    for (const auto &h : *headers)
        if (h.p_type == ELF::PT_LOAD) {
            l.loads.push_back({h.p_vaddr, h.p_filesz, h.p_offset, bool(h.p_flags & ELF::PF_X), bool(h.p_flags & ELF::PF_W)});
            end = std::max<uint64_t>(end, h.p_vaddr + h.p_filesz);
        }
    auto code = [&](uint64_t a) { return any_of(l.loads, [&](const Load &s) { return s.code && a >= s.vaddr && a - s.vaddr < s.size; }); };
    uint64_t frame_section = 0;
    for (const auto &s : elf->sections()) {
        auto name = s.getName();
        if (name && *name == ".eh_frame") frame_section = s.getAddress();
        if (name && (*name == ".plt" || *name == ".iplt")) l.plt = s.getAddress(), l.plt_end = l.plt + s.getSize();
    }
    std::map<uint64_t, std::string> places; // GOT place: import
    for (const auto &s : elf->sections()) {
        auto type = object::ELFSectionRef(s).getType();
        if (type != ELF::SHT_RELA) continue;
        auto contents = s.getContents();
        if (!contents) die("relocations outside the file");
        for (size_t i = 0; i + 24 <= contents->size(); i += 24) {
            const char *p = contents->data() + i;
            const uint64_t place = support::endian::read64le(p), addend = support::endian::read64le(p + 16);
            const uint32_t kind = support::endian::read32le(p + 8);
            if (kind == ELF::R_AARCH64_TLSDESC) l.descriptors.insert(place);
            if (kind == ELF::R_AARCH64_JUMP_SLOT || kind == ELF::R_AARCH64_GLOB_DAT) {
                unsigned number = support::endian::read32le(p + 12), n = 0;
                for (const auto &symbol : elf->getDynamicSymbolIterators())
                    if (++n == number) { if (auto name = symbol.getName()) places[place] = name->str(); break; }
            }
            if (kind == ELF::R_AARCH64_RELATIVE && code(addend)) l.stored.push_back(addend);
        }
    }
    llvm::sort(l.stored);
    static const char *const last[] = {"abort", "exit", "_exit", "_Exit", "quick_exit", "longjmp", "_longjmp", "siglongjmp", "__longjmp_chk", "__assert_fail", "__cxa_throw", "__cxa_rethrow",
                                       "_Unwind_Resume", "_ZSt9terminatev", "__stack_chk_fail", "__cxa_bad_cast", "__cxa_bad_typeid", "__cxa_throw_bad_array_new_length", "__cxa_call_unexpected",
                                       "__cxa_call_terminate", "__cxa_pure_virtual", "pthread_exit", "__chk_fail", "__fortify_fail"};
    for (uint64_t a = l.plt; a + 12 <= l.plt_end; a += 4) { // ADRP x16, LDR x17
        const uint32_t page = l.word(a), load = l.word(a + 4);
        if ((page & 0x9f00001f) != 0x90000010 || (load & 0xffc003ff) != 0xf9400211) continue;
        const int64_t pages = int64_t(int32_t((page >> 5 & 0x7ffff) << 13)) >> 11 | (page >> 29 & 3);
        auto found = places.find((a & ~uint64_t(4095)) + uint64_t(pages * 4096) + (load >> 10 & 0xfff) * 8);
        if (found == places.end()) continue;
        const std::string &name = found->second;
        if (is_contained(last, name) || StringRef(name).starts_with("_ZSt") && StringRef(name).contains("__throw_")) l.ends.insert(a), l.ends.insert(a - 4); // with BTI before it
    }
    auto context = DWARFContext::create(*elf);
    auto frames = context->getEHFrame();
    if (!frames) die(toString(frames.takeError()));
    for (const dwarf::FrameEntry &entry : (*frames)->entries()) {
        const auto *f = dyn_cast<dwarf::FDE>(&entry);
        if (!f || !f->getAddressRange()) continue;
        const uint64_t start = f->getInitialLocation();
        l.ranges.push_back({start, start + f->getAddressRange()});
        // A pointer of zero says that there is no area; LLVM adds the place of the pointer to it all the same.
        if (auto area = f->getLSDAAddress(); area && *area && *area != frame_section + f->getOffset() + 17) landing_pads(l, *area, start, l.landings);
        auto rows = dwarf::createUnwindTable(f);
        if (!rows) die(toString(rows.takeError()));
        bool odd = false;
        for (const dwarf::UnwindRow &row : *rows) {
            const auto &cfa = row.getCFAValue();
            odd |= cfa.getLocation() != dwarf::UnwindLocation::RegPlusOffset || (cfa.getRegister() != 29 && cfa.getRegister() != 31);
            odd |= row.getRegisterLocations().hasLocations() && row.getRegisterLocations().getRegisterLocation(18).has_value();
            for (unsigned r = 0; r < 31; ++r)
                if (auto where = row.getRegisterLocations().getRegisterLocation(r))
                    odd |= where->getLocation() == dwarf::UnwindLocation::RegPlusOffset;
        }
        l.odd_frames += odd;
    }
    llvm::sort(l.ranges);
    l.ranges.erase(std::unique(l.ranges.begin(), l.ranges.end()), l.ranges.end());
    for (size_t i = 1; i < l.ranges.size(); ++i)
        if (l.ranges[i].first < l.ranges[i - 1].second) die("functions that overlap at 0x" + Twine::utohexstr(l.ranges[i].first));
    llvm::sort(l.landings);
    l.landings.erase(std::unique(l.landings.begin(), l.landings.end()), l.landings.end());

    // The dylib: its segments and struct ready_aot_image.
    auto mach = object::ObjectFile::createMachOObjectFile(l.dylib_bytes->getMemBufferRef());
    if (!mach) die(toString(mach.takeError()));
    uint64_t constant = 0;
    for (const auto &s : (*mach)->symbols()) {
        auto name = s.getName();
        if (name && *name == "_ready_aot_image") constant = cantFail(s.getAddress());
    }
    struct Piece { uint64_t address, size, offset; };
    std::vector<Piece> pieces;
    for (const auto &c : (*mach)->load_commands())
        if (c.C.cmd == MachO::LC_SEGMENT_64) {
            const auto s = (*mach)->getSegment64LoadCommand(c);
            pieces.push_back({s.vmaddr, s.filesize, s.fileoff});
        }
    auto from = [&](uint64_t address, uint64_t bytes) -> const uint8_t * {
        for (const Piece &p : pieces)
            if (address >= p.address && address - p.address <= p.size && bytes <= p.size - (address - p.address))
                return reinterpret_cast<const uint8_t *>(l.dylib_bytes->getBufferStart()) + p.offset + (address - p.address);
        die("the dylib has nothing at 0x" + Twine::utohexstr(address));
    };
    const uint8_t *about = from(constant, 96);
    if (support::endian::read32le(about) != 0x544f4152 || support::endian::read32le(about + 8) != 508) die("no ready_aot_image");
    const int64_t base = int64_t(constant) + int64_t(support::endian::read64le(about + 48));
    const uint64_t bytes = support::endian::read64le(about + 80);
    const uint64_t begin = constant + support::endian::read64le(about + 72);
    l.sequences = int64_t(begin) - base;
    if (bytes) {
        const uint8_t *p = from(begin, bytes);
        for (uint64_t i = 0; i < bytes; i += 4) l.moved.push_back(support::endian::read32le(p + i));
    }
    l.image.resize(end + 8);
    for (const Load &s : l.loads)
        if (s.size) memcpy(&l.image[s.vaddr], from(uint64_t(base + int64_t(s.vaddr)), s.size), s.size);
}

// ---------------------------------------------------------------------------------------------- the library's functions
enum : int32_t { NOBODY = -1, OUTSIDE = -2, DESCRIPTOR = -3, UNKNOWN = -4 };
struct Step { uint32_t use, define; int32_t callee; }; // registers read before they are written, then the call
struct Leaves { uint64_t target; int32_t function; };  // a jump out of the function
enum class Way : uint8_t { NONE, RETURN, REGISTER, UNKNOWN };
struct Piece { uint32_t first, end; uint32_t step, steps; std::vector<uint32_t> next; std::vector<Leaves> leaves; Way way; };
struct Function {
    uint64_t start = 0, end = 0;
    std::vector<Step> steps;
    std::vector<Piece> pieces;
    std::map<uint32_t, std::vector<uint32_t>> tables; // jump: destinations
    std::set<uint32_t> open_tables;                   // without a comparison: they can have destinations too many
    std::vector<uint64_t> table_starts;
    std::vector<uint32_t> entries;                    // where others come in: jumps, landing pads
    std::vector<int32_t> callees;                     // called or jumped to
    std::vector<uint32_t> descriptors;                // calls of TLS descriptors
    uint32_t writes = 0;      // registers that it or anything it calls changes somewhere
    uint32_t may_write = 0;   // the same, and all that a call may change where something is not known
    uint32_t reads = 0;       // x0 to x18 of the caller's that it may read, by the ways through its code
    uint32_t takes = LOW;     // those of `reads` that all its direct callers can have set
    std::map<uint64_t, uint32_t> entry_reads;
    uint32_t needed = 0;      // x0 to x18 that callers read after it returns
    uint32_t new_writes = 0;  // `writes` of the translation; bit 18 is the slot
    uint32_t other = 0;       // x0 to x18 that can differ when the translation returns
    bool changed = false;
    bool returns = true;
    std::set<uint32_t> last_calls; // calls that do not come back
};

struct Wrong { uint64_t at; std::string why; uint32_t registers = 0; };
struct Failure { Wrong error; };

struct Analysis {
    Library &l;
    bool random = false;
    std::vector<Function> functions;
    std::unordered_map<uint64_t, int32_t> index;
    std::vector<std::unique_ptr<Decoder>> decoders;
    std::atomic<uint64_t> tables{0}, unread_tables{0}, descriptor_calls{0}, unlike_descriptors{0}, like_descriptors{0};

    explicit Analysis(Library &library) : l(library) {
        for (int i = 0; i < 4; ++i) decoders.push_back(std::make_unique<Decoder>());
        functions.resize(l.ranges.size());
        for (size_t i = 0; i < functions.size(); ++i) {
            functions[i].start = l.ranges[i].first, functions[i].end = l.ranges[i].second;
            index[l.ranges[i].first] = int32_t(i);
        }
    }
    void spread(size_t count, const std::function<void(size_t, Decoder &)> &work) {
        std::atomic<size_t> next{0};
        std::vector<std::thread> threads;
        for (auto &d : decoders)
            threads.emplace_back([&] {
                for (size_t from; (from = next.fetch_add(32)) < count;)
                    for (size_t i = from; i < std::min(count, from + 32); ++i) work(i, *d);
            });
        for (auto &t : threads) t.join();
    }
    int32_t containing(uint64_t a) const {
        auto i = std::upper_bound(l.ranges.begin(), l.ranges.end(), std::make_pair(a, UINT64_MAX));
        if (i == l.ranges.begin()) return NOBODY;
        --i;
        return a < i->second ? int32_t(i - l.ranges.begin()) : NOBODY;
    }

    // The destinations of `br` at `jump`: anchor + (table[index] << shift). Definitions are searched backwards along
    // every way known so far. Nothing when it does not look like a table.
    std::optional<std::vector<uint32_t>> table(const Function &f, const std::vector<const Word *> &w, uint32_t jump, const std::multimap<uint32_t, uint32_t> &jumps, Decoder &d, bool &looks_like_one, uint64_t &where, bool &compared) const {
        auto word = [&](uint32_t i) { return l.word(f.start + 4 * uint64_t(i)); };
        auto defines = [&](uint32_t before, unsigned r) {
            std::vector<int64_t> found;
            std::set<uint32_t> seen;
            std::vector<uint32_t> work{before};
            while (!work.empty()) {
                const uint32_t p = work.back();
                work.pop_back();
                if (!seen.insert(p).second) continue;
                for (auto [i, end] = jumps.equal_range(p); i != end; ++i) work.push_back(i->second);
                if (!p) continue;
                const Word &x = *w[p - 1];
                if (x.flow != NEXT && x.flow != BRANCH && x.flow != CALL && x.flow != CALL_REGISTER) continue;
                if ((x.writes | (x.flow == CALL || x.flow == CALL_REGISTER ? LOW : 0)) & bit(r)) found.push_back(p - 1);
                else work.push_back(p - 1);
            }
            return found;
        };
        auto define = [&](uint32_t before, unsigned r) -> int64_t {
            const auto found = defines(before, r);
            return found.size() == 1 ? found[0] : -1;
        };
        // An address made by ADR, or ADRP and ADD, or kept in another register. FROM: made by this very instruction.
        constexpr uint32_t FROM = UINT32_C(1) << 31;
        std::function<std::optional<uint64_t>(uint32_t, unsigned, int)> address = [&](uint32_t before, unsigned r, int depth) -> std::optional<uint64_t> {
            if (depth > 6) return {};
            const auto all = before & FROM ? std::vector<int64_t>{int64_t(before & ~FROM)} : defines(before, r);
            if (all.empty()) return {};
            if (all.size() > 1) { // what is known of them must be one address: the others come along ways that are not taken
                std::set<uint64_t> values;
                for (int64_t i : all) if (auto v = address(uint32_t(i) | FROM, r, depth + 1)) values.insert(*v);
                return values.size() == 1 ? std::optional(*values.begin()) : std::nullopt;
            }
            const int64_t i = all[0];
            const Word &x = *w[size_t(i)];
            const uint32_t raw = word(uint32_t(i));
            const uint64_t here = f.start + 4 * uint64_t(i);
            if (x.opcode == d.ADR) return here + uint64_t(x.distance);
            if (x.opcode == d.ADRP) return (here & ~uint64_t(4095)) + uint64_t(x.distance);
            if (x.opcode == d.ADDXri) {
                auto base = address(uint32_t(i), raw >> 5 & 31, depth + 1);
                if (base) return *base + (uint64_t(raw >> 10 & 0xfff) << (raw >> 22 & 1 ? 12 : 0));
            }
            if (x.opcode == d.ORRXrs && (raw & 0xffe0ffe0) == 0xaa0003e0) return address(uint32_t(i), raw >> 16 & 31, depth + 1);
            if (x.opcode == d.LDRXui && (raw >> 5 & 31) == 31) { // kept on the stack: the only store to that place
                const uint32_t place = (raw >> 10 & 0xfff) * 8;
                std::optional<uint64_t> kept;
                unsigned stores = 0;
                for (uint32_t j = 0; j < w.size(); ++j) {
                    const uint32_t s = word(j);
                    if (!w[j]->store || (s >> 5 & 31) != 31) continue;
                    if (w[j]->opcode == d.STRXui && (s >> 10 & 0xfff) * 8 == place) ++stores, kept = address(j, s & 31, depth + 1);
                    if (w[j]->opcode == d.STPXi) {
                        const int32_t first = (int32_t(s << 10) >> 25) * 8;
                        if (first == int32_t(place)) ++stores, kept = address(j, s & 31, depth + 1);
                        if (first + 8 == int32_t(place)) ++stores, kept = address(j, s >> 10 & 31, depth + 1);
                    }
                }
                if (stores == 1) return kept;
            }
            return {};
        };
        looks_like_one = false;
        const int64_t sum = define(jump, word(jump) >> 5 & 31);
        if (sum < 0) return {};
        const uint32_t add = word(uint32_t(sum));
        unsigned shift, extend = 8;
        if ((add & 0xffe00000) == 0x8b200000) extend = add >> 13 & 7, shift = add >> 10 & 7;
        else if ((add & 0xffe00000) == 0x8b000000) shift = add >> 10 & 63;
        else return {};
        looks_like_one = true;
        for (int side = 0; side < 2; ++side) {
            const unsigned entry = side ? add >> 5 & 31 : add >> 16 & 31, anchor = side ? add >> 16 & 31 : add >> 5 & 31;
            const int64_t load = define(uint32_t(sum), entry);
            if (load < 0) continue;
            const uint32_t raw = word(uint32_t(load));
            // Loads of a general register with a register offset
            if ((raw & 0x3f200c00) != 0x38200800 || (raw >> 22 & 3) == 0) continue;
            const unsigned size = raw >> 30, scaled = raw >> 12 & 1 ? size : 0;
            const bool sign = raw >> 23 & 1;
            if (scaled != size) continue;
            auto from = address(uint32_t(sum), anchor, 0), place = address(uint32_t(load), raw >> 5 & 31, 0);
            if (!from || !place) continue;
            // The comparison before the load
            const unsigned selector = raw >> 16 & 31;
            uint64_t bound = UINT64_MAX;
            unsigned followed = selector;
            for (int64_t i = load - 1; i >= 0 && i > load - 200; --i) {
                const uint32_t c = word(uint32_t(i));
                if ((c & 0x7f80001f) == 0x7100001f && (c >> 5 & 31) == followed) {
                    for (int64_t j = i + 1; j <= load && j < i + 40; ++j) {
                        const uint32_t b = word(uint32_t(j));
                        if ((b & 0xff000010) != 0x54000000) continue;
                        const uint64_t limit = uint64_t(c >> 10 & 0xfff) << (c >> 22 & 1 ? 12 : 0);
                        const unsigned condition = b & 15;
                        if (condition == 8 || condition == 9) bound = limit + 1;
                        else if (condition == 2 || condition == 3) bound = limit;
                        break;
                    }
                    if (bound != UINT64_MAX) break;
                }
                if ((c & 0x7fe0ffe0) == 0x2a0003e0 && (c & 31) == followed) followed = c >> 16 & 31;
            }
            compared = bound != UINT64_MAX;
            // Without a comparison the compiler knew that every value has an entry: the table ends where the next one begins.
            where = *place;
            const auto after = std::upper_bound(table_starts.begin(), table_starts.end(), *place);
            uint64_t last = std::min<uint64_t>(bound, 4096);
            if (bound == UINT64_MAX && after != table_starts.end()) last = std::min(last, (*after - *place + (uint64_t(1) << size) - 1) >> size);
            std::vector<uint32_t> out;
            for (uint64_t i = 0; i < last; ++i) {
                const uint8_t *p = l.at(*place + (i << size), uint64_t(1) << size);
                if (!p) return {};
                uint64_t v = size == 0 ? *p : size == 1 ? support::endian::read16le(p) : size == 2 ? support::endian::read32le(p) : support::endian::read64le(p);
                if (sign) v = uint64_t(SignExtend64(v, 8u << size));
                switch (extend) {
                case 0: v &= 0xff; break;
                case 1: v &= 0xffff; break;
                case 2: v &= 0xffffffff; break;
                case 4: v = uint64_t(int64_t(int8_t(v))); break;
                case 5: v = uint64_t(int64_t(int16_t(v))); break;
                case 6: v = uint64_t(int64_t(int32_t(v))); break;
                }
                const uint64_t target = *from + (v << shift);
                if (target < f.start || target >= f.end || target & 3) {
                    if (target == f.end && bound != UINT64_MAX) continue; // "cannot happen"
                    break; // the comparison was another one's
                }
                out.push_back(uint32_t((target - f.start) / 4));
            }
            if (out.empty()) continue;
            llvm::sort(out);
            out.erase(std::unique(out.begin(), out.end()), out.end());
            return out;
        }
        return {};
    }

    std::vector<const Word *> words(const Function &f, Decoder &d) const {
        std::vector<const Word *> w;
        for (uint64_t a = f.start; a < f.end; a += 4) {
            w.push_back(&d(l.word(a)));
            if (!w.back()->known) die("unknown word at 0x" + Twine::utohexstr(a));
        }
        return w;
    }

    // Whether control can come to a return or to a jump out of the function, when calls of functions that do not return
    // end the way. Fills last_calls.
    bool comes_back(Function &f, Decoder &d) const {
        f.last_calls.clear();
        for (uint32_t i = 0; i < (f.end - f.start) / 4; ++i) {
            const uint32_t raw = l.word(f.start + 4 * uint64_t(i));
            if (raw >> 26 != 0x25) continue; // BL
            const uint64_t t = f.start + 4 * uint64_t(i) + uint64_t(d(raw).distance);
            auto found = index.find(t);
            if (found != index.end() ? !functions[size_t(found->second)].returns : l.ends.count(t)) f.last_calls.insert(i);
        }
        std::vector<bool> reached(f.pieces.size());
        std::vector<uint32_t> work{0};
        for (size_t p = 0; p < f.pieces.size(); ++p) if (is_contained(f.entries, f.pieces[p].first)) work.push_back(uint32_t(p));
        while (!work.empty()) {
            const uint32_t p = work.back();
            work.pop_back();
            if (reached[p]) continue;
            reached[p] = true;
            const Piece &piece = f.pieces[p];
            const auto ends = f.last_calls.lower_bound(piece.first);
            if (ends != f.last_calls.end() && *ends < piece.end) continue;
            if (piece.way != Way::NONE) return true;
            for (const Leaves &e : piece.leaves) if (e.function < 0 ? !l.ends.count(e.target) : functions[size_t(e.function)].returns || functions[size_t(e.function)].start != e.target) return true;
            work.insert(work.end(), piece.next.begin(), piece.next.end());
        }
        return false;
    }

    void read(Function &f, Decoder &d, const std::vector<uint64_t> &entered) {
        const auto w = words(f, d);
        const uint32_t count = uint32_t(w.size());
        auto inside = [&](uint64_t a) { return a >= f.start && a < f.end; };
        std::vector<bool> leads(count + 1);
        leads[0] = true;
        f.entries.clear(), f.tables.clear(), f.open_tables.clear(), f.table_starts.clear(), f.descriptors.clear(), f.steps.clear(), f.pieces.clear(), f.callees.clear();
        for (auto i = std::upper_bound(entered.begin(), entered.end(), f.start); i != entered.end() && *i < f.end; ++i)
            f.entries.push_back(uint32_t((*i - f.start) / 4)), leads[f.entries.back()] = true;
        // An address of a label can only be stored by a relocation or made by ADR and ADRP.
        const auto s = std::upper_bound(l.stored.begin(), l.stored.end(), f.start);
        const bool labels = s != l.stored.end() && *s < f.end;
        std::set<uint32_t> unread;
        std::multimap<uint32_t, uint32_t> jumps; // destination, jump
        for (uint32_t i = 0; i < count; ++i)
            if (w[i]->flow == JUMP || w[i]->flow == BRANCH)
                if (const uint64_t t = f.start + 4 * uint64_t(i) + uint64_t(w[i]->distance); inside(t)) jumps.emplace(uint32_t((t - f.start) / 4), i);
        for (const auto &[from, to] : f.tables) for (uint32_t t : to) jumps.emplace(t, from); // of the reading before
        std::map<unsigned, uint64_t> constant; // registers with an address in them, in the order of the code
        std::set<unsigned> resolver;           // registers with the function of a TLS descriptor
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t here = f.start + 4 * uint64_t(i);
            const Word &x = *w[i];
            const uint32_t raw = l.word(here);
            if (x.flow == JUMP || x.flow == BRANCH) {
                if (const uint64_t t = here + uint64_t(x.distance); inside(t)) leads[(t - f.start) / 4] = true;
            }
            if (x.flow == JUMP_REGISTER) {
                bool like = false;
                uint64_t where = 0;
                bool compared = false;
                auto t = table(f, w, i, jumps, d, like, where, compared);
                if (t && !compared) f.open_tables.insert(i);
                if (where) f.table_starts.push_back(where);
                if (t) {
                    for (uint32_t to : *t) leads[to] = true;
                    f.tables[i] = *t, ++tables;
                } else if (like || labels) unread.insert(i), ++unread_tables;
            }
            if ((x.flow != NEXT && x.flow != CALL && x.flow != CALL_REGISTER) || f.last_calls.count(i)) leads[i + 1] = true;
            // TLS descriptors, by their relocations
            if (x.flow == CALL_REGISTER) {
                const bool is = resolver.count(raw >> 5 & 31);
                const bool looks = i >= 2 && (l.word(here - 4) & 0xff8003ff) == 0x91000000 && (l.word(here - 8) & 0xffc003e0) == 0xf9400000 &&
                                   (l.word(here - 8) & 31) == (raw >> 5 & 31);
                if (is) f.descriptors.push_back(i), ++descriptor_calls;
                if (is && !looks) ++unlike_descriptors;
                if (looks && !is) ++like_descriptors;
            }
            std::optional<uint64_t> made;
            bool resolves = false;
            if (x.opcode == d.ADRP) made = (here & ~uint64_t(4095)) + uint64_t(x.distance);
            if (x.opcode == d.ADDXri && constant.count(raw >> 5 & 31)) made = constant[raw >> 5 & 31] + (uint64_t(raw >> 10 & 0xfff) << (raw >> 22 & 1 ? 12 : 0));
            if (x.opcode == d.LDRXui && constant.count(raw >> 5 & 31)) resolves = l.descriptors.count(constant[raw >> 5 & 31] + (raw >> 10 & 0xfff) * 8);
            uint32_t gone = x.writes | (x.flow == CALL || x.flow == CALL_REGISTER ? LOW : 0);
            for (unsigned r = 0; r < 31; ++r)
                if (gone & bit(r)) constant.erase(r), resolver.erase(r);
            if (made && (raw & 31) < 31) constant[raw & 31] = *made;
            if (resolves && (raw & 31) < 31) resolver.insert(raw & 31);
        }
        std::vector<uint32_t> piece_of(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (leads[i]) f.pieces.push_back({i, i, 0, 0, {}, {}, Way::NONE});
            piece_of[i] = uint32_t(f.pieces.size() - 1), f.pieces.back().end = i + 1;
        }
        uint32_t writes = 0;
        for (Piece &p : f.pieces) {
            p.step = uint32_t(f.steps.size());
            Step s{0, 0, NOBODY};
            for (uint32_t i = p.first; i < p.end; ++i) {
                const Word &x = *w[i];
                s.use |= x.reads & LOW & ~s.define, s.define |= x.writes & LOW;
                writes |= x.writes & ~SP;
                if (x.flow == CALL || x.flow == CALL_REGISTER) {
                    s.callee = OUTSIDE;
                    if (x.flow == CALL) {
                        const uint64_t t = f.start + 4 * uint64_t(i) + uint64_t(x.distance);
                        auto found = index.find(t);
                        if (found != index.end()) s.callee = found->second, f.callees.push_back(found->second);
                        else if (t < l.plt || t >= l.plt_end) s.callee = UNKNOWN;
                    } else if (is_contained(f.descriptors, i)) s.callee = DESCRIPTOR;
                    f.steps.push_back(s), s = {0, 0, NOBODY};
                }
            }
            f.steps.push_back(s);
            p.steps = uint32_t(f.steps.size()) - p.step;
            const uint32_t last = p.end - 1;
            const Word &x = *w[last];
            auto goes = [&](uint64_t t) {
                if (inside(t)) return p.next.push_back(piece_of[(t - f.start) / 4]);
                auto found = index.find(t);
                if (t == f.end && found == index.end()) return; // behind the last instruction: the compiler's "cannot happen"
                int32_t who = found != index.end() ? found->second : t >= l.plt && t < l.plt_end ? OUTSIDE : containing(t);
                p.leaves.push_back({t, who == NOBODY ? UNKNOWN : who});
                if (who >= 0) f.callees.push_back(who);
            };
            const bool falls = (x.flow == NEXT || x.flow == BRANCH || x.flow == CALL || x.flow == CALL_REGISTER) && !f.last_calls.count(last);
            if (x.flow == JUMP || x.flow == BRANCH) goes(f.start + 4 * uint64_t(last) + uint64_t(x.distance));
            if (x.flow == RETURN) p.way = Way::RETURN;
            if (x.flow == JUMP_REGISTER) {
                if (auto t = f.tables.find(last); t != f.tables.end()) for (uint32_t to : t->second) p.next.push_back(piece_of[to]);
                else p.way = unread.count(last) ? Way::UNKNOWN : Way::REGISTER;
            }
            if (falls) {
                if (last + 1 < count) p.next.push_back(piece_of[last + 1]);
                else if (x.flow == NEXT || x.flow == BRANCH) p.way = Way::UNKNOWN;
            }
            llvm::sort(p.next);
            p.next.erase(std::unique(p.next.begin(), p.next.end()), p.next.end());
        }
        llvm::sort(f.callees);
        f.callees.erase(std::unique(f.callees.begin(), f.callees.end()), f.callees.end());
        // What it can change itself or through what this library does not show.
        for (const Step &s : f.steps)
            if (s.callee == OUTSIDE) writes |= LOW;
        for (const Piece &p : f.pieces) {
            if (p.way == Way::REGISTER) writes |= LOW;
            for (const Leaves &e : p.leaves) if (e.function == OUTSIDE) writes |= LOW;
        }
        f.writes = f.may_write = writes;
        for (const Step &s : f.steps) if (s.callee == UNKNOWN) f.may_write |= LOW;
        for (const Piece &p : f.pieces) {
            if (p.way == Way::UNKNOWN) f.may_write |= LOW;
            for (const Leaves &e : p.leaves) if (e.function < 0) f.may_write |= LOW;
        }
        f.changed = false;
        for (uint64_t a = f.start; a < f.end; a += 4) f.changed |= l.word(a) != l.now(a);
    }

    uint32_t kills(int32_t callee) const {
        return callee >= 0 ? functions[size_t(callee)].writes & LOW : callee == OUTSIDE ? LOW : callee == DESCRIPTOR ? 1 : 0;
    }
    uint32_t arguments(int32_t callee) const {
        return callee >= 0 ? functions[size_t(callee)].reads & functions[size_t(callee)].takes : callee == OUTSIDE ? PARAMETERS : callee == DESCRIPTOR ? 1 : LOW;
    }
    uint32_t at_target(const Leaves &e) const {
        if (e.function == OUTSIDE) return PARAMETERS;
        if (e.function < 0) return LOW;
        const Function &g = functions[size_t(e.function)];
        if (e.target == g.start) return g.reads;
        auto found = g.entry_reads.find(e.target);
        return found == g.entry_reads.end() ? 0 : found->second;
    }
    uint32_t leaving(const Piece &p, uint32_t needed) const {
        uint32_t live = p.way == Way::NONE ? 0 : needed;
        if (p.way == Way::REGISTER) live |= PARAMETERS;
        if (p.way == Way::UNKNOWN) live |= LOW;
        for (const Leaves &e : p.leaves) live |= at_target(e) | (needed & ~kills(e.function));
        return live;
    }
    // Live registers of x0 to x18 at the start of each piece, when `needed` are read after a return. `after` gets those
    // behind each call.
    std::vector<uint32_t> live(const Function &f, uint32_t needed, std::vector<std::pair<int32_t, uint32_t>> *after) const {
        std::vector<uint32_t> in(f.pieces.size());
        auto through = [&](const Piece &p, uint32_t now, bool tell) {
            for (uint32_t s = p.steps; s-- > 0;) {
                const Step &step = f.steps[p.step + s];
                if (step.callee != NOBODY) {
                    if (tell && step.callee >= 0) after->push_back({step.callee, now & ~(kills(step.callee) & ~PARAMETERS)});
                    now = (now & ~kills(step.callee)) | arguments(step.callee);
                }
                now = (now & ~step.define) | step.use;
            }
            return now;
        };
        for (bool more = true; more;) {
            more = false;
            for (size_t i = f.pieces.size(); i-- > 0;) {
                uint32_t out = leaving(f.pieces[i], needed);
                for (uint32_t n : f.pieces[i].next) out |= in[n];
                const uint32_t now = through(f.pieces[i], out, false);
                if (now != in[i]) in[i] = now, more = true;
            }
        }
        if (after)
            for (const Piece &p : f.pieces) {
                uint32_t out = leaving(p, needed);
                for (uint32_t n : p.next) out |= in[n];
                (void)through(p, out, true);
            }
        return in;
    }

    void library() {
        std::mutex lock;
        std::vector<uint64_t> entered(l.landings);
        spread(functions.size(), [&](size_t i, Decoder &d) { read(functions[i], d, l.landings); });
        for (const Function &f : functions)
            for (const Piece &p : f.pieces)
                for (const Leaves &e : p.leaves)
                    if (e.function >= 0 && functions[size_t(e.function)].start != e.target) entered.push_back(e.target);
        llvm::sort(entered);
        entered.erase(std::unique(entered.begin(), entered.end()), entered.end());
        for (const Function &f : functions) table_starts.insert(table_starts.end(), f.table_starts.begin(), f.table_starts.end());
        llvm::sort(table_starts);
        {
            tables = 0, unread_tables = 0, descriptor_calls = 0, unlike_descriptors = 0, like_descriptors = 0;
            spread(functions.size(), [&](size_t i, Decoder &d) { read(functions[i], d, entered); });
        }
        for (bool more = true; more;) {
            std::atomic<bool> found{false};
            spread(functions.size(), [&](size_t i, Decoder &d) {
                if (functions[i].returns && !comes_back(functions[i], d)) functions[i].returns = false, found = true;
            });
            more = found;
        }
        spread(functions.size(), [&](size_t i, Decoder &d) {
            (void)comes_back(functions[i], d);
            if (functions[i].last_calls.empty()) return;
            read(functions[i], d, entered); // and again without the ways behind those calls
        });
        callers.assign(functions.size(), {});
        for (size_t i = 0; i < functions.size(); ++i)
            for (int32_t c : functions[i].callees) callers[size_t(c)].push_back(int32_t(i));
        to_callers([](Function &caller, const Function &callee) {
            const uint32_t all = caller.writes | (callee.writes & LOW), may = caller.may_write | (callee.may_write & LOW);
            const bool more = all != caller.writes || may != caller.may_write;
            caller.writes = all, caller.may_write = may;
            return more;
        });
        // A way through the code need not be possible: a variable that is set in the first round of a loop and read from the
        // second on looks like an argument. An argument in x9 to x18 is one only when every direct caller can have set it.
        // A part of a function that was laid elsewhere is jumped to, not called: there all of `reads` counts.
        for (int round = 0; round < 3; ++round) {
            for (Function &f : functions) f.reads = f.needed = 0, f.entry_reads.clear();
            readings();
            if (!refute()) break;
        }
        for (Function &f : functions) {
            f.reads = f.needed = 0, f.entry_reads.clear();
            if (random) f.takes = PARAMETERS;
        }
        readings();
    }
    bool refute() {
        std::vector<std::atomic<uint32_t>> unset(functions.size());
        std::atomic<bool> any{false};
        for (bool more = true; more;) {
            more = false;
            spread(functions.size(), [&](size_t i, Decoder &) {
                const Function &f = functions[i];
                std::vector<uint32_t> in(f.pieces.size());
                std::vector<bool> reached(f.pieces.size());
                std::vector<uint32_t> work{0};
                in[0] = callers[i].empty() ? PARAMETERS : f.reads & f.takes | PARAMETERS, reached[0] = true;
                for (size_t p = 0; p < f.pieces.size(); ++p) if (is_contained(f.entries, f.pieces[p].first)) in[p] = LOW, reached[p] = true, work.push_back(uint32_t(p));
                while (!work.empty()) {
                    const Piece &p = f.pieces[work.back()];
                    uint32_t now = in[work.back()];
                    work.pop_back();
                    for (uint32_t s = 0; s < p.steps; ++s) {
                        const Step &step = f.steps[p.step + s];
                        now |= step.define;
                        if (step.callee == NOBODY) continue;
                        if (step.callee >= 0) unset[size_t(step.callee)] |= functions[size_t(step.callee)].reads & ~now & LOW & ~PARAMETERS;
                        now &= ~kills(step.callee);
                    }
                    for (uint32_t n : p.next)
                        if (!reached[n] || now & ~in[n]) reached[n] = true, in[n] |= now, work.push_back(n);
                }
            });
            for (size_t i = 0; i < functions.size(); ++i)
                if (const uint32_t gone = unset[i] & functions[i].takes) functions[i].takes &= ~gone, more = true, any = true;
        }
        return any;
    }
    // What functions read of their callers and what callers read of them, until nothing is added
    void readings() {
        std::mutex lock;
        std::vector<size_t> work(functions.size());
        for (size_t i = 0; i < work.size(); ++i) work[i] = i;
        while (!work.empty()) {
            std::vector<uint8_t> dirty(functions.size());
            spread(work.size(), [&](size_t n, Decoder &) {
                const size_t i = work[n];
                std::vector<std::pair<int32_t, uint32_t>> after;
                    Function &f = functions[i];
                (void)live(f, RESULTS | f.needed, &after);
                const auto in = live(f, 0, nullptr); // what it reads itself; what it only hands through is its callers' matter
                for (const Piece &p : f.pieces)
                    for (const Leaves &e : p.leaves) if (e.function >= 0) after.push_back({e.function, f.needed});
                std::lock_guard<std::mutex> hold(lock);
                bool more = in[0] & ~f.reads;
                f.reads |= in[0];
                for (uint32_t e : f.entries)
                    for (size_t p = 0; p < f.pieces.size(); ++p)
                        if (f.pieces[p].first == e) {
                            uint32_t &r = f.entry_reads[f.start + 4 * uint64_t(e)];
                            more |= (in[p] & ~r) != 0, r |= in[p];
                        }
                if (more) for (int32_t c : callers[i]) dirty[size_t(c)] = 1;
                for (auto [callee, now] : after) {
                    Function &g = functions[size_t(callee)];
                    if (now & ~g.needed) g.needed |= now, dirty[size_t(callee)] = 1;
                }
            });
            work.clear();
            for (size_t i = 0; i < dirty.size(); ++i) if (dirty[i]) work.push_back(i);
        }
    }
    // Where a function first reads a register of its caller. For people.
    void argument(int32_t f, uint32_t set, Decoder &d, int depth) const {
        const Function &g = functions[size_t(f)];
        const auto w = words(g, d);
        std::vector<int32_t> from(g.pieces.size(), -1);
        std::vector<uint32_t> work{0};
        from[0] = 0;
        while (!work.empty()) {
            const uint32_t p = work.front();
            work.erase(work.begin());
            bool open = true;
            for (uint32_t at = g.pieces[p].first; open && at < g.pieces[p].end; ++at) {
                const uint64_t here = g.start + 4 * uint64_t(at);
                if (w[at]->reads & set) {
                    outs() << "      read at " << format_hex(here, 0) << ", by way of";
                    for (uint32_t q = p; q; q = uint32_t(from[q])) outs() << " " << format_hex(g.start + 4 * uint64_t(g.pieces[q].first), 0);
                    outs() << " " << format_hex(g.start, 0) << "\n";
                    return;
                }
                if (w[at]->flow == CALL) {
                    auto found = index.find(here + uint64_t(w[at]->distance));
                    const int32_t who = found == index.end() ? OUTSIDE : found->second;
                    if (arguments(who) & set) {
                        outs() << "      handed on by the call at " << format_hex(here, 0) << "\n";
                        if (who >= 0 && depth < 6) argument(who, set, d, depth + 1);
                        return;
                    }
                    if (kills(who) & set || g.last_calls.count(at)) open = false;
                } else if ((w[at]->flow == CALL_REGISTER && !is_contained(g.descriptors, at)) || w[at]->writes & set) open = false;
            }
            if (!open) continue;
            if (g.pieces[p].way == Way::UNKNOWN) { outs() << "      unknown jump at " << format_hex(g.start + 4 * uint64_t(g.pieces[p].end - 1), 0) << "\n"; return; }
            for (const Leaves &e : g.pieces[p].leaves)
                if (at_target(e) & set) {
                    outs() << "      handed on by the jump at " << format_hex(g.start + 4 * uint64_t(g.pieces[p].end - 1), 0) << "\n";
                    if (e.function >= 0 && depth < 6) argument(e.function, set, d, depth + 1);
                    return;
                }
            for (uint32_t n : g.pieces[p].next) if (from[n] < 0) from[n] = int32_t(p), work.push_back(n);
        }
    }
    // Who reads a register after a call of `f`: call, reading instruction. For people.
    void readers(int32_t f, uint32_t set, Decoder &d, int depth, std::set<int32_t> &seen) const {
        if (depth > 12 || !seen.insert(f).second) return;
        unsigned told = 0;
        for (int32_t c : callers[size_t(f)]) {
            const Function &g = functions[size_t(c)];
            const auto w = words(g, d);
            for (const Piece &p : g.pieces)
                for (uint32_t i = p.first; i < p.end; ++i) {
                    if (w[i]->flow != CALL || g.start + 4 * uint64_t(i) + uint64_t(w[i]->distance) != functions[size_t(f)].start) continue;
                    std::set<uint32_t> been;
                    std::vector<std::pair<uint32_t, uint32_t>> work{{i + 1, uint32_t(&p - g.pieces.data())}};
                    bool returns = false;
                    while (!work.empty()) {
                        auto [at, piece] = work.back();
                        work.pop_back();
                        bool open = !g.last_calls.count(at - 1);
                        for (; open && at < g.pieces[piece].end; ++at) {
                            if (w[at]->reads & set) {
                                if (told++ < 3) outs() << "    read after the call at " << format_hex(g.start + 4 * uint64_t(i), 0) << " by " << format_hex(g.start + 4 * uint64_t(at), 0) << "\n";
                                open = false;
                            } else if (w[at]->flow == CALL) {
                                auto found = index.find(g.start + 4 * uint64_t(at) + uint64_t(w[at]->distance));
                                const int32_t who = found == index.end() ? OUTSIDE : found->second;
                                if (arguments(who) & set) { if (who >= 0 && told++ < 2) outs() << "    argument of the call at " << format_hex(g.start + 4 * uint64_t(at), 0) << " after " << format_hex(g.start + 4 * uint64_t(i), 0) << "\n", argument(who, set, d, 0); open = false; }
                                if (kills(who) & set || g.last_calls.count(at)) open = false;
                            } else if (w[at]->flow == CALL_REGISTER && !is_contained(g.descriptors, at)) open = false;
                            else if (w[at]->writes & set) open = false;
                        }
                        if (!open) continue;
                        if (g.pieces[piece].way == Way::UNKNOWN && told++ < 3) outs() << "    unknown jump at " << format_hex(g.start + 4 * uint64_t(at - 1), 0) << " after " << format_hex(g.start + 4 * uint64_t(i), 0) << "\n";
                        returns |= g.pieces[piece].way != Way::NONE || !g.pieces[piece].leaves.empty();
                        for (uint32_t n : g.pieces[piece].next) if (been.insert(n).second) work.push_back({g.pieces[n].first, n});
                    }
                    if (returns && (g.needed & set)) readers(c, set, d, depth + 1, seen);
                }
        }
    }
    std::vector<std::vector<int32_t>> callers;
    std::vector<uint64_t> table_starts;
    // Hands what is known of each function to those that call it, until nothing changes.
    template <class Change> void to_callers(Change change) {
        std::vector<int32_t> work(functions.size());
        for (size_t i = 0; i < work.size(); ++i) work[i] = int32_t(i);
        while (!work.empty()) {
            const int32_t i = work.back();
            work.pop_back();
            for (int32_t c : callers[size_t(i)]) if (change(functions[size_t(c)], functions[size_t(i)])) work.push_back(c);
        }
    }
};

// ---------------------------------------------------------------------------------------------- both versions together
constexpr unsigned SLOT = 31, BELOW = 32, PLACES = 34;
constexpr uint32_t THREAD = bit(31); // the place holds TPIDRRO_EL0
struct State {
    std::array<uint32_t, PLACES> has{};
    uint32_t nothing = 0; // registers of the original without a value: a call may have changed them. Any other value is as good.
    static State own() {
        State s;
        for (unsigned r = 0; r < 31; ++r) if (r != 18) s.has[r] = bit(r);
        s.has[SLOT] = bit(18);
        return s;
    }
    bool has_it(unsigned place, unsigned r) const { return (has[place] | nothing) & bit(r); }
    bool holds(unsigned r) const { return has_it(r == 18 ? SLOT : r, r); }
   
    uint32_t other(uint32_t set) const {
        uint32_t out = 0;
        for (unsigned r = 0; r < 31; ++r) if (set & bit(r) && !holds(r)) out |= bit(r);
        return out;
    }
};

struct Counts {
    uint64_t nothings = 0, changed = 0, thread = 0, renamed = 0, branches = 0, never = 0, not_followed = 0, moved = 0, words = 0, cache = 0, unreached_blocks = 0;
};

struct Follow {
    Analysis &a;
    Library &l;
    Decoder &d;
    Function &f;
    std::vector<const Word *> w;
    std::vector<std::optional<State>> at;
    std::vector<uint8_t> leads, waits, seen; // seen: 1 followed, 2 its jump into the sequences, 4 executed in its own place
    std::vector<uint32_t> work;
    std::set<uint32_t> table_ends;
    std::set<size_t> *words_used;
    int64_t other_at = INT64_MIN; // a word that stands for another one
    uint32_t other_word = 0;
    bool nothing_leads = false;
    uint32_t other = 0, writes = 0;
    uint64_t nothings = 0; // reads of a register without a value

    Follow(Analysis &analysis, Decoder &decoder, Function &function, std::set<size_t> *used) : a(analysis), l(analysis.l), d(decoder), f(function), words_used(used) {
        w = a.words(f, d);
        at.resize(w.size()), leads.resize(w.size() + 1), waits.resize(w.size()), seen.resize(w.size());
        for (const Piece &p : f.pieces) leads[p.first] = 1;
    }
    uint64_t address(size_t i) const { return f.start + 4 * uint64_t(i); }
    uint32_t image_word(uint64_t a) const { return int64_t(a) == other_at ? other_word : l.now(a); }
    uint32_t moved_word(size_t i) const { return l.sequences + 4 * int64_t(i) == other_at ? other_word : i < l.moved.size() ? l.moved[i] : 0; }
    bool inside(uint64_t x) const { return x >= f.start && x < f.end; }
    [[noreturn]] void fail(uint64_t where, const Twine &why, uint32_t registers = 0) const { throw Failure{{where, (why + (nothing_leads ? ", where nothing leads" : "")).str(), registers}}; }

    void meet(uint32_t to, const State &s) {
        bool changed = false;
        if (!at[to]) at[to] = s, changed = true;
        else
        {
            const uint32_t nothing = at[to]->nothing & s.nothing;
            for (unsigned p = 0; p < PLACES; ++p) {
                const uint32_t both = (at[to]->has[p] | at[to]->nothing) & (s.has[p] | s.nothing);
                changed |= (both | nothing) != (at[to]->has[p] | at[to]->nothing), at[to]->has[p] = both;
            }
            changed |= nothing != at[to]->nothing, at[to]->nothing = nothing;
        }
        if (changed && !waits[to]) waits[to] = 1, work.push_back(to);
    }
    void require(const State &s, uint32_t set, uint64_t where, const char *what) const {
        if (const uint32_t bad = s.other(set)) fail(where, Twine("x") + Twine(countr_zero(bad)) + " differs " + what, bad);
    }
    void leave(const State &s, uint32_t reads, uint64_t where, const char *what) {
        require(s, reads | SAVED | LINK, where, what);
        other |= s.other(LOW);
    }

    // One instruction of each, both executed.
    void execute(uint64_t where, uint32_t old, uint32_t now, State &s) {
        const Word &x = d(old), &y = d(now);
        if (!x.known || !y.known) fail(where, "an unknown word");
        const bool thread = (old & ~31u) == 0xd53bd040;
        if (thread ? (now & ~31u) != 0xd53bd060 : old != now && !d.alike(old, now)) fail(where, "another instruction");
        uint32_t fresh_old = 0, fresh_new = 0;
        for (unsigned i = 0; i < x.count; ++i) {
            const Operand &p = x.operands[i], &q = y.operands[i];
            if (!p.kind) continue;
            if (p.kind == 3) { // several registers at once: never another one
                if (old != now) fail(where, "a group of registers");
                continue;
            }
            if (p.number < 31 && !p.define && !(s.has[q.number] & bit(p.number))) nothings += (s.nothing & bit(p.number)) != 0;
            if (p.number < 31 && !p.define && (q.number > 30 || !s.has_it(q.number, p.number)))
                fail(where, Twine("x") + Twine(unsigned(q.number)) + " does not have the value of x" + Twine(unsigned(p.number)));
            // Registers that must differ still do.
            for (unsigned j = 0; j < i; ++j) {
                const Operand &r = x.operands[j], &t = y.operands[j];
                if (!r.kind || r.kind == 3) continue;
                if (p.number != r.number && q.number == t.number && (x.exclusive || x.updates || (p.define && r.define)))
                    fail(where, "two registers became one");
            }
        }
        if (old == now && x.count)
            for (unsigned i = 0; i < x.count; ++i)
                if (x.operands[i].kind == 3)
                    require(s, x.reads & ~SP & ~x.implied_reads, where, "in a group");
        require(s, x.implied_reads & ~SP, where, "and is read");
        // A copy has all names of what it copies.
        uint32_t copied = 0;
        if (x.opcode == d.ORRXrs && (old & 0xffe0ffe0) == 0xaa0003e0) copied = s.has[now >> 16 & 31];
        if (thread) copied = THREAD;
        for (const Operand &p : ArrayRef<Operand>(x.operands.data(), x.count)) if (p.define && p.kind && p.kind != 3 && p.number < 31) fresh_old |= bit(p.number);
        for (const Operand &q : ArrayRef<Operand>(y.operands.data(), y.count)) if (q.define && q.kind && q.kind != 3 && q.number < 31) fresh_new |= bit(q.number);
        const uint32_t plain = (x.writes & ~SP) & ~fresh_old; // groups and what is implied: in their own places
        for (uint32_t &set : s.has) set &= ~(fresh_old | plain);
        s.nothing &= ~(fresh_old | plain);
        copied &= ~(fresh_old | plain);
        for (unsigned r = 0; r < 31; ++r) if (fresh_new & bit(r)) s.has[r] = 0;
        for (unsigned r = 0; r < 31; ++r) if (plain & bit(r)) s.has[r] = r == 18 ? 0 : bit(r);
        for (unsigned i = 0; i < x.count; ++i) {
            const Operand &p = x.operands[i], &q = y.operands[i];
            if (!p.define || !p.kind || p.kind == 3 || p.number > 30) continue;
            s.has[q.number] |= bit(p.number) | copied;
            if (copied) for (uint32_t &set : s.has) if (set & copied) set |= bit(p.number);
        }
        writes |= y.writes & ~SP;
        if (plain & bit(18)) fail(where, "x18 is written in a group");
        // What is below the stack pointer ends with a change of it, and with a store that could reach there.
        const bool names_sp = (x.reads | x.writes) & SP;
        if (x.writes & SP || (x.store && names_sp && below(old))) s.has[BELOW] = s.has[BELOW + 1] = 0;
        if (x.load && names_sp && below(old) && !(x.writes & SP)) fail(where, "the original reads below the stack pointer");
    }
    // Whether an access through SP is below it.
    static bool below(uint32_t word) {
        if ((word & 0x3b000000) == 0x39000000) return false;                                       // unsigned offset
        if ((word & 0x3b200c00) == 0x38200800) return false;                                       // register offset
        if ((word & 0x3b200c00) == 0x38200000) return false;                                       // an atomic at [SP]
        if ((word & 0x3b200c00) == 0x38000000) return int32_t(word << 11) >> 23 < 0;               // unscaled offset
        if ((word & 0x3b800000) == 0x29000000) return int32_t(word << 10) >> 25 < 0;               // pair, offset
        if ((word & 0x3f000000) == 0x08000000 || (word & 0xbf000000) == 0x0c000000 || (word & 0xbf000000) == 0x0d000000) return false; // [SP]
        return true;
    }

    void call(uint64_t where, int32_t callee, State &s) {
        if (callee == DESCRIPTOR) {
            require(s, 1, where, "at a TLS descriptor");
            for (uint32_t &set : s.has) set &= ~(1u | LINK);
            s.nothing &= ~(1u | LINK), s.has[0] = 1, s.has[30] = LINK, s.has[BELOW] = s.has[BELOW + 1] = 0;
            writes |= 1 | LINK;
            return;
        }
        require(s, SAVED | (a.arguments(callee) & LOW), where, "at a call");
        const State before = s;
        const uint32_t gone = callee >= 0 ? a.functions[size_t(callee)].may_write & LOW : LOW;
        // A register that the original leaves alone and that the translation returns as the original does was put back.
        const Function *f = callee >= 0 ? &a.functions[size_t(callee)] : nullptr;
        const uint32_t gone_now = f ? f->new_writes & (f->may_write | f->other) : LOW;
        const uint32_t may_differ = callee >= 0 ? a.functions[size_t(callee)].other : callee == OUTSIDE ? LOW & ~PARAMETERS : 0;
        for (uint32_t &set : s.has) set &= ~(gone | LINK);
        s.nothing = (s.nothing & ~(LINK | gone)) | (a.kills(callee) & ~PARAMETERS);
        for (unsigned r = 0; r < 19; ++r) if (gone_now & bit(r)) s.has[r == 18 ? SLOT : r] = 0;
        s.has[18] = 0;
        for (unsigned r = 0; r < 19; ++r)
            if (before.holds(r) && !(may_differ & bit(r))) s.has[r == 18 ? SLOT : r] |= bit(r);
        if (callee == OUTSIDE) for (unsigned r = 0; r < 9; ++r) s.has[r] = bit(r);
        s.has[30] = LINK, s.has[BELOW] = s.has[BELOW + 1] = 0;
        writes |= gone_now | LINK;
    }

    // A word of a sequence that only moves values. `next` is the word after it.
    bool moves(uint32_t now, uint32_t next, uint32_t old, State &s, bool open, uint64_t where) {
        const unsigned t = now & 31, n = now >> 5 & 31;
        if ((now & ~31u) == 0xd53bd060) {
            if ((old & ~31u) == 0xd53bd040) { // of the original, unless the slot is next
                const bool slot = (next & 0xff800000) == 0xf9000000;
                if (!slot || (next >> 5 & 31) != t || (next >> 10 & 0xfff) != 508) return false;
            }
            if (t == 31) return false;
            uint32_t set = THREAD;
            for (uint32_t has : s.has) if (has & THREAD) set |= has;
            s.has[t] = set, writes |= bit(t);
            return true;
        }
        const bool load = now >> 22 & 1;
        auto carry = [&](unsigned place, unsigned r) {
            if (open) fail(where, "a store or load between load-exclusive and store-exclusive");
            if (load) s.has[r] = s.has[place] & ~THREAD, writes |= bit(r);
            else s.has[place] = r == 31 ? 0 : s.has[r];
        };
        if ((now & 0xff800000) == 0xf9000000 && n != 31 && s.has[n] & THREAD && (now >> 10 & 0xfff) == 508) {
            if (load && t == 31) return false;
            if (!load) writes |= bit(18);
            carry(SLOT, t);
            return true;
        }
        if (n != 31) return false;
        const int32_t near = int32_t(now << 11) >> 23;
        if ((now & 0xffa00c00) == 0xf8000000 && (near == -16 || near == -8) && t != 31) return carry(near == -16 ? BELOW : BELOW + 1, t), true;
        const unsigned second = now >> 10 & 31;
        if ((now & 0xff800000) == 0xa9000000 && int32_t(now << 10) >> 25 == -2 && t != 31 && second != 31 && t != second)
            return carry(BELOW, t), carry(BELOW + 1, second), true;
        return false;
    }

    // From an address both versions are at, with this state, to the next points that other ways can reach.
    void follow(uint64_t begin, State start) {
        struct Pair { uint64_t old; int64_t now; State s; bool open, calls, starts; uint64_t left = 0; };
        std::vector<Pair> ways{{begin, int64_t(begin), start, false, false, true}};
        unsigned length = 0;
        while (!ways.empty()) {
            Pair p = ways.back();
            ways.pop_back();
            for (bool first = p.starts;; first = false) {
                if (++length > 4 * w.size() + 4096) fail(p.old, "no end");
                const bool in_image = p.now >= 0 && inside(uint64_t(p.now));
                if (!in_image && !l.moved_code(p.now)) {
                    if (uint64_t(p.now) != p.old) fail(p.old, "goes where the original does not");
                    jump_away(p.old, p.s);
                    break;
                }
                // The original's own jumps take no time.
                for (unsigned hops = 0; in_image && inside(p.old) && int64_t(p.old) != p.now; ++hops) {
                    const Word &x = *w[(p.old - f.start) / 4];
                    if (x.flow != JUMP || hops > 8) fail(p.old, "the versions are at different places");
                    p.old += uint64_t(x.distance);
                }
                if (in_image && int64_t(p.old) != p.now) fail(p.old, "goes where the original does not");
                if (in_image) {
                    const uint32_t i = uint32_t((p.old - f.start) / 4);
                    if (!first && leads[i]) {
                        if (p.open) p.open = false; // checked on the straight ways only
                        meet(i, p.s);
                        break;
                    }
                    const uint32_t old = l.word(p.old), now = image_word(p.old);
                    seen[i] |= 5;
                    const Word &y = d(now);
                    if (old != now && (y.flow == JUMP || y.flow == CALL) && l.moved_code(p.now + y.distance)) {
                        seen[i] |= 2;
                        if (y.flow == CALL) {
                            if (d(old).flow != CALL_REGISTER) fail(p.old, "calls where the original does not");
                            p.calls = true, p.s.has[30] = 0;
                        }
                        p.left = p.old, p.now += y.distance;
                        continue;
                    }
                    if (one(p.old, p.now, old, now, p.s, p.open, ways)) { p.old += 4, p.now += 4; continue; }
                    break;
                }
                const size_t place = size_t((p.now - l.sequences) / 4);
                if (words_used) words_used->insert(place);
                const uint32_t now = moved_word(place), next = moved_word(place + 1);
                const Word &y = d(now);
                if (!y.known) fail(p.old, "an unknown word in a sequence");
                if (y.flow == JUMP) {
                    if (p.calls) fail(p.old, "a call that comes back elsewhere");
                    const int64_t to = p.now + y.distance;
                    if (to >= 0 && !inside(uint64_t(to)) && !l.moved_code(to) && inside(p.old)) { // the original's jump away
                        const Word &x = *w[(p.old - f.start) / 4];
                        if (x.flow != JUMP || p.old + uint64_t(x.distance) != uint64_t(to)) fail(p.old, "goes where the original does not");
                        p.old = uint64_t(to);
                    }
                    // A sequence stands for an instruction at least; else both could go round for ever.
                    if (p.old == p.left) fail(p.old, "a sequence that does nothing");
                    p.now = to;
                    continue;
                }
                const uint32_t old = inside(p.old) ? l.word(p.old) : 0;
                if (moves(now, next, old, p.s, p.open, p.old)) {
                    if (p.calls && y.writes & LINK) fail(p.old, "the return address is overwritten");
                    p.now += 4;
                    continue;
                }
                if (!inside(p.old)) fail(p.old, "goes on after the original left");
                const Word &x = *w[(p.old - f.start) / 4];
                if (x.flow == JUMP) { p.old += uint64_t(x.distance); continue; }
                seen[(p.old - f.start) / 4] |= 1;
                if (p.calls) { // BLR xn as BL and BR
                    if (y.opcode != d.BR || x.opcode != d.BLR || !p.s.has_it(now >> 5 & 31, old >> 5 & 31)) fail(p.old, "a call that goes elsewhere");
                    call(p.old, is_contained(f.descriptors, uint32_t((p.old - f.start) / 4)) ? DESCRIPTOR : OUTSIDE, p.s);
                    p.old += 4, p.now = int64_t(p.old), p.calls = false;
                    if (!inside(p.old)) break; // it does not return
                    continue;
                }
                if (x.flow == CALL || x.flow == CALL_REGISTER) fail(p.old, "a call that moved");
                if (x.opcode == d.ADR && y.opcode == d.ADRP) { // ADRP and ADD for ADR
                    const uint32_t r = now & 31;
                    const uint64_t page = (uint64_t(p.now) & ~uint64_t(4095)) + uint64_t(y.distance);
                    if ((next & 0xffc003ff) != (0x91000000 | r << 5 | r) || page + (next >> 10 & 0xfff) != p.old + uint64_t(x.distance)) fail(p.old, "another address");
                    for (uint32_t &set : p.s.has) set &= ~bit(old & 31);
                    p.s.nothing &= ~bit(old & 31), p.s.has[r] = bit(old & 31), writes |= bit(r);
                    if (words_used) words_used->insert(place + 1);
                    p.old += 4, p.now += 8;
                    continue;
                }
                if ((old & ~31u) == 0xd53b0020) { // CTR_EL0 has a fixed value
                    if (now != (0xd2800000 | 0xc004u << 5 | (old & 31)) || next != (0xf2a00000 | 0x8444u << 5 | (old & 31))) fail(p.old, "another value of CTR_EL0");
                    for (uint32_t &set : p.s.has) set &= ~bit(old & 31);
                    p.s.nothing &= ~bit(old & 31), p.s.has[old & 31] = bit(old & 31), writes |= bit(old & 31);
                    if (words_used) words_used->insert(place + 1);
                    p.old += 4, p.now += 8;
                    continue;
                }
                if (one(p.old, p.now, old, now, p.s, p.open, ways)) { p.old += 4, p.now += 4; continue; }
                break;
            }
        }
    }

    // The original's instruction at `old_at` and the translation's at `now_at`. Whether both go on to the next one.
    template <class Ways> bool one(uint64_t old_at, int64_t now_at, uint32_t old, uint32_t now, State &s, bool &open, Ways &ways) {
        const Word &x = d(old), &y = d(now);
        const uint32_t i = uint32_t((old_at - f.start) / 4);
        if ((y.reads | y.writes) & bit(18)) fail(old_at, "x18 is still named");
        if (x.exclusive) open = x.load && !x.store ? true : false;
        if (x.clears) open = false;
        if (x.flow == NEXT) {
            if (x.opcode == d.ADR || x.opcode == d.ADRP) {
                auto value = [&](int64_t here, const Word &v) { return (v.opcode == d.ADR ? here : here & ~int64_t(4095)) + v.distance; };
                if (y.opcode != x.opcode || value(int64_t(old_at), x) != value(now_at, y)) fail(old_at, "another address");
                for (uint32_t &set : s.has) set &= ~bit(old & 31);
                s.nothing &= ~bit(old & 31);
                if ((old & 31) == 31 || (now & 31) == 31) fail(old_at, "an address for nothing");
                s.has[now & 31] = bit(old & 31), writes |= bit(now & 31);
            } else execute(old_at, old, now, s);
            if (old_at + 4 >= f.end) return leave(s, LOW, old_at, "where the function runs out"), false;
            return true;
        }
        if (x.flow == STOP) return old == now ? false : (fail(old_at, "a trap that changed"), false);
        if (y.flow != x.flow) fail(old_at, "another kind of jump");
        if (x.flow == CALL) {
            if (old != now || int64_t(old_at) != now_at) fail(old_at, "a call that changed");
            const uint64_t t = old_at + uint64_t(x.distance);
            auto found = a.index.find(t);
            call(old_at, found != a.index.end() ? found->second : t >= l.plt && t < l.plt_end ? OUTSIDE : UNKNOWN, s);
            return old_at + 4 < f.end && !f.last_calls.count(i);
        }
        if (x.flow == CALL_REGISTER) {
            if (int64_t(old_at) != now_at || !d.alike(old, now) || !s.has_it(now >> 5 & 31, old >> 5 & 31)) fail(old_at, "a call that goes elsewhere");
            call(old_at, is_contained(f.descriptors, i) ? DESCRIPTOR : OUTSIDE, s);
            return old_at + 4 < f.end;
        }
        if (x.flow == JUMP) {
            const uint64_t t = old_at + uint64_t(x.distance);
            if (int64_t(t) != now_at + y.distance) fail(old_at, "goes where the original does not");
            if (inside(t)) meet(uint32_t((t - f.start) / 4), s);
            else jump_away(t, s);
            return false;
        }
        if (x.flow == BRANCH) {
            // The same condition; the distance is another thing.
            const uint32_t distance = (old >> 24 & 0x7e) == 0x36 ? 0x7ffe0 : 0xffffe0;
            execute(old_at, old & ~distance, now & ~distance, s);
            ways.push_back({old_at + uint64_t(x.distance), now_at + y.distance, s, open, false, false});
            if (old_at + 4 >= f.end) return leave(s, LOW, old_at, "where the function runs out"), false;
            return true;
        }
        execute(old_at, old, now, s); // RET and BR
        if (x.flow == RETURN) return leave(s, RESULTS | f.needed, old_at, "at a return"), false;
        if (auto t = f.tables.find(i); t != f.tables.end()) {
            for (uint32_t to : t->second) meet(to, s);
            return false;
        }
        const bool unknown = any_of(f.pieces, [&](const Piece &p) { return p.end == i + 1 && p.way == Way::UNKNOWN; });
        if (unknown) { // anywhere
            for (const Piece &p : f.pieces) meet(p.first, s);
            leave(s, LOW, old_at, "at a jump that goes nobody knows where");
        } else leave(s, PARAMETERS | f.needed, old_at, "at a jump through a register");
        return false;
    }
    void jump_away(uint64_t to, const State &s) {
        auto found = a.index.find(to);
        if (to == f.end && found == a.index.end()) return; // "cannot happen"
        const int32_t who = found != a.index.end() ? found->second : to >= l.plt && to < l.plt_end ? OUTSIDE : a.containing(to);
        leave(s, a.at_target({to, who == NOBODY ? UNKNOWN : who}) | (f.needed & ~a.kills(who == NOBODY ? UNKNOWN : who)), to, "at a jump out of the function");
        if (who >= 0) other |= a.functions[size_t(who)].other, writes |= a.functions[size_t(who)].new_writes;
        else writes |= LOW;
    }

    void run(Counts *counts) {
        auto drain = [&] {
            while (!work.empty()) {
                const uint32_t i = work.back();
                work.pop_back();
                waits[i] = 0;
                follow(address(i), *at[i]);
            }
        };
        meet(0, State::own());
        State pad; // what the unwinder restores, and what it leaves in the registers that __builtin_eh_return uses
        for (unsigned r = 0; r < 31; ++r) if (bit(r) & (SAVED | PARAMETERS)) pad.has[r] = bit(r);
        pad.nothing = LOW & ~PARAMETERS;
        for (uint32_t e : f.entries) meet(e, std::binary_search(l.landings.begin(), l.landings.end(), address(e)) ? pad : State::own());
        drain();
        // Blocks nothing leads to: behind calls that do not return, padding
        for (const Piece &p : f.pieces)
            if (!at[p.first] && !a.random) {
                if (counts) ++counts->unreached_blocks;
                nothing_leads = true;
                meet(p.first, State::own()), drain();
            }
        if (!counts) return;
        counts->nothings = nothings;
        for (uint32_t i = 0; i < w.size(); ++i) {
            const uint32_t old = l.word(address(i)), now = l.now(address(i));
            if (old == now) continue;
            ++counts->changed;
            if (now == 0xd42a4300) { // brk #0x5218
                ++counts->never;
                if (!(seen[i] & 1)) ++counts->not_followed;
            } else if (seen[i] & 2) {
                ++counts->branches;
                counts->cache += (old & ~31u) == 0xd53b0020;
            } else if ((old & ~31u) == 0xd53bd040 && (now & ~31u) == 0xd53bd060 && (old & 31) == (now & 31)) ++counts->thread;
            else ++counts->renamed;
            if (now != 0xd42a4300 && !seen[i]) ++counts->not_followed;
        }
    }
};

int main(int argc, char **argv) {
    LLVMInitializeAArch64TargetInfo(), LLVMInitializeAArch64Target(), LLVMInitializeAArch64TargetMC(), LLVMInitializeAArch64Disassembler();
    Library l;
    unsigned mutations = 0;
    std::string tables, explain;
    bool random = false;
    for (int i = 1; i < argc; ++i) {
        const std::string word = argv[i];
        if (word == "--mutate" && i + 1 < argc) mutations = unsigned(atoi(argv[++i]));
        else if (word == "--tables" && i + 1 < argc) tables = argv[++i];
        else if (word == "--explain") explain = word;
        else if (word == "--random") random = true;
        else (l.elf.empty() ? l.elf : l.dylib) = word;
    }
    if (l.dylib.empty()) die("usage: sites_llvm ELF DYLIB [--mutate N] [--tables FILE]");
    open(l);
    Analysis a(l);
    a.random = random;
    a.library();
    if (!tables.empty()) {
        std::error_code error;
        raw_fd_ostream out(tables, error);
        for (const Function &f : a.functions)
            for (const auto &[jump, to] : f.tables) {
                out << format_hex(f.start + 4 * uint64_t(jump), 0) << ":";
                for (uint32_t t : to) out << " " << format_hex(f.start + 4 * uint64_t(t), 0);
                out << (f.open_tables.count(jump) ? " and more\n" : "\n");
            }
    }

    std::vector<size_t> changed;
    for (size_t i = 0; i < a.functions.size(); ++i) {
        a.functions[i].new_writes = a.functions[i].may_write;
        if (a.functions[i].changed) changed.push_back(i);
    }
    // Outside functions nothing may change; what looks like code of the kind that must change is counted.
    uint64_t between = 0;
    {
        std::vector<std::pair<uint64_t, uint64_t>> gaps;
        for (const Load &s : l.loads) {
            uint64_t from = s.vaddr;
            const uint64_t end = s.vaddr + s.size;
            for (auto [start, stop] : l.ranges) if (start >= s.vaddr && start < end) gaps.push_back({from, start}), from = stop;
            gaps.push_back({from, end});
        }
        for (auto [from, to] : gaps) if (to > from && memcmp(l.at(from, to - from), &l.image[from], to - from)) between++, errs() << "changed outside functions after " << format_hex(from, 0) << "\n";
    }

    std::vector<std::optional<Wrong>> errors(a.functions.size());
    std::vector<size_t> work = changed;
    std::mutex lock;
    Counts total;
    unsigned rounds = 0;
    while (!work.empty()) {
        ++rounds;
        std::vector<std::pair<uint32_t, uint32_t>> found(work.size());
        a.spread(work.size(), [&](size_t n, Decoder &d) {
            Function &f = a.functions[work[n]];
            Follow follow(a, d, f, nullptr);
            errors[work[n]].reset();
            try { follow.run(nullptr); } catch (const Failure &e) { errors[work[n]] = e.error, follow.other = 0; } // its callers are not blamed
            found[n] = {follow.other & LOW, follow.writes};
        });
        // Those that call a function of which more is known now are followed again. A function that did not change only
        // hands on what its callees do.
        std::vector<uint8_t> again(a.functions.size());
        std::vector<int32_t> told;
        for (size_t n = 0; n < work.size(); ++n) {
            Function &f = a.functions[work[n]];
            const uint32_t other = f.other | found[n].first, writes = f.new_writes | found[n].second;
            if (other != f.other || writes != f.new_writes) told.push_back(int32_t(work[n]));
            f.other = other, f.new_writes = writes;
        }
        while (!told.empty()) {
            const int32_t i = told.back();
            told.pop_back();
            for (int32_t c : a.callers[size_t(i)]) {
                Function &caller = a.functions[size_t(c)];
                if (caller.changed) { again[size_t(c)] = 1; continue; }
                const uint32_t other = caller.other | a.functions[size_t(i)].other, writes = caller.new_writes | (a.functions[size_t(i)].new_writes & LOW);
                if (other != caller.other || writes != caller.new_writes) caller.other = other, caller.new_writes = writes, told.push_back(c);
            }
        }
        work.clear();
        for (size_t i = 0; i < again.size(); ++i) if (again[i]) work.push_back(i);
        if (rounds > 50) die("no end of rounds");
    }
    std::set<size_t> words;
    std::vector<std::vector<int64_t>> places(changed.size()); // changed words that are executed where they are, and those of the sequences
    a.spread(changed.size(), [&](size_t n, Decoder &d) {
        Counts c;
        std::set<size_t> mine;
        Follow follow(a, d, a.functions[changed[n]], &mine);
        try { follow.run(&c); } catch (const Failure &) {}
        const Function &f = a.functions[changed[n]];
        for (uint64_t x = f.start; x < f.end; x += 4) if (l.word(x) != l.now(x) && follow.seen[(x - f.start) / 4] & 4) places[n].push_back(int64_t(x));
        for (size_t i : mine) places[n].push_back(l.sequences + 4 * int64_t(i));
        std::lock_guard<std::mutex> hold(lock);
        total.nothings += c.nothings, total.changed += c.changed, total.thread += c.thread, total.renamed += c.renamed, total.branches += c.branches, total.never += c.never;
        total.not_followed += c.not_followed, total.cache += c.cache, total.unreached_blocks += c.unreached_blocks;
        words.insert(mine.begin(), mine.end());
    });
    uint64_t wrong = 0;
    for (const auto &e : errors)
        if (e && ++wrong <= 40) {
            outs() << "WRONG " << format_hex(e->at, 0) << " " << e->why << "\n";
            std::set<int32_t> seen;
            if (!explain.empty() && StringRef(e->why).contains("return")) a.readers(int32_t(&e - errors.data()), e->registers, *a.decoders[0], 0, seen);
            if (!explain.empty() && StringRef(e->why).contains("at a call"))
                if (auto callee = a.index.find(e->at + uint64_t((*a.decoders[0])(l.word(e->at)).distance)); callee != a.index.end()) a.argument(callee->second, e->registers, *a.decoders[0], 0);
        }
    outs() << sys::path::filename(l.elf) << ": functions=" << a.functions.size() << " changed_functions=" << changed.size() << " wrong=" << wrong << " rounds=" << rounds
           << "\n  changed_words=" << total.changed << " renamed=" << total.renamed << " into_sequences=" << total.branches << " (cache_type=" << total.cache << ") traps=" << total.never
           << " thread=" << total.thread << " not_followed=" << total.not_followed << " outside_functions=" << between
           << "\n  sequence_words=" << l.moved.size() << " followed=" << words.size() << "\n  tables=" << a.tables << " unread=" << a.unread_tables
           << " descriptor_calls=" << a.descriptor_calls << " in_another_form=" << a.unlike_descriptors << " others_of_that_form=" << a.like_descriptors
           << "\n  landing_pads=" << l.landings.size() << " odd_frames=" << l.odd_frames << " blocks_nothing_leads_to=" << total.unreached_blocks << " reads_of_no_value=" << total.nothings << "\n";
    outs().flush();
    size_t count = 0;
    for (const auto &p : places) count += p.size();
    if (mutations && count && !wrong) {
        std::atomic<uint64_t> noticed{0}, missed{0};
        a.spread(mutations, [&](size_t n, Decoder &d) {
            std::mt19937_64 random(n * 7919 + 1);
            size_t pick = random() % count, at = 0;
            while (pick >= places[at].size()) pick -= places[at++].size();
            const int64_t place = places[at][pick];
            const bool moved = l.moved_code(place);
            const uint32_t word = moved ? l.moved[size_t((place - l.sequences) / 4)] : l.now(uint64_t(place));
            uint32_t other = word;
            while (other == word || !d(other).known) {
                const unsigned shift = std::array<unsigned, 4>{0, 5, 10, 16}[random() % 4];
                switch (random() % 4) {
                case 0: other = 0xd503201f; break;                                          // left out
                case 1: other = word ^ (1u << (random() % 32)); break;                      // one bit
                default: other = (word & ~(31u << shift)) | uint32_t(random() % 31) << shift; // another register
                }
            }
            Follow follow(a, d, a.functions[changed[at]], nullptr);
            follow.other_at = place, follow.other_word = other;
            bool bad = false;
            try { follow.run(nullptr); } catch (const Failure &) { bad = true; }
            // What only its callers can notice
            bad = bad || (follow.other & LOW & ~a.functions[changed[at]].other) || (follow.writes & ~SP & ~a.functions[changed[at]].new_writes);
            if (bad) return void(++noticed);
            ++missed;
            std::lock_guard<std::mutex> hold(lock);
            outs() << "  not noticed at " << format_hex(place, 0) << (moved ? " (sequence) " : " ") << format_hex(word, 10) << " -> " << format_hex(other, 10) << "\n";
        });
        outs() << "  mutations=" << mutations << " noticed=" << noticed << " not=" << missed << "\n";
    }
    return wrong || (total.not_followed && !random) || between ? 1 : 0;
}
