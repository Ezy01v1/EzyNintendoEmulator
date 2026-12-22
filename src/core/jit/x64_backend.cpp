// The x86-64 backend: our own linear register allocator (reg_alloc.hpp) feeding an
// x86::Assembler. (AsmJit's x86::Compiler and its allocator made compiling expensive.)
#include "jit/x64_backend.hpp"

#include "common/float_bits.hpp"
#include <cstring>

#if EZY_JIT_AVAILABLE
#include <asmjit/x86.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <stdexcept>
#include <vector>

#include "jit/code_buffer_impl.hpp"
#include "jit/reg_alloc.hpp"
#endif

namespace ezy::jit {

#if EZY_JIT_AVAILABLE
namespace {

using namespace asmjit;

static_assert(sizeof(std::atomic<bool>) == 1, "the barrier reads PageBarrierView::failed as one byte");

struct Errors final : ErrorHandler {
    bool failed = false;
    void handle_error(Error, const char*, BaseEmitter*) override { failed = true; }
};

// Host registers. Pinned: the context, the guest base and the RAM base. Allocatable in this
// order (the callee-saved first; r10/r11 are volatile). Scratch, never allocated: rax, rcx,
// rdx, r8 and r9 (shift counts, mul/imul, call arguments and results).
constexpr x86::Gp kCtx = x86::r15;
constexpr unsigned kAllocatable = 7;
constexpr std::uint32_t kVolatileMask = 0b110'0000U;

constexpr std::array<x86::Gp, kAllocatable> kRegisters{x86::rbx, x86::rsi, x86::rdi, x86::rbp,
                                                       x86::r12, x86::r10, x86::r11};


x86::Gp sized(const x86::Gp& reg, Type type) { return type == Type::I64 ? reg.r64() : reg.r32(); }

x86::CondCode condition(Cond cond) {
    switch (cond) {
        case Cond::Eq: return x86::CondCode::kE;
        case Cond::Ne: return x86::CondCode::kNE;
        case Cond::LtS: return x86::CondCode::kL;
        case Cond::LtU: return x86::CondCode::kB;
        case Cond::LeS: return x86::CondCode::kLE;
        case Cond::GtS: return x86::CondCode::kG;
        case Cond::GeS: return x86::CondCode::kGE;
        case Cond::GeU: return x86::CondCode::kAE;
    }
    return x86::CondCode::kE;
}

constexpr std::int32_t field(std::size_t offset) { return static_cast<std::int32_t>(offset); }

constexpr std::int32_t kShadowSpace = 32;
constexpr std::int32_t kPage = 4096;

// CVTPS2PD quiets signalling NaNs. A host configured to flush denormals
// may also lose small inputs. If either lane changes, rebuild both from bits.
void widen_exact(std::uint8_t* dst, std::uint64_t packed) noexcept {
    for (unsigned i = 0; i < 2; ++i) {
        const auto bits = static_cast<std::uint32_t>(packed >> (i * 32));
        const auto value = ezy::single_to_double(bits);
        std::memcpy(dst + 8 * i, &value, sizeof(value));
    }
}

// Code layout, by section order: the prologue (.text, emitted last, when the registers and
// slots are known), the body ending in its own exit, the shared epilogue right after it,
// then one copy of an exit's ops per jump site.
class Emitter {
public:
    Emitter(CodeHolder& code, x86::Assembler& a, const IrBlock& block, ThreadedAbi abi)
        : code_(code), a_(a), block_(block), uses_(block),
          cached_word_(abi.continuation ? abi.cached_word : ~0u), abi_(abi),
          alloc_(has_cache() ? kAllocatable - 1 : kAllocatable,
                 has_cache() ? kVolatileMask >> 1 : kVolatileMask, uses_) {}

