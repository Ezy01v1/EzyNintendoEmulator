// VR4300 JIT: COP1 (the arithmetic, the moves and the 32- and 64-bit loads and stores; BC1* is
// in vr4300_jit_branch.cpp), with the interpreter's exact results (cop1.cpp):
//  - the FPU registers and FCR31 are not part of the builder's lazy state: they are read and
//    written where the CPU keeps them, so an exit never has any of them pending;
//  - the first COP1 instruction of a block checks Status.CU1, which nothing else in the block can
//    change; without it the block leaves before the instruction, and the interpreter raises CpU;
//  - the moves, loads and stores depend on Status.FR (which half of which register), so FR is
//    part of the block's key;
//  - the arithmetic calls cop1_native()'s function for the operation. That does everything but
//    an exception: then it changes nothing, and the block leaves before the instruction.
// CTC1 (it may raise at once), the 64-bit integer formats and the unimplemented encodings stay
// in place.
#include "n64/cpu/vr4300_jit_builder.hpp"

namespace ezy::n64 {

using jit::Op;
using jit::Type;
using jit::Value;

std::uint32_t fpu_cycles(std::uint32_t instr, bool allow_64bit) {
    if ((instr >> 26) != 0x11) return 0;
    const std::uint32_t fmt = (instr >> 21) & 31, fs = (instr >> 11) & 31;
    switch (fmt) {
        case 0x00: case 0x04: return 1;                       // MFC1 MTC1
        case 0x01: case 0x05: return allow_64bit ? 1 : 0;     // DMFC1 DMTC1
        case 0x02: return fs == 31 ? 1 : 0;                   // CFC1 FCR31
        default: return cop1_native(instr).cycles;
    }
}

bool emit_fpu(BlockBuilder& b, std::uint32_t instr) {
    if (fpu_cycles(instr, b.allow_64bit()) == 0) return false;
    jit::IrBuilder& ir = b.ir();
    b.require_fpu();
    const int rt = static_cast<int>((instr >> 16) & 31), fs = static_cast<int>((instr >> 11) & 31);
    switch ((instr >> 21) & 31) {
        case 0x00: b.set_gpr(rt, ir.convert(Op::Sext32, Type::I64, ir.load_guest(Type::I32, b.fpr32(fs)))); return true;
        case 0x01: b.set_gpr(rt, ir.load_guest(Type::I64, b.fpr64(fs))); return true;
        case 0x02: b.set_gpr(rt, ir.convert(Op::Sext32, Type::I64, ir.load_guest(Type::I32, b.fcr31()))); return true;
        case 0x04: ir.store_guest(b.fpr32(fs), b.gpr(rt), 4); return true;
        case 0x05: ir.store_guest(b.fpr64(fs), b.gpr(rt)); return true;
        default: break;
    }
    const Value failed = ir.call(cop1_native(instr).function, b.i64(instr), b.i64(b.fpu()), b.i64(0));
    b.exit_before_if(ir.compare(jit::Cond::Ne, failed, b.i64(0)));
    return true;
}

}  // namespace ezy::n64
