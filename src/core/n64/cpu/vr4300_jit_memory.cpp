// VR4300 JIT: the aligned loads and stores as native code, with the interpreter's exact
// results (Vr4300::load/store and execute_load_store in vr4300.cpp):
//  - vaddr = base + the sign-extended offset, in 64 bits;
//  - only an aligned access to cached direct RAM runs natively, in kseg0 (the CPU JIT runs
//    kernel-mode code only, where it is paddr = vaddr - 0xFFFFFFFF80000000) or in a page of
//    kuseg that Vr4300::address_map() has (GoldenEye 007 keeps its data there); an aligned
//    access never crosses a 4 KiB page. Anything else (kseg1, MMIO, a page seen for the first
//    time, an address error) leaves the block before the instruction, which the interpreter
//    then runs (raising its exception, or adding the page to the map);
//  - the threaded RDP's barrier comes first, inline and call-free (nothing without a
//    barrier view): when Vr4300::load/store's guard_memory() would have to look further
//    (the page has a newer packet than completed_seen, or the renderer failed), the block
//    leaves before the instruction, and the interpreter's step() then waits (or rethrows
//    the renderer's failure) and makes the access. That happens a few times per run, and
//    keeps calls, and the spills around them, out of the native code;
//  - LB LH LW sign-extend, LBU LHU LWU zero-extend, LD loads 64 bits; a load into $0
//    still touches memory;
//  - a store reports its range to the code watch (note_ram_write); when that dropped
//    compiled code, the block leaves right after the store, as the in-place path does.
// Vr4300::load() also sets last_paddr_, which is not serialized and is read only by
// LL/LLD; they stay in place and set it themselves, so native loads leave it alone.
#include "n64/cpu/vr4300_jit_builder.hpp"

namespace ezy::n64 {

namespace {

using jit::Op;
using jit::Type;
using jit::Value;

struct NativeAccess {
    unsigned bytes = 0;  // 0: not a native access
    bool store = false;
    Op extend = Op::Const;  // a load's sign extension (Sext8/16/32), Op::Const for none
    bool fpu = false;       // to or from a COP1 register
};

NativeAccess native_access(std::uint32_t instr, bool allow_64bit) {
    switch (instr >> 26) {
        case 0x20: return {1, false, Op::Sext8};   // LB
        case 0x24: return {1, false, Op::Const};   // LBU
        case 0x21: return {2, false, Op::Sext16};  // LH
        case 0x25: return {2, false, Op::Const};   // LHU
        case 0x23: return {4, false, Op::Sext32};  // LW
        case 0x28: return {1, true};               // SB
        case 0x29: return {2, true};               // SH
        case 0x2B: return {4, true};               // SW
        // The 64-bit ones raise RI without allow_64bit: in place then, like the ALU's.
        case 0x27: return allow_64bit ? NativeAccess{4, false, Op::Const} : NativeAccess{};  // LWU
        case 0x37: return allow_64bit ? NativeAccess{8, false, Op::Const} : NativeAccess{};  // LD
        case 0x3F: return allow_64bit ? NativeAccess{8, true} : NativeAccess{};              // SD
        case 0x31: return {4, false, Op::Const, true};  // LWC1
        case 0x35: return {8, false, Op::Const, true};  // LDC1
        case 0x39: return {4, true, Op::Const, true};   // SWC1
        case 0x3D: return {8, true, Op::Const, true};   // SDC1
        default: return {};
    }
}

}  // namespace

bool is_native_memory(std::uint32_t instr, bool allow_64bit) { return native_access(instr, allow_64bit).bytes != 0; }

bool emit_memory(BlockBuilder& b, std::uint32_t instr) {
    const NativeAccess access = native_access(instr, b.allow_64bit());
    if (access.bytes == 0) return false;
    jit::IrBuilder& ir = b.ir();
    if (b.ram_size() < access.bytes) {  // never in RAM (a test bus; not an N64)
        b.exit_before_if(b.i32(1));
        return true;
    }
    const int base = static_cast<int>((instr >> 21) & 31);
    const int rt = static_cast<int>((instr >> 16) & 31);
    const auto offset = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int16_t>(instr & 0xFFFF)));

    if (access.fpu) b.require_fpu();
    const Value vaddr = offset == 0 ? b.gpr(base) : ir.binary(Op::Add, b.gpr(base), b.i64(offset));
    const jit::ExitId before = b.exit_before();
    const Value paddr = ir.map_address(vaddr, access.bytes, access.store, before);
    ir.barrier(paddr, access.bytes, access.store, before);

    if (access.fpu) {
        const Type type = access.bytes == 4 ? Type::I32 : Type::I64;
        const std::uint32_t reg = access.bytes == 4 ? b.fpr32(rt) : b.fpr64(rt);
        if (!access.store) {
            ir.store_guest(reg, ir.load_ram(type, paddr, access.bytes));
            return true;
        }
        ir.store_ram(paddr, ir.load_guest(type, reg), access.bytes);
        b.exit_after_if(ir.note_ram_write(paddr, access.bytes), 1);
        return true;
    }
    if (!access.store) {
        Value value = ir.load_ram(Type::I64, paddr, access.bytes);  // zero-extended
        if (access.extend != Op::Const) value = ir.convert(access.extend, Type::I64, value);
        b.set_gpr(rt, value);
        return true;
    }
    ir.store_ram(paddr, b.gpr(rt), access.bytes);
    b.exit_after_if(ir.note_ram_write(paddr, access.bytes), 1);
    return true;
}

}  // namespace ezy::n64