    bool emit(std::uintptr_t continuation) {
        if (continuation) ctx_ = true;
        for (std::size_t id = 0; id < block_.value_count(); ++id) {
            const auto type = block_.type_of(static_cast<std::uint32_t>(id));
            if (type != Type::I32 && type != Type::I64) return false;
        }
        scan(block_.body());
        for (ExitId exit = 0; exit < block_.exit_count(); ++exit) scan(block_.exit_ops(exit));

        Section* body = nullptr;
        Section* tail = nullptr;
        Section* sites = nullptr;
        constexpr auto flags = SectionFlags::kExecutable | SectionFlags::kReadOnly;
        if (code_.new_section(Out(body), ".body", SIZE_MAX, flags, 1, 1) != Error::kOk ||
            code_.new_section(Out(tail), ".tail", SIZE_MAX, flags, 1, 2) != Error::kOk ||
            code_.new_section(Out(sites), ".sites", SIZE_MAX, flags, 1, 3) != Error::kOk) {
            return false;
        }
        cold_ = sites;
        epilogue_ = a_.new_label();

        a_.section(body);
        const auto& ops = block_.body();
        immediates_.resize(block_.value_count());
        for (std::uint32_t p = 0; p < ops.size(); ++p) {
            const auto& inst = ops[p];
            if (inst.op == Op::Const && fold_constant(inst, p)) {
                immediates_[inst.result] = &inst;
                continue;
            }
            // Branches on a condition-register bit use (x & mask) == mask
            // or (x & mask) == 0. TEST supplies both conditions without
            // materializing either the masked value or the boolean.
            if (inst.op == Op::And && inst.type == Type::I32 && immediates_[inst.b] &&
                p + 3 < ops.size() && masked_branch(ops, p)) {
                p += 3;
                alloc_.release_dead(p + 1);
                continue;
            }
            // No intermediate boolean is needed if only the next branch reads it.
            if (inst.op == Op::Compare && p + 1 < ops.size() && ops[p + 1].op == Op::ExitIf &&
                ops[p + 1].a == inst.result && uses_.next(inst.result, p + 2) == kNever) {
                const auto x = sized(use(inst.a, p), block_.type_of(inst.a));
                if (const auto* c = immediates_[inst.b]) a_.cmp(x, Imm(c->imm));
                else a_.cmp(x, sized(use(inst.b, p), block_.type_of(inst.b)));
                const auto taken = a_.new_label();
                a_.j(condition(static_cast<Cond>(inst.aux)), taken);
                jump_site(taken, static_cast<ExitId>(ops[p + 1].imm));
                ++p;
                alloc_.release_dead(p + 1);
                continue;
            }
            if (!op(ops[p], p)) return false;
            if (ops[p].op != Op::Exit) alloc_.release_dead(p + 1);
        }
        // Op::Exit emitted its exit inline: it falls through into the epilogue.

        a_.section(sites);
        for (const auto& site : sites_) {
            a_.bind(site.label);
            if (block_.exit_ops(site.exit).empty()) {
                a_.mov(x86::eax, Imm(block_.exit_tag(site.exit)));
            } else {
                alloc_.restore(site.state);
                if (!emit_exit(site.exit)) return false;
            }
            a_.jmp(epilogue_);
        }

        // Threaded blocks share their caller's saved registers and shadow
        // space. Only spills need extra stack space, rounded for helper calls.
        if (continuation) {
            const auto extra = (8 * static_cast<std::int32_t>(alloc_.slot_count()) + 15) & ~15;
            a_.section(tail);
            // Early exits (faults and conditional branches) jump over this path.
            if (abi_.direct) {
                if (extra) a_.add(x86::rsp, extra);
                a_.mov(x86::ecx, Imm(abi_.source));
                a_.mov(x86::edx, Imm(abi_.destination));
                a_.mov(x86::r8, Imm(reinterpret_cast<std::uintptr_t>(abi_.target_slot)));
                a_.jmp(Imm(abi_.direct));
            }
            a_.bind(epilogue_);
            if (extra) a_.add(x86::rsp, extra);
            a_.jmp(Imm(continuation));
            a_.section(code_.text_section());
            for (std::int32_t probe = kPage; probe < extra; probe += kPage)
                a_.mov(x86::eax, x86::dword_ptr(x86::rsp, -probe));
            if (extra) a_.sub(x86::rsp, extra);
            return true;
        }

        // Callee-saved registers the block touched, and the frame.
        std::vector<x86::Gp> saved;
        for (unsigned r = 0; r < kAllocatable; ++r) {
            const auto bit = 1U << r;
            if ((alloc_.used_registers() & bit) != 0 && (volatile_mask() & bit) == 0) saved.push_back(host(r));
        }
        if (ctx_ && ram_) saved.push_back(ram_base());
        if (ctx_ && guest_) saved.push_back(guest_base());
        if (ctx_) saved.push_back(kCtx);
        std::int32_t frame = 0;
        if (calls_ || alloc_.slot_count() != 0) {
            frame = kShadowSpace + 8 * static_cast<std::int32_t>(alloc_.slot_count());
            // rsp is 8 mod 16 at entry (the return address); 16-byte aligned at every call.
            if ((8 + 8 * static_cast<std::int32_t>(saved.size()) + frame) % 16 != 0) frame += 8;
        }

        a_.section(tail);
        a_.bind(epilogue_);
        if (frame != 0) a_.add(x86::rsp, frame);
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) a_.pop(*it);
        a_.ret();

        a_.section(code_.text_section());
        for (const auto& reg : saved) a_.push(reg);
        // Windows commits the stack one guard page at a time: touch each page of a large frame.
        for (std::int32_t probe = kPage; probe < frame; probe += kPage) {
            a_.mov(x86::eax, x86::dword_ptr(x86::rsp, -probe));
        }
        if (frame != 0) a_.sub(x86::rsp, frame);
        if (ram_) a_.mov(ram_base(), x86::qword_ptr(x86::rcx, field(offsetof(Context, ram))));
        if (guest_) a_.mov(guest_base(), x86::qword_ptr(x86::rcx, field(offsetof(Context, guest))));
        if (ctx_) a_.mov(kCtx, x86::rcx);
        // Falls through into .body.
        return true;
    }

private:
    // Leaf blocks without a context operation never use the barrier or call
    // scratch registers. Keep both base pointers volatile and allocate r10/11
    // first so small guest blocks do not need to touch the stack.
    x86::Gp guest_base() const { return ctx_ ? x86::r14 : x86::r8; }
    x86::Gp ram_base() const { return ctx_ ? x86::r13 : x86::r9; }
    std::uint32_t volatile_mask() const { return ctx_ ? kVolatileMask : 3u; }
    bool has_cache() const { return cached_word_ != ~0u; }
    x86::Gp host(unsigned index) const {
        // R12 holds the cached guest word. With that slot removed the two
        // volatile registers shift down by one in the allocator's mask.
        if (has_cache() && index >= 4) ++index;
        return kRegisters[ctx_ ? index : (index + 5) % kAllocatable];
    }

    struct Site {
        Label label;
        ExitId exit;
        RegAlloc::Snapshot state;
    };

    void scan(const std::vector<Inst>& ops) {
        for (const auto& inst : ops) {
            switch (inst.op) {
                case Op::WidenSingles: guest_ = calls_ = true; break;
                case Op::PackSingles: case Op::LoadGuest: case Op::StoreGuest: guest_ = true; break;
                case Op::LoadRam: case Op::StoreRam: ram_ = true; break;
                case Op::LoadContext: case Op::StoreContext: case Op::Barrier: ctx_ = true; break;
                case Op::NoteRamWrite: case Op::Call: ctx_ = calls_ = true; break;
                default: break;
            }
        }
    }

    static x86::Mem slot(std::uint32_t index) {
        return x86::qword_ptr(x86::rsp, kShadowSpace + 8 * static_cast<std::int32_t>(index));
    }

    void flush() {
        for (const auto& move : moves_) {
            using Kind = Location::Kind;
            if (move.from.kind == Kind::Register && move.to.kind == Kind::Slot) {
                a_.mov(slot(move.to.index), host(move.from.index));
            } else if (move.from.kind == Kind::Slot) {
                a_.mov(host(move.to.index), slot(move.from.index));
            } else {
                a_.mov(host(move.to.index), host(move.from.index));
            }
        }
        moves_.clear();
    }

    // A register holding the operand (64-bit view).
    x86::Gp use(std::uint32_t value, std::uint32_t position) {
        const unsigned r = alloc_.get(value, position, moves_);
        flush();
        return host(r);
    }

    // The result's register, at the result type's width. Distinct from every operand fetched
    // with use() for the same op: those stay locked until release_dead().
    x86::Gp def(const Inst& inst, std::uint32_t position) {
        const unsigned r = alloc_.define(inst.result, position, moves_);
        flush();
        return sized(host(r), inst.type);
    }

    // Materialize a constant at its only user. Exit operands are also counted
    // by UsePositions, so a folded constant cannot be needed by a side exit.
    bool fold_constant(const Inst& inst, std::uint32_t p) const {
        const auto pos = uses_.next(inst.result, p + 1);
        if (pos >= block_.body().size() || uses_.next(inst.result, pos + 1) != kNever) return false;
        const auto& user = block_.body()[pos];
        if (user.op == Op::Call) return true;
        if (inst.type != Type::I32 || user.b != inst.result || user.a == inst.result) return false;
        switch (user.op) {
            case Op::Compare: case Op::OrderBits: case Op::And: case Op::Or: case Op::Xor:
            case Op::Shl: case Op::Shr: case Op::Sar: case Op::Rol: case Op::Mul: case Op::Add: case Op::Sub: return true;
            default: return false;
        }
    }

    bool masked_branch(const std::vector<Inst>& ops, std::uint32_t p) {
        const auto& mask_op = ops[p];
        const auto& expected = ops[p + 1];
        const auto& cmp = ops[p + 2];
        const auto& branch = ops[p + 3];
        if (expected.op != Op::Const || cmp.op != Op::Compare ||
            static_cast<Cond>(cmp.aux) != Cond::Eq || cmp.a != mask_op.result || cmp.b != expected.result ||
            (branch.op != Op::ExitIf && branch.op != Op::Select) || branch.a != cmp.result)
            return false;
        const auto mask = immediates_[mask_op.b]->imm;
        if (expected.imm && (expected.imm != mask || !std::has_single_bit(mask))) return false;
        // An exit's operands are also live at the branch. A Select can
        // itself use the comparison result as either alternative.
        if (uses_.next(mask_op.result, p + 3) != kNever || uses_.next(expected.result, p + 3) != kNever ||
            uses_.next(cmp.result, p + 4) != kNever || branch.b == cmp.result || branch.c == cmp.result)
            return false;
        const auto x = use(mask_op.a, p).r32();
        const auto cc = expected.imm ? x86::CondCode::kNE : x86::CondCode::kE;
        if (branch.op == Op::ExitIf) {
            const auto taken = a_.new_label();
            a_.test(x, Imm(mask));
            a_.j(cc, taken);
            jump_site(taken, static_cast<ExitId>(branch.imm));
        } else {
            const auto yes = sized(use(branch.b, p + 3), branch.type);
            const auto no = sized(use(branch.c, p + 3), branch.type);
            const auto d = def(branch, p + 3);
            a_.mov(d, no);
            a_.test(x, Imm(mask));
            a_.cmov(cc, d, yes);
        }
        return true;
    }

    // A call argument or a copy, from wherever the value is.
    bool load(const x86::Gp& to, std::uint32_t value) {
        if (const auto* c = immediates_[value]) {
            if (c->imm == 0) a_.xor_(to.r32(), to.r32());
            else if (c->imm <= 0xFFFFFFFFu) a_.mov(to.r32(), Imm(c->imm));
            else a_.mov(to, Imm(c->imm));
            return true;
        }
        const auto at = alloc_.where(value);
        if (at.kind == Location::Kind::Register) a_.mov(to, host(at.index));
        else if (at.kind == Location::Kind::Slot) a_.mov(to, slot(at.index));
        else return false;
        return true;
    }

    void jump_site(const Label& label, ExitId exit) {
        // A tag-only exit never reads a register or spill slot.
        sites_.push_back({label, exit, block_.exit_ops(exit).empty() ? RegAlloc::Snapshot{} : alloc_.snapshot()});
    }

    // An exit's ops from the allocator's current state, then its tag in eax.
    bool emit_exit(ExitId exit) {
        const auto begin = uses_.exit_begin(exit);
        alloc_.set_region_end(uses_.exit_end(exit));
        alloc_.release_dead(begin);
        const auto& ops = block_.exit_ops(exit);
        for (std::uint32_t j = 0; j < ops.size(); ++j) {
            if (!op(ops[j], begin + j)) return false;
            alloc_.release_dead(begin + j + 1);
        }
        a_.mov(x86::eax, Imm(block_.exit_tag(exit)));
        return true;
    }

    x86::Mem guest(const Inst& inst, unsigned bytes) const {
        const auto offset = static_cast<std::int32_t>(inst.imm);
        switch (bytes) {
            case 1: return x86::byte_ptr(guest_base(), offset);
            case 2: return x86::word_ptr(guest_base(), offset);
            case 4: return x86::dword_ptr(guest_base(), offset);
            default: return x86::qword_ptr(guest_base(), offset);
        }
    }

    bool op(const Inst& inst, std::uint32_t p) {
        switch (inst.op) {
            case Op::Const: {
                const auto d = def(inst, p);
                if (inst.imm == 0) a_.xor_(d.r32(), d.r32());
                else if (inst.imm <= 0xFFFF'FFFFULL) a_.mov(d.r32(), Imm(inst.imm));  // zero-extends
                else a_.mov(d.r64(), Imm(inst.imm));
                return true;
            }
            case Op::LoadGuest: {
                const auto d = def(inst, p);
                if (inst.imm == cached_word_) a_.mov(d.r32(), x86::r12d);
                else a_.mov(d, guest(inst, inst.type == Type::I64 ? 8 : 4));
                return true;
            }
            case Op::StoreGuest: {
                const auto v = use(inst.a, p);
                if (inst.imm == cached_word_) {
                    a_.mov(x86::r12d, v.r32());
                    return true;
                }
                switch (inst.aux) {
                    case 1: a_.mov(guest(inst, 1), v.r8()); break;
                    case 2: a_.mov(guest(inst, 2), v.r16()); break;
                    case 4: a_.mov(guest(inst, 4), v.r32()); break;
                    default: a_.mov(guest(inst, inst.type == Type::I64 ? 8 : 4), sized(v, inst.type)); break;
                }
                return true;
            }
            case Op::LoadContext: {
                const auto d = def(inst, p);
                a_.mov(d, x86::qword_ptr(kCtx, field(context_offset(static_cast<ContextField>(inst.aux)))));
                return true;
            }
            case Op::StoreContext: {
                const auto v = use(inst.a, p);
                a_.mov(x86::qword_ptr(kCtx, field(context_offset(static_cast<ContextField>(inst.aux)))), v);
                return true;
            }
            case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor: case Op::Nor:
            case Op::Shl: case Op::Shr: case Op::Sar: case Op::Rol: case Op::Mul:
                binary(inst, p);
                return true;
            case Op::MulHiS: case Op::MulHiU: mul_high(inst, p); return true;
            case Op::Sext8: case Op::Sext16: case Op::Sext32: case Op::Zext32: case Op::Trunc:
                convert(inst, p);
                return true;
            case Op::OrderBits: {
                const auto x = use(inst.a, p).r32();
                const auto* c = immediates_[inst.b];
                const auto y = c ? x86::eax : use(inst.b, p).r32();
                const auto d = def(inst, p).r32();
                a_.mov(d, 2);
                a_.mov(x86::eax, 8);
                a_.mov(x86::edx, 4);
                if (c) a_.cmp(x, Imm(c->imm));
                else a_.cmp(x, y);
                if (inst.aux) {
                    a_.cmovb(d, x86::eax);
                    a_.cmova(d, x86::edx);
                } else {
                    a_.cmovl(d, x86::eax);
                    a_.cmovg(d, x86::edx);
                }
                return true;
            }
            case Op::Compare: {
                const auto type = block_.type_of(inst.a);
                const auto x = use(inst.a, p);
                const auto* c = immediates_[inst.b];
                const auto y = c ? x86::eax : use(inst.b, p);
                const auto d = def(inst, p);
                a_.xor_(d, d);
                if (c) a_.cmp(sized(x, type), Imm(c->imm));
                else a_.cmp(sized(x, type), sized(y, type));
                a_.set(condition(static_cast<Cond>(inst.aux)), d.r8());
                return true;
            }
            case Op::Select: {
                const auto cond = use(inst.a, p);
                const auto if_true = use(inst.b, p);
                const auto if_false = use(inst.c, p);
                const auto d = def(inst, p);
                a_.mov(d, sized(if_false, inst.type));
                a_.test(cond.r32(), cond.r32());
                a_.cmovnz(d, sized(if_true, inst.type));
                return true;
            }
            case Op::OverflowAdd: case Op::OverflowSub: case Op::CarryAdd: flag(inst, p); return true;
            case Op::AddOffset: {
                const auto base = use(inst.a, p);
                const auto result = def(inst, p);
                a_.lea(result.r32(), x86::ptr(base.r64(), static_cast<std::int32_t>(inst.imm)));
                return true;
            }
            case Op::GuardRam: {
                const auto addr = use(inst.a, p).r32();
                const auto slow = a_.new_label();
                const auto end = static_cast<std::uint32_t>(inst.imm >> 32);
                if (std::has_single_bit(end)) {
                    // One test covers both high address bits and low alignment bits.
                    a_.test(addr, Imm((0u - end) | (inst.aux - 1u)));
                    a_.jnz(slow);
                } else if (inst.aux > 1) {
                    // Rotate any unaligned bits above every possible aligned index.
                    const auto shift = std::countr_zero(static_cast<unsigned>(inst.aux));
                    a_.mov(x86::eax, addr);
                    a_.ror(x86::eax, shift);
                    a_.cmp(x86::eax, Imm(end >> shift));
                    a_.jae(slow);
                } else {
                    a_.cmp(addr, Imm(end));
                    a_.jae(slow);
                }
                jump_site(slow, static_cast<ExitId>(inst.imm));
                return true;
            }
            case Op::LoadRam: load_ram(inst, p); return true;
            case Op::StoreRam: store_ram(inst, p); return true;
            case Op::Barrier: barrier(inst, p); return true;
            case Op::NoteRamWrite: note_ram_write(inst, p); return true;
            case Op::WidenSingles: widen_singles(inst, p); return true;
            case Op::PackSingles: pack_singles(inst, p); return true;
            case Op::Call: return call(inst, p);
            case Op::ExitIf: {
                const auto cond = use(inst.a, p);
                const auto taken = a_.new_label();
                a_.test(cond.r32(), cond.r32());
                a_.jnz(taken);
                jump_site(taken, static_cast<ExitId>(inst.imm));
                return true;
            }
            case Op::Exit: return emit_exit(static_cast<ExitId>(inst.imm));
        }
        return false;
    }

    void binary(const Inst& inst, std::uint32_t p) {
        const auto x = sized(use(inst.a, p), inst.type);
        if (const auto* c = immediates_[inst.b]) {
            const auto d = def(inst, p);
            a_.mov(d, x);
            switch (inst.op) {
                case Op::Rol: a_.rol(d, Imm(c->imm & 31)); break;
                case Op::Mul: a_.imul(d, d, Imm(c->imm)); break;
                case Op::Add: a_.add(d, Imm(c->imm)); break;
                case Op::Sub: a_.sub(d, Imm(c->imm)); break;
                case Op::And: a_.and_(d, Imm(c->imm)); break;
                case Op::Or: a_.or_(d, Imm(c->imm)); break;
                case Op::Xor: a_.xor_(d, Imm(c->imm)); break;
                case Op::Shl: a_.shl(d, Imm(c->imm & 31)); break;
                case Op::Shr: a_.shr(d, Imm(c->imm & 31)); break;
                case Op::Sar: a_.sar(d, Imm(c->imm & 31)); break;
                default: break;
            }
            return;
        }
        const auto y = sized(use(inst.b, p), inst.type);
        const auto d = def(inst, p);
        if (inst.op == Op::Shl || inst.op == Op::Shr || inst.op == Op::Sar || inst.op == Op::Rol) {
            // x86 masks a CL count by 31 or 63: the IR's width-1 mask.
            a_.mov(x86::ecx, y.r32());
            a_.mov(d, x);
            if (inst.op == Op::Shl) a_.shl(d, x86::cl);
            else if (inst.op == Op::Shr) a_.shr(d, x86::cl);
            else if (inst.op == Op::Rol) a_.rol(d, x86::cl);
            else a_.sar(d, x86::cl);
            return;
        }
        a_.mov(d, x);
        switch (inst.op) {
            case Op::Add: a_.add(d, y); break;
            case Op::Sub: a_.sub(d, y); break;
            case Op::And: a_.and_(d, y); break;
            case Op::Or: a_.or_(d, y); break;
            case Op::Xor: a_.xor_(d, y); break;
            case Op::Nor: a_.or_(d, y); a_.not_(d); break;
            case Op::Mul: a_.imul(d, y); break;
            default: break;
        }
    }

    void mul_high(const Inst& inst, std::uint32_t p) {
        const bool is_signed = inst.op == Op::MulHiS;
        const auto x = use(inst.a, p);
        const auto y = use(inst.b, p);
        const auto d = def(inst, p);
        if (inst.type == Type::I64) {
            a_.mov(x86::rax, x);
            if (is_signed) a_.imul(y);  // rdx:rax <- rax * y
            else a_.mul(y);
            a_.mov(d, x86::rdx);
            return;
        }
        // 32 bits: the full product fits a 64-bit register.
        if (is_signed) {
            a_.movsxd(x86::rax, x.r32());
            a_.movsxd(x86::rcx, y.r32());
        } else {
            a_.mov(x86::eax, x.r32());
            a_.mov(x86::ecx, y.r32());
        }
        a_.imul(x86::rax, x86::rcx);
        if (is_signed) a_.sar(x86::rax, 32);
        else a_.shr(x86::rax, 32);
        a_.mov(d, x86::eax);
    }

    void convert(const Inst& inst, std::uint32_t p) {
        const auto s = use(inst.a, p);
        const auto d = def(inst, p);
        switch (inst.op) {
            case Op::Sext8: a_.movsx(d, s.r8()); break;
            case Op::Sext16: a_.movsx(d, s.r16()); break;
            case Op::Sext32: a_.movsxd(d.r64(), s.r32()); break;
            case Op::Zext32: case Op::Trunc: a_.mov(d.r32(), s.r32()); break;  // a 32-bit write clears the upper half
            default: break;
        }
    }

    void flag(const Inst& inst, std::uint32_t p) {
        const auto type = block_.type_of(inst.a);
        const auto x = use(inst.a, p);
        const auto y = use(inst.b, p);
        const auto d = def(inst, p);
        const auto scratch = sized(x86::rax, type);
        a_.xor_(d, d);
        a_.mov(scratch, sized(x, type));
        if (inst.op == Op::OverflowSub) a_.sub(scratch, sized(y, type));
        else a_.add(scratch, sized(y, type));
        if (inst.op == Op::CarryAdd) a_.setc(d.r8());
        else a_.seto(d.r8());
    }

    // All I32 definitions write a 32-bit register and spills preserve the
    // zero high half, so RAM accesses can use the physical address directly.
    void load_ram(const Inst& inst, std::uint32_t p) {
        const auto at = use(inst.a, p);
        const auto d = def(inst, p);
        if (movbe_ && inst.aux >= 4) {
            if (inst.aux == 4) a_.movbe(d.r32(), x86::dword_ptr(ram_base(), at));
            else a_.movbe(d.r64(), x86::qword_ptr(ram_base(), at));
            return;
        }
        switch (inst.aux) {
            case 1: a_.movzx(d.r32(), x86::byte_ptr(ram_base(), at)); break;
            case 2:
                a_.movzx(d.r32(), x86::word_ptr(ram_base(), at));
                a_.ror(d.r16(), 8);
                break;
            case 4:
                a_.mov(d.r32(), x86::dword_ptr(ram_base(), at));
                a_.bswap(d.r32());
                break;
            default:
                a_.mov(d.r64(), x86::qword_ptr(ram_base(), at));
                a_.bswap(d.r64());
                break;
        }
    }

    void store_ram(const Inst& inst, std::uint32_t p) {
        const auto at = use(inst.a, p);
        const auto v = use(inst.b, p);
        if (abi_.write_generations) {
            // All stores fit in a page except 8-byte pairs aligned to four.
            a_.mov(x86::rdx, Imm(reinterpret_cast<std::uintptr_t>(abi_.write_generations)));
            a_.mov(x86::ecx, at.r32());
            a_.shr(x86::ecx, 12);
            a_.inc(x86::qword_ptr(x86::rdx, x86::rcx, 3));
            if (inst.aux == 8) {
                // As in Mem1Writes::note, increment each touched page once.
                const auto same = a_.new_label();
                a_.mov(x86::eax, at.r32());
                a_.and_(x86::eax, 4095);
                a_.cmp(x86::eax, 4088);
                a_.jbe(same);
                a_.inc(x86::qword_ptr(x86::rdx, x86::rcx, 3, 8));
                a_.bind(same);
            }
        }
        if (movbe_ && inst.aux >= 2) {
            if (inst.aux == 2) a_.movbe(x86::word_ptr(ram_base(), at), v.r16());
            else if (inst.aux == 4) a_.movbe(x86::dword_ptr(ram_base(), at), v.r32());
            else a_.movbe(x86::qword_ptr(ram_base(), at), v.r64());
            return;
        }
        switch (inst.aux) {
            case 1: a_.mov(x86::byte_ptr(ram_base(), at), v.r8()); break;
            case 2:
                a_.mov(x86::eax, v.r32());
                a_.ror(x86::ax, 8);
                a_.mov(x86::word_ptr(ram_base(), at), x86::ax);
                break;
            case 4:
                a_.mov(x86::eax, v.r32());
                a_.bswap(x86::eax);
                a_.mov(x86::dword_ptr(ram_base(), at), x86::eax);
                break;
            default:
                a_.mov(x86::rax, v.r64());
                a_.bswap(x86::rax);
                a_.mov(x86::qword_ptr(ram_base(), at), x86::rax);
                break;
        }
    }

    // The renderer's memory barrier, with no call: the block leaves through the barrier's
    // exit when the page has a newer packet than completed_seen, or the renderer failed.
    // rax = view, rcx = page, rdx = sequences, r8 = table, r9 = slot / sequence.
    void barrier(const Inst& inst, std::uint32_t p) {
        const bool write = (inst.imm & 1) != 0;
        const auto at = use(inst.a, p);
        const auto slow = a_.new_label();
        const auto done = a_.new_label();
        a_.mov(x86::rax, x86::qword_ptr(kCtx, field(offsetof(Context, barrier))));
        a_.test(x86::rax, x86::rax);
        a_.jz(done);
        a_.mov(x86::ecx, at.r32());
        a_.shr(x86::ecx, 12);
        a_.mov(x86::rdx, x86::qword_ptr(x86::rax, field(offsetof(PageBarrierView, slot_sequence))));
        a_.mov(x86::r8, x86::qword_ptr(x86::rax, field(offsetof(PageBarrierView, writers))));
        a_.movzx(x86::r9d, x86::word_ptr(x86::r8, x86::rcx, 1));
        a_.mov(x86::r9, x86::qword_ptr(x86::rdx, x86::r9, 3));
        if (write) {
            a_.mov(x86::r8, x86::qword_ptr(x86::rax, field(offsetof(PageBarrierView, readers))));
            a_.movzx(x86::r8d, x86::word_ptr(x86::r8, x86::rcx, 1));
            a_.mov(x86::r8, x86::qword_ptr(x86::rdx, x86::r8, 3));
            a_.cmp(x86::r8, x86::r9);
            a_.cmova(x86::r9, x86::r8);
        }
        a_.mov(x86::r8, x86::qword_ptr(x86::rax, field(offsetof(PageBarrierView, completed_seen))));
        a_.cmp(x86::r9, x86::qword_ptr(x86::r8));
        a_.ja(slow);
        a_.mov(x86::r8, x86::qword_ptr(x86::rax, field(offsetof(PageBarrierView, failed))));
        a_.cmp(x86::byte_ptr(x86::r8), 0);  // an acquire load is a plain load on x86-64
        a_.jne(slow);
        a_.bind(done);
        jump_site(slow, static_cast<ExitId>(inst.imm >> Inst::kBarrierExitShift));
    }

    // The call is conditional, so the volatile registers are made safe on both paths.
    void note_ram_write(const Inst& inst, std::uint32_t p) {
        const auto at = use(inst.a, p);
        a_.mov(x86::edx, at.r32());
        alloc_.before_call(p, moves_);
        flush();
        const auto done = a_.new_label();
        a_.mov(x86::ecx, x86::edx);
        a_.shr(x86::ecx, 12);
        a_.mov(x86::rax, x86::qword_ptr(kCtx, field(offsetof(Context, code_pages))));
        a_.movzx(x86::eax, x86::byte_ptr(x86::rax, x86::rcx));
        a_.test(x86::eax, x86::eax);
        a_.jz(done);  // eax = 0: compiled code is unchanged
        a_.mov(x86::rcx, kCtx);
        a_.mov(x86::r8d, inst.aux);
        a_.call(x86::qword_ptr(kCtx, field(offsetof(Context, code_write))));
        a_.bind(done);
        const auto d = def(inst, p);
        a_.mov(d.r32(), x86::eax);
    }

    void pack_singles(const Inst& inst, std::uint32_t p) {
        const auto format = static_cast<SingleStore>(inst.aux);
        const auto src = x86::ptr(guest_base(), static_cast<std::int32_t>(inst.imm));
        const auto dst = def(inst, p);
        if (format == SingleStore::Pair) {
            // Integer SIMD truncates without rounding or quieting NaNs. Put ps1
            // in the low word before the big-endian RAM store. The top two
            // bits come from the high dword, the remaining 30 from bits 29..58.
            alignas(16) static constexpr std::uint32_t masks[][4] = {
                {0x7FF00000, 0x7FF00000, 0x7FF00000, 0x7FF00000},
                {896 << 20, 896 << 20, 896 << 20, 896 << 20},
                {0x3FFFFFFF, 0x3FFFFFFF, 0x3FFFFFFF, 0x3FFFFFFF},
                {0xC0000000, 0xC0000000, 0xC0000000, 0xC0000000},
            };
            a_.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(masks)));
            a_.movdqu(x86::xmm0, src);
            a_.pshufd(x86::xmm1, x86::xmm0, 0x77);
            a_.psrlq(x86::xmm0, 29);
            a_.pshufd(x86::xmm0, x86::xmm0, 0x22);
            a_.movdqa(x86::xmm2, x86::xmm1);
            a_.pand(x86::xmm2, x86::ptr(x86::rax));
            a_.pcmpgtd(x86::xmm2, x86::ptr(x86::rax, 16));
            a_.pand(x86::xmm0, x86::ptr(x86::rax, 32));
            a_.pand(x86::xmm1, x86::ptr(x86::rax, 48));
            a_.pand(x86::xmm0, x86::xmm2);
            a_.por(x86::xmm0, x86::xmm1);
            a_.movq(dst.r64(), x86::xmm0);
            return;
        }

        const auto done = a_.new_label();
        a_.mov(x86::rax, src);
        a_.mov(x86::rdx, x86::rax);
        a_.shr(x86::rdx, 32);
        a_.mov(x86::ecx, x86::edx);
        a_.shr(x86::ecx, 20);
        a_.and_(x86::ecx, 0x7FF);
        a_.mov(dst.r32(), x86::edx);
        a_.and_(dst.r32(), Imm(0xC0000000u));
        if (format == SingleStore::First) {
            // PSQ flushes exponents <= 896 to signed zero (bit 30 already clear).
            a_.cmp(x86::ecx, 896);
            a_.jbe(done);
        } else {
            // Only stfs denormalizes biased exponents 874..896. Outside
            // that range it always uses the plain bit selection.
            const auto tiny = a_.new_label();
            a_.sub(x86::ecx, 874);
            a_.cmp(x86::ecx, 22);
            a_.jbe(tiny);
            auto* current = a_.current_section();
            a_.section(cold_);
            a_.bind(tiny);
            a_.neg(x86::ecx);
            a_.add(x86::ecx, 31);
            a_.shr(x86::rax, 21);
            a_.or_(x86::eax, Imm(0x80000000u));
            a_.shr(x86::eax, x86::cl);
            a_.or_(dst.r32(), x86::eax);
            a_.jmp(done);
            a_.section(current);
        }
        a_.shr(x86::rax, 29);
        a_.and_(x86::eax, 0x3FFFFFFF);
        a_.or_(dst.r32(), x86::eax);
        a_.bind(done);
    }

    void widen_singles(const Inst& inst, std::uint32_t p) {
        const auto raw = use(inst.a, p);
        const auto offset = static_cast<std::int32_t>(inst.imm);
        const auto slow = a_.new_label(), done = a_.new_label();
        a_.movq(x86::xmm0, raw.r64());
        switch (static_cast<SingleLayout>(inst.aux)) {
            case SingleLayout::Duplicate: a_.pshufd(x86::xmm0, x86::xmm0, 0); break;
            case SingleLayout::HighLow: a_.pshufd(x86::xmm0, x86::xmm0, 0xE1); break;
            case SingleLayout::AppendOne:
                a_.mov(x86::eax, 0x3F800000);
                a_.movd(x86::xmm1, x86::eax);
                a_.punpckldq(x86::xmm0, x86::xmm1);
                break;
        }
        a_.cvtps2pd(x86::xmm1, x86::xmm0);
        a_.cvtpd2ps(x86::xmm2, x86::xmm1);
        a_.pcmpeqd(x86::xmm2, x86::xmm0);
        a_.movmskps(x86::eax, x86::xmm2);
        a_.and_(x86::eax, 3);
        a_.cmp(x86::eax, 3);
        a_.jne(slow);
        a_.movupd(x86::ptr(guest_base(), offset), x86::xmm1);
        a_.bind(done);

        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(slow);
        // Only the exact fallback calls out. Protect both volatile base
        // pointers and both allocatable volatile registers here, keeping the
        // hot path free of spills. calls_ guarantees 16-byte alignment.
        a_.push(x86::r8);
        a_.push(x86::r9);
        a_.push(x86::r10);
        a_.push(x86::r11);
        a_.sub(x86::rsp, kShadowSpace);
        a_.lea(x86::rcx, x86::ptr(guest_base(), offset));
        a_.movq(x86::rdx, x86::xmm0);
        a_.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(&widen_exact)));
        a_.call(x86::rax);
        a_.add(x86::rsp, kShadowSpace);
        a_.pop(x86::r11);
        a_.pop(x86::r10);
        a_.pop(x86::r9);
        a_.pop(x86::r8);
        a_.jmp(done);
        a_.section(current);
    }

    bool call(const Inst& inst, std::uint32_t p) {
        if (!load(x86::rdx, inst.a) || !load(x86::r8, inst.b) || !load(x86::r9, inst.c)) return false;
        alloc_.before_call(p, moves_);
        flush();
        a_.mov(x86::rcx, kCtx);
        a_.mov(x86::rax, Imm(inst.imm));
        a_.call(x86::rax);
        if (uses_.next(inst.result, p + 1) == kNever) return true;
        const auto d = def(inst, p);
        a_.mov(d.r64(), x86::rax);
        return true;
    }

    CodeHolder& code_;
    x86::Assembler& a_;
    const IrBlock& block_;
    UsePositions uses_;
    const std::uint32_t cached_word_;
    const ThreadedAbi abi_;
    RegAlloc alloc_;
    std::vector<Move> moves_;
    std::vector<const Inst*> immediates_;
    std::vector<Site> sites_;
    Section* cold_ = nullptr;
    Label epilogue_;
    const bool movbe_ = CpuInfo::host().features().x86().has_movbe();
    bool ctx_ = false, guest_ = false, ram_ = false, calls_ = false;
};

}  // namespace
#endif

Compiled compile(const IrBlock& block, CodeBuffer& buffer, ThreadedAbi abi) {
#if EZY_JIT_AVAILABLE
    if (!buffer.available()) return {nullptr, CompileError::Unsupported};
    auto& impl = *buffer.impl_;
    asmjit::CodeHolder code;
    Errors errors;
    if (code.init(impl.runtime.environment(), impl.runtime.cpu_features()) != asmjit::Error::kOk) {
        return {nullptr, CompileError::Unsupported};
    }
    code.set_error_handler(&errors);
    asmjit::x86::Assembler assembler(&code);
    try {
        if (!Emitter(code, assembler, block, abi).emit(abi.continuation) || errors.failed)
            return {nullptr, CompileError::Unsupported};
    } catch (const std::logic_error&) {  // the allocator rejected the block: the caller falls back
        return {nullptr, CompileError::Unsupported};
    }
    const auto size = code.code_size();
    if (size > impl.budget - impl.used) return {nullptr, CompileError::OutOfSpace};
    BlockFn fn = nullptr;
    const auto added = impl.runtime.add(&fn, &code);
    if (added == asmjit::Error::kOutOfMemory) return {nullptr, CompileError::OutOfSpace};
    if (added != asmjit::Error::kOk || fn == nullptr) return {nullptr, CompileError::Unsupported};
    impl.used += size;
    return {fn, CompileError::None};
#else
    (void)block;
    (void)buffer;
    (void)abi;
    return {nullptr, CompileError::Unsupported};
#endif
}

}  // namespace ezy::jit
