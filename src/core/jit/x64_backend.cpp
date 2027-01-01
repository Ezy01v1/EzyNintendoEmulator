// The x86-64 backend: our own linear register allocator (reg_alloc.hpp) feeding an
// x86::Assembler. (AsmJit's x86::Compiler and its allocator made compiling expensive.)
#include "jit/x64_backend.hpp"

#include "common/float_bits.hpp"
#include <cstring>

#if EZY_JIT_AVAILABLE
#include <asmjit/x86.h>

#include <algorithm>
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

// CVTPS2PD quiets signalling NaNs: with any NaN, both lanes are rebuilt from bits.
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
    Emitter(CodeHolder& code, x86::Assembler& a, const IrBlock& block, const BlockAbi& abi)
        : code_(code), a_(a), block_(block), uses_(block),
          cached_word_(abi.leave ? abi.cached_word : ~0u), abi_(abi),
          alloc_(has_cache() ? kAllocatable - 1 : kAllocatable,
                 has_cache() ? kVolatileMask >> 1 : kVolatileMask, uses_) {}

    bool emit() {
        if (abi_.leave) ctx_ = true;
        for (std::size_t id = 0; id < block_.value_count(); ++id) {
            const auto type = block_.type_of(static_cast<std::uint32_t>(id));
            if (type != Type::I32 && type != Type::I64) return false;
        }
        scan(block_.body());
        for (ExitId exit = 0; exit < block_.exit_count(); ++exit) scan(block_.exit_ops(exit));

        Section* body = nullptr;
        Section* tail = nullptr;
        Section* sites = nullptr;
        Section* links = nullptr;
        constexpr auto flags = SectionFlags::kExecutable | SectionFlags::kReadOnly;
        if (code_.new_section(Out(body), ".body", SIZE_MAX, flags, 1, 1) != Error::kOk ||
            code_.new_section(Out(links), ".links", SIZE_MAX, flags, 1, 1) != Error::kOk ||
            code_.new_section(Out(tail), ".tail", SIZE_MAX, flags, 1, 2) != Error::kOk ||
            code_.new_section(Out(sites), ".sites", SIZE_MAX, flags, 1, 3) != Error::kOk) {
            return false;
        }
        cold_ = sites;
        first_cold_ = abi_.leave ? tail : sites;  // linked blocks seldom leave at the epilogue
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
        // Op::Exit emitted its exit inline: it falls through into the epilogue, which is
        // elsewhere in a linked block.
        if (abi_.leave && !linked(static_cast<ExitId>(ops.back().imm))) a_.jmp(epilogue_);

        forget_pairs();
        for (const auto& site : sites_) {
            a_.section(linked(site.exit) ? links : sites);
            a_.bind(site.label);
            if (block_.exit_ops(site.exit).empty()) {
                leave_with_tag(site.exit);
            } else {
                alloc_.restore(site.state);
                if (!emit_exit(site.exit)) return false;
            }
            if (!linked(site.exit)) a_.jmp(epilogue_);
        }

        // Linked blocks share their caller's saved registers and shadow
        // space. Only spills need extra stack space, rounded for helper calls.
        if (abi_.leave) {
            const auto extra = spill_bytes();
            a_.section(tail);
            a_.bind(epilogue_);
            if (extra) a_.add(x86::rsp, extra);
            a_.jmp(Imm(abi_.leave));
            const auto unable = a_.new_label();
            a_.section(sites);
            a_.bind(unable);
            a_.mov(x86::eax, Imm(abi_.pc));
            a_.jmp(Imm(abi_.table.miss));
            a_.section(code_.text_section());
            a_.cmp(x86::dword_ptr(kCtx, abi_.table.left), Imm(abi_.words));
            a_.jl(unable);
            if (abi_.needs) {
                a_.test(x86::dword_ptr(kCtx, abi_.table.blocked), Imm(abi_.needs));
                a_.jnz(unable);
            }
            for (std::int32_t probe = kPage; probe < extra; probe += kPage)
                a_.mov(x86::ecx, x86::dword_ptr(x86::rsp, -probe));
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

    [[nodiscard]] const Section& first_cold() const { return *first_cold_; }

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

    // --- Pairs of singles ---
    // What paired arithmetic reads and writes stays in xmm6-xmm15 within a block, as two singles in
    // the low lanes and zeros in the others. The guest's two doubles in memory are always up to date
    // too: every exit, helper and other operation goes on reading those. A lane that is not
    // exactly a single is a NaN here, so that what uses it fails its check and takes the slow path,
    // which reads memory.
    static constexpr unsigned kPairs = 10;
    static constexpr std::uint32_t kNoPair = ~0u;
    std::array<std::uint32_t, kPairs> pair_at_ = [] { std::array<std::uint32_t, kPairs> a{}; a.fill(kNoPair); return a; }();
    std::array<std::uint32_t, kPairs> pair_used_{};
    std::uint32_t pair_clock_ = 0;
    // Only in linked blocks (pairs_): their caller saves the registers, which helpers keep on Windows.

    static x86::Vec pair_register(unsigned i) { return x86::Vec::make_xmm(6 + i); }
    [[nodiscard]] bool has_pair(std::uint32_t at) const { return std::ranges::find(pair_at_, at) != pair_at_.end(); }
    // Registers used since pair_clock_ went on are not taken.
    x86::Vec new_pair(std::uint32_t at) {
        auto i = static_cast<unsigned>(std::ranges::find(pair_at_, at) - pair_at_.begin());
        if (i == kPairs) {
            i = pair_used_[0] == pair_clock_ ? 1 : 0;
            for (unsigned k = 0; k < kPairs; ++k) {
                if (pair_used_[k] == pair_clock_) continue;
                if (pair_at_[k] == kNoPair) { i = k; break; }
                if (pair_used_[i] == pair_clock_ || pair_used_[k] < pair_used_[i]) i = k;
            }
        }
        pair_at_[i] = at;
        pair_used_[i] = pair_clock_;
        return pair_register(i);
    }
    x86::Vec pair(std::uint32_t at) {
        const bool known = has_pair(at);
        const auto to = new_pair(at);
        if (!known) read_pair(to, at);
        return to;
    }
    void read_pair(const x86::Vec& to, std::uint32_t at) {
        using namespace x86;
        a_.vmovupd(xmm0, xmmword_ptr(guest_base(), static_cast<std::int32_t>(at)));
        a_.vcvtpd2ps(to, xmm0);
        a_.vcvtps2pd(xmm1, to);
        a_.vcmppd(xmm1, xmm1, xmm0, Imm(4));  // not equal, or a NaN
        a_.vpshufd(xmm1, xmm1, Imm(0x08));
        a_.vmovq(xmm1, xmm1);
        a_.vorps(to, to, xmm1);
    }
    void forget_pairs(std::uint32_t at = 0, std::uint32_t bytes = kNoPair) {
        for (auto& pair : pair_at_)
            if (pair != kNoPair && pair + 16 > at && (bytes == kNoPair || pair < at + bytes)) pair = kNoPair;
    }

    // Whether the next operation that says what the last result was does it before anything can look.
    bool note_is_dead(const FloatOp& f, std::uint32_t p) const {
        using Kind = FloatOp::Kind;
        const auto& ops = block_.body();
        for (++p; p < ops.size(); ++p) {
            switch (const auto& next = ops[p]; next.op) {
                case Op::Const: case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor: case Op::Nor: case Op::Shl:
                case Op::Shr: case Op::Sar: case Op::Rol: case Op::AddOffset: case Op::Zext32: case Op::Trunc: case Op::PackSingles:
                    break;
                case Op::LoadGuest: case Op::StoreGuest:
                    if (next.imm + 8 > f.note && next.imm < f.note + 16) return false;
                    break;
                case Op::FloatMath: {
                    const auto& g = block_.float_op(next);
                    if (g.kind != Kind::Select && g.kind != Kind::Merge) return g.note == f.note && !g.check_mode;
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    void merge(const FloatOp& f) {
        using namespace x86;
        const auto lane = [&](std::uint32_t at, unsigned n) { return qword_ptr(guest_base(), static_cast<std::int32_t>(at + 8 * n)); };
        a_.movsd(xmm0, lane(f.a, f.left));
        a_.movhpd(xmm0, lane(f.b, f.right));
        a_.movupd(xmmword_ptr(guest_base(), static_cast<std::int32_t>(f.d)), xmm0);
        if (!pairs_) return;
        if (!has_pair(f.a) || !has_pair(f.b)) {
            forget_pairs(f.d, 16);
            return;
        }
        ++pair_clock_;
        auto a = pair(f.a);
        const auto b = pair(f.b);
        if (f.left) a_.vmovshdup(xmm1, a), a = xmm1;
        a_.vinsertps(new_pair(f.d), a, b, Imm(f.right << 6 | 0x1C));
    }

    // Arithmetic that rounds to a single, straight in singles: with operands that are singles the
    // result is the same. False if this is not such a case, or its operands may not be.
    bool single_math(const FloatOp& f, std::uint32_t p) {
        using Kind = FloatOp::Kind;
        using namespace x86;
        if (!pairs_ || !f.single || f.check_mode || f.kind == Kind::Round || f.kind == Kind::Select) return false;
        const bool product = f.kind >= Kind::Mul, fused = f.kind >= Kind::MulAdd, sum = f.kind == Kind::Sum0 || f.kind == Kind::Sum1;
        const bool uses_b = f.kind != Kind::Mul, uses_c = product || sum;
        // Converting an integer, a scalar operation starts from doubles that are no singles.
        if (!f.pair && !(has_pair(f.a) && (!uses_b || has_pair(f.b)) && (!uses_c || has_pair(f.c)))) return false;
        // A result is good from just above 2^-126 on: what rounds to that may be tiny.
        alignas(16) static constexpr std::uint32_t constants[][4] = {
            {0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF},
            {0x00800000, 0x00800000, 0x00800000, 0x00800000},
            {0x01000000, 0x01000000, 0x01000000, 0x01000000},
            {0x80000000, 0x80000000, 0, 0},
        };
        const auto constant = [](int i) { return ptr(rcx, 16 * i, 16); };
        const auto at = [&](std::uint32_t offset) { return xmmword_ptr(guest_base(), static_cast<std::int32_t>(offset)); };
        const auto slow = a_.new_label(), done = a_.new_label();
        ++pair_clock_;
        const auto a = pair(f.a), b = uses_b ? pair(f.b) : a, c = uses_c ? pair(f.c) : a;
        auto m = c;
        if (product && f.factor == FloatOp::Factor::First) a_.vmovsldup(xmm1, c), m = xmm1;
        if (product && f.factor == FloatOp::Factor::Second) a_.vmovshdup(xmm1, c), m = xmm1;
        a_.mov(rcx, Imm(reinterpret_cast<std::uintptr_t>(constants)));
        switch (f.kind) {
            case Kind::Add: a_.vaddps(xmm0, a, b); break;
            case Kind::Sub: a_.vsubps(xmm0, a, b); break;
            case Kind::Div: a_.vdivps(xmm0, a, b); break;
            case Kind::Mul: a_.vmulps(xmm0, a, m); break;
            case Kind::MulAdd: a_.vmovaps(xmm0, a), a_.vfmadd213ps(xmm0, m, b); break;
            case Kind::MulSub: a_.vmovaps(xmm0, a), a_.vfmsub213ps(xmm0, m, b); break;
            default:
                a_.vmovshdup(xmm0, b);
                a_.vaddps(xmm0, xmm0, a);
                if (f.kind == Kind::Sum0) a_.vblendps(xmm0, c, xmm0, Imm(1));
                else a_.vinsertps(xmm0, c, xmm0, Imm(0x1C));
                break;
        }
        // In the normal range...
        a_.vandps(xmm2, xmm0, constant(0));
        a_.vpaddd(xmm2, xmm2, constant(1));
        a_.vpcmpgtd(xmm3, xmm2, constant(2));
        // ...or a zero, which a sum only is when it is exact, and the others from zeros.
        a_.vpcmpeqd(xmm2, xmm2, constant(1));
        if (product || f.kind == Kind::Div) {
            a_.vxorps(xmm5, xmm5, xmm5);
            a_.vcmpps(xmm4, a, xmm5, Imm(0));
            if (product) {
                a_.vcmpps(xmm1, m, xmm5, Imm(0));
                a_.vorps(xmm4, xmm4, xmm1);
            }
            if (fused) {
                a_.vcmpps(xmm5, b, xmm5, Imm(0));
                a_.vandps(xmm4, xmm4, xmm5);
            }
            a_.vandps(xmm2, xmm2, xmm4);
        }
        a_.vorps(xmm3, xmm3, xmm2);
        a_.vmovmskps(eax, xmm3);
        if (f.pair) {
            a_.and_(eax, 3);
            a_.cmp(eax, 3);
            a_.jne(slow);
        } else {
            a_.test(eax, Imm(1));
            a_.jz(slow);
        }
        if (f.negate) a_.vxorps(xmm0, xmm0, constant(3));
        if (!f.pair) a_.vinsertps(xmm0, xmm0, xmm0, Imm(0x1C));
        if (f.kind == Kind::Div) a_.vmovq(xmm0, xmm0);  // 0 / 0 in the other lanes
        a_.vcvtps2pd(xmm1, xmm0);
        a_.vmovups(at(f.d), xmm1);
        if (!note_is_dead(f, p)) {
            if (f.kind == Kind::Sum1) a_.vpsrldq(xmm1, xmm1, Imm(8));
            else a_.vmovq(xmm1, xmm1);
            a_.vmovups(at(f.note), xmm1);
        }
        const auto d = new_pair(f.d);
        a_.vmovaps(d, xmm0);
        a_.bind(done);

        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(slow);
        call_slow(f);
        read_pair(d, f.d);
        a_.jmp(done);
        a_.section(current);
        return true;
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
                case Op::LoadRam: ram_ = true; break;
                case Op::StoreRam: ram_ = true; ctx_ |= abi_.marks.generations != 0; break;
                case Op::LoadChecked: ram_ = ctx_ = true; calls_ |= block_.access_check(inst).far; break;
                case Op::StoreChecked: ram_ = ctx_ = calls_ = true; break;
                case Op::LoadContext: case Op::StoreContext: case Op::Barrier: case Op::MapAddress: ctx_ = true; break;
                case Op::FloatMath: case Op::FloatOrder: guest_ = ctx_ = calls_ = true; break;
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
        leave_with_tag(exit);
        return true;
    }

    // Linked blocks: the stack the spills use, rounded for helper calls.
    std::int32_t spill_bytes() const { return (8 * static_cast<std::int32_t>(alloc_.slot_count()) + 15) & ~15; }

    bool linked(ExitId exit) const {
        return abi_.leave && exit < abi_.links.size() && block_.exit_ops(exit).empty() &&
               abi_.links[exit].kind != ExitLink::Kind::None;
    }

    // Leaves through a link, or puts the exit's tag in eax for the epilogue. The body is
    // complete and linked exits have no ops, so the spill slots are final.
    void leave_with_tag(ExitId exit) {
        using Kind = ExitLink::Kind;
        const auto& t = abi_.table;
        const auto word = [](std::int32_t at) { return x86::dword_ptr(kCtx, at); };
        if (!linked(exit)) {
            if (abi_.leave) a_.mov(word(t.current), Imm(abi_.number));
            a_.mov(x86::eax, Imm(block_.exit_tag(exit)));
            return;
        }
        const auto* to = &abi_.links[exit];
        if (const auto extra = spill_bytes()) a_.add(x86::rsp, extra);
        a_.sub(word(t.left), Imm(to->count));
        a_.mov(word(t.last), Imm(to->last));
        if (to->kind == Kind::Static) {
            a_.mov(x86::eax, Imm(to->pc));
            a_.jmp(x86::qword_ptr(kCtx, t.targets + 8 * static_cast<std::int32_t>(to->target)));
            return;
        }
        const auto outside = a_.new_label();
        a_.mov(x86::eax, x86::dword_ptr(guest_base(), static_cast<std::int32_t>(t.guest_pc)));
        a_.mov(x86::ecx, x86::eax);
        a_.sub(x86::ecx, Imm(t.base));
        a_.cmp(x86::ecx, Imm(t.limit));
        a_.jae(outside);
        a_.mov(x86::ecx, x86::dword_ptr(kCtx, x86::rcx, 0, t.index));  // one u32 per aligned word
        a_.jmp(x86::qword_ptr(kCtx, x86::rcx, 3, t.targets));
        a_.bind(outside);
        a_.jmp(Imm(t.miss));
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
                forget_pairs(static_cast<std::uint32_t>(inst.imm), 8);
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
                guard(addr, inst.aux, static_cast<std::uint32_t>(inst.imm >> 32), slow);
                jump_site(slow, static_cast<ExitId>(inst.imm));
                return true;
            }
            case Op::LoadRam: load_ram(inst, p); return true;
            case Op::LoadChecked: load_checked(inst, p); return true;
            case Op::StoreRam: store_ram(inst, p); return true;
            case Op::StoreChecked: store_checked(inst, p); return true;
            case Op::MapAddress: map_address(inst, p); return true;
            case Op::Barrier: barrier(inst, p); return true;
            case Op::NoteRamWrite: note_ram_write(inst, p); return true;
            case Op::WidenSingles: widen_singles(inst, p); return true;
            case Op::PackSingles: pack_singles(inst, p); return true;
            case Op::FloatMath: float_math(block_.float_op(inst), p); return true;
            case Op::ForgetPair: forget_pairs(static_cast<std::uint32_t>(inst.imm), 16); return true;
            case Op::FloatOrder: float_order(inst, p); return true;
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

    // To `slow` unless addr is aligned and below `end`, itself a multiple of the alignment.
    void guard(const x86::Gp& addr, unsigned alignment, std::uint32_t end, const Label& slow) {
        if (std::has_single_bit(end)) {
            // One test covers both high address bits and low alignment bits.
            a_.test(addr, Imm((0u - end) | (alignment - 1u)));
            a_.jnz(slow);
        } else if (alignment > 1) {
            // Rotate any unaligned bits above every possible aligned index.
            const auto shift = std::countr_zero(alignment);
            a_.mov(x86::eax, addr);
            a_.ror(x86::eax, shift);
            a_.cmp(x86::eax, Imm(end >> shift));
            a_.jae(slow);
        } else {
            a_.cmp(addr, Imm(end));
            a_.jae(slow);
        }
    }

    void store_checked(const Inst& inst, std::uint32_t p) {
        using namespace x86;
        const auto& check = block_.access_check(inst);
        const std::uint32_t bytes = inst.aux, tail = bytes - check.alignment;
        const auto at = use(inst.a, p);
        const auto v = use(inst.b, p);
        const auto miss = a_.new_label(), full = a_.new_label(), leave = a_.new_label(), done = a_.new_label();
        const auto far = check.far ? a_.new_label() : leave;
        const auto other = check.scratchpad_size ? a_.new_label() : far, filled = a_.new_label();
        guard(at.r32(), check.alignment, (check.limit - tail) & ~(check.alignment - 1), miss);
        if (const auto lines = abi_.marks.code_lines) {
            // Only a pair can reach a second line.
            for (std::uint32_t last = 0; last <= tail; last += check.alignment) {
                if (last) a_.lea(edx, ptr(at.r64(), static_cast<std::int32_t>(last)));
                else a_.mov(edx, at.r32());
                a_.shr(edx, 5);
                a_.cmp(byte_ptr(kCtx, rdx, 0, lines), 0);
                a_.jne(leave);
            }
        }
        store_ram(inst, p);
        a_.bind(done);

        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(miss);
        a_.lea(edx, ptr(at.r64(), static_cast<std::int32_t>(0u - check.gather)));
        a_.cmp(edx, Imm(kPage - static_cast<std::int32_t>(bytes)));
        a_.ja(other);
        a_.mov(rax, qword_ptr(kCtx, field(offsetof(Context, gather))));
        a_.test(rax, rax);
        a_.jz(leave);
        a_.mov(ecx, dword_ptr(rax, field(offsetof(GatherBuffer, count))));
        a_.lea(edx, ptr(rcx, static_cast<std::int32_t>(bytes)));
        a_.cmp(edx, Imm(GatherBuffer::kSize));
        a_.jae(full);
        a_.mov(dword_ptr(rax, field(offsetof(GatherBuffer, count))), edx);
        a_.lea(rcx, ptr(rax, rcx, 0, field(offsetof(GatherBuffer, data))));
        store_value(ptr(rcx), v, bytes);
        a_.inc(qword_ptr(kCtx, field(offsetof(Context, gathered))));
        a_.jmp(done);
        a_.bind(full);
        if (check.filled == kNoExit) {
            a_.mov(dword_ptr(kCtx, field(offsetof(Context, gather_full))), 1);
            a_.jmp(leave);
        } else {
            begin_call();
            a_.mov(rdx, v);
            a_.mov(rcx, kCtx);
            a_.mov(r8d, bytes);
            a_.call(qword_ptr(kCtx, field(offsetof(Context, fill_gather))));
            end_call();
            static_assert(Context::kFilled == 0 && Context::kNotFilled == 1);
            a_.cmp(eax, Imm(Context::kNotFilled));
            a_.jb(done);
            a_.je(leave);
            a_.jmp(filled);
        }
        if (check.scratchpad_size) {
            a_.bind(other);
            reach_scratchpad(at, bytes, check, far);
            a_.add(rdx, rax);
            store_value(ptr(rdx), v, bytes);
            a_.jmp(done);
        }
        if (check.far) {
            a_.bind(far);
            reach_far(at, bytes, true, leave);
            a_.mov(rdx, rax);
            store_value(ptr(rdx), v, bytes);
            a_.jmp(done);
        }
        a_.section(current);
        jump_site(leave, static_cast<ExitId>(inst.imm));
        if (check.filled != kNoExit) jump_site(filled, check.filled);
    }

    // rax = where the access goes.
    void reach_far(const x86::Gp& at, unsigned bytes, bool store, const Label& leave) {
        begin_call();
        a_.mov(x86::edx, at.r32());
        a_.mov(x86::rcx, kCtx);
        a_.mov(x86::r8d, bytes);
        a_.mov(x86::r9d, store ? 1 : 0);
        a_.call(x86::qword_ptr(kCtx, field(offsetof(Context, far_ram))));
        end_call();
        a_.test(x86::rax, x86::rax);
        a_.jz(leave);
    }

    // rax = the scratchpad, edx = the offset in it.
    void reach_scratchpad(const x86::Gp& at, unsigned bytes, const AccessCheck& check, const Label& leave) {
        a_.lea(x86::edx, x86::ptr(at.r64(), static_cast<std::int32_t>(0u - check.scratchpad)));
        a_.cmp(x86::edx, Imm(check.scratchpad_size - bytes));
        a_.ja(leave);
        if (check.alignment > 1) {
            a_.test(x86::edx, Imm(check.alignment - 1));
            a_.jnz(leave);
        }
        a_.mov(x86::rax, x86::qword_ptr(kCtx, field(offsetof(Context, scratchpad))));
        a_.test(x86::rax, x86::rax);
        a_.jz(leave);
    }

    void load_checked(const Inst& inst, std::uint32_t p) {
        const auto& check = block_.access_check(inst);
        const std::uint32_t bytes = inst.aux, tail = bytes - check.alignment;
        const auto at = use(inst.a, p);
        const auto d = def(inst, p);
        const auto miss = a_.new_label(), done = a_.new_label();
        guard(at.r32(), check.alignment, (check.limit - tail) & ~(check.alignment - 1), miss);
        load_value(d, x86::ptr(ram_base(), at), bytes);
        a_.bind(done);
        if (!check.scratchpad_size && !check.far) {
            jump_site(miss, static_cast<ExitId>(inst.imm));
            return;
        }
        const auto leave = a_.new_label(), far = check.far ? a_.new_label() : leave;
        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(miss);
        if (check.scratchpad_size) {
            reach_scratchpad(at, bytes, check, far);
            load_value(d, x86::ptr(x86::rax, x86::rdx), bytes);
            a_.jmp(done);
        }
        if (check.far) {
            a_.bind(far);
            reach_far(at, bytes, false, leave);
            load_value(d, x86::ptr(x86::rax), bytes);
            a_.jmp(done);
        }
        a_.section(current);
        jump_site(leave, static_cast<ExitId>(inst.imm));
    }

    // Big-endian. Uses rax if the host has no movbe.
    void store_value(x86::Mem to, const x86::Gp& v, unsigned bytes) {
        to.set_size(bytes);
        if (movbe_ && bytes >= 2) {
            if (bytes == 2) a_.movbe(to, v.r16());
            else if (bytes == 4) a_.movbe(to, v.r32());
            else a_.movbe(to, v.r64());
            return;
        }
        switch (bytes) {
            case 1: a_.mov(to, v.r8()); break;
            case 2:
                a_.mov(x86::eax, v.r32());
                a_.ror(x86::ax, 8);
                a_.mov(to, x86::ax);
                break;
            case 4:
                a_.mov(x86::eax, v.r32());
                a_.bswap(x86::eax);
                a_.mov(to, x86::eax);
                break;
            default:
                a_.mov(x86::rax, v.r64());
                a_.bswap(x86::rax);
                a_.mov(to, x86::rax);
                break;
        }
    }

    // All I32 definitions write a 32-bit register and spills preserve the
    // zero high half, so RAM accesses can use the physical address directly.
    void load_ram(const Inst& inst, std::uint32_t p) {
        const auto at = use(inst.a, p);
        const auto d = def(inst, p);
        load_value(d, x86::ptr(ram_base(), at), inst.aux);
    }

    // Big-endian, zero-extended.
    void load_value(const x86::Gp& d, x86::Mem from, unsigned bytes) {
        from.set_size(bytes);
        if (movbe_ && bytes >= 4) {
            if (bytes == 4) a_.movbe(d.r32(), from);
            else a_.movbe(d.r64(), from);
            return;
        }
        switch (bytes) {
            case 1: a_.movzx(d.r32(), from); break;
            case 2:
                a_.movzx(d.r32(), from);
                a_.ror(d.r16(), 8);
                break;
            case 4:
                a_.mov(d.r32(), from);
                a_.bswap(d.r32());
                break;
            default:
                a_.mov(d.r64(), from);
                a_.bswap(d.r64());
                break;
        }
    }

    void store_ram(const Inst& inst, std::uint32_t p) {
        const auto at = use(inst.a, p);
        const auto v = use(inst.b, p);
        if (const auto generations = abi_.marks.generations) {
            // All stores fit in a page except 8-byte pairs aligned to four.
            a_.mov(x86::ecx, at.r32());
            a_.shr(x86::ecx, 12);
            a_.inc(x86::qword_ptr(kCtx, x86::rcx, 3, generations));
            if (inst.aux == 8) {
                // As in Mem1Writes::note, increment each touched page once.
                const auto same = a_.new_label();
                a_.mov(x86::eax, at.r32());
                a_.and_(x86::eax, 4095);
                a_.cmp(x86::eax, 4088);
                a_.jbe(same);
                a_.inc(x86::qword_ptr(kCtx, x86::rcx, 3, generations + 8));
                a_.bind(same);
            }
        }
        store_value(x86::ptr(ram_base(), at), v, inst.aux);
    }

    // edx = the physical address; rax, rcx and r8 = scratch.
    void map_address(const Inst& inst, std::uint32_t p) {
        const bool write = (inst.imm & 1) != 0;
        const auto v = use(inst.a, p).r64();
        const auto slow = a_.new_label();
        const auto found = a_.new_label();
        a_.mov(x86::rdx, v);
        a_.sub(x86::rdx, Imm(-2147483648LL));  // from the window's start
        a_.mov(x86::ecx, x86::dword_ptr(kCtx, field(offsetof(Context, ram_size))));
        a_.cmp(x86::rdx, x86::rcx);
        a_.jb(found);
        a_.mov(x86::rax, v);
        a_.shr(x86::rax, 31);
        a_.jnz(slow);
        a_.mov(x86::ecx, v.r32());
        a_.shr(x86::ecx, 12);
        a_.mov(x86::eax, x86::ecx);
        a_.and_(x86::eax, Imm(kAddressMapEntries - 1));
        a_.shl(x86::eax, 4);
        a_.add(x86::rax, x86::qword_ptr(kCtx, field(offsetof(Context, address_map))));
        a_.cmp(x86::ecx, x86::dword_ptr(x86::rax, field(write ? offsetof(AddressMapEntry, writable)
                                                             : offsetof(AddressMapEntry, readable))));
        a_.jne(slow);
        a_.mov(x86::edx, v.r32());
        a_.add(x86::edx, x86::dword_ptr(x86::rax, field(offsetof(AddressMapEntry, delta))));
        a_.bind(found);
        if (inst.aux > 1) {
            a_.test(x86::edx, Imm(inst.aux - 1));
            a_.jnz(slow);
        }
        jump_site(slow, static_cast<ExitId>(inst.imm >> Inst::kBarrierExitShift));
        const auto d = def(inst, p);
        a_.mov(d.r32(), x86::edx);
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
        if (pairs_) {
            ++pair_clock_;
            a_.vmovq(new_pair(static_cast<std::uint32_t>(inst.imm)), x86::xmm0);
        }
        a_.cvtps2pd(x86::xmm1, x86::xmm0);
        if (static_cast<SingleLayout>(inst.aux) == SingleLayout::HighLow) {
            a_.ucomisd(x86::xmm1, x86::xmm1);
            a_.jp(slow);
            a_.movhlps(x86::xmm2, x86::xmm1);
            a_.ucomisd(x86::xmm2, x86::xmm2);
        } else {
            a_.ucomiss(x86::xmm0, x86::xmm0);  // the other lane is the same, or 1
        }
        a_.jp(slow);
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

    // Around a call from the middle of an operation: no allocated register changes. calls_ keeps
    // the stack aligned.
    void begin_call() {
        for (const auto& reg : {x86::r8, x86::r9, x86::r10, x86::r11}) a_.push(reg);
        a_.sub(x86::rsp, kShadowSpace);
    }
    void end_call() {
        a_.add(x86::rsp, kShadowSpace);
        for (const auto& reg : {x86::r11, x86::r10, x86::r9, x86::r8}) a_.pop(reg);
    }

    // Calls the helper of an operation with an inline fast path.
    void call_slow(const FloatOp& f) {
        begin_call();
        a_.mov(x86::rcx, kCtx);
        a_.mov(x86::rdx, Imm(f.arg0));
        a_.mov(x86::r8, Imm(f.arg1));
        a_.xor_(x86::r9d, x86::r9d);
        a_.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(f.slow)));
        a_.call(x86::rax);
        end_call();
    }

    void float_math(const FloatOp& f, std::uint32_t p) {
        using Kind = FloatOp::Kind;
        if (f.kind == Kind::Merge) return merge(f);
        if (single_math(f, p)) return;
        if (pairs_ && f.kind != Kind::Select && f.single && !f.pair) {
            ++pair_clock_;
            const auto d = new_pair(f.d);
            double_math(f, &d);
        } else {
            forget_pairs(f.d, 16);
            double_math(f, nullptr);
        }
    }

    // In doubles, then rounded. `d` gets a scalar single result as a pair.
    void double_math(const FloatOp& f, const x86::Vec* d) {
        using Kind = FloatOp::Kind;
        using Factor = FloatOp::Factor;
        using namespace x86;
        // A result below 2^127 cannot round up to infinity.
        alignas(16) static constexpr std::uint64_t constants[][2] = {
            {0x7FFFFFFFFFFFFFFF, 0x7FFFFFFFFFFFFFFF},
            {0x3810000000000000, 0x3810000000000000},  // 2^-126
            {0x47E0000000000000, 0x47E0000000000000},  // 2^127
            {0x8000000000000000, 0x8000000000000000},
            {0x000000001FFFFFFF, 0x000000001FFFFFFF},
            {0xFFFFFFFF10000000, 0xFFFFFFFF10000000},
            {0x8000000080000000, 0},
        };
        const auto constant = [](int i) { return ptr(rcx, 16 * i, 16); };
        const auto reg = [&](std::uint32_t offset) { return static_cast<std::int32_t>(offset); };
        const auto load = [&](const Vec& to, std::uint32_t offset) {
            if (f.pair) a_.movupd(to, xmmword_ptr(guest_base(), reg(offset)));
            else a_.movsd(to, qword_ptr(guest_base(), reg(offset)));
        };
        if (f.kind == Kind::Select) {
            load(xmm0, f.a);
            load(xmm1, f.c);
            load(xmm2, f.b);
            a_.xorpd(xmm3, xmm3);
            a_.cmppd(xmm3, xmm0, Imm(2));  // 0 <= a, false for a NaN
            a_.andpd(xmm1, xmm3);
            a_.andnpd(xmm3, xmm2);
            a_.orpd(xmm1, xmm3);
            if (f.pair) a_.movupd(xmmword_ptr(guest_base(), reg(f.d)), xmm1);
            else a_.movsd(qword_ptr(guest_base(), reg(f.d)), xmm1);
            return;
        }
        const bool fused = f.kind >= Kind::MulAdd, sum = f.kind == Kind::Sum0 || f.kind == Kind::Sum1;
        const auto slow = a_.new_label(), odd = a_.new_label(), good = a_.new_label(), done = a_.new_label();
        if (f.check_mode) {
            a_.test(byte_ptr(guest_base(), reg(f.mode)), Imm(3));
            a_.jnz(slow);
        }
        if (sum) {
            a_.movsd(xmm0, qword_ptr(guest_base(), reg(f.a)));
            a_.addsd(xmm0, qword_ptr(guest_base(), reg(f.b) + 8));
            if (f.kind == Kind::Sum0) {
                a_.movhpd(xmm0, qword_ptr(guest_base(), reg(f.c) + 8));
            } else {
                a_.movsd(xmm1, qword_ptr(guest_base(), reg(f.c)));
                a_.unpcklpd(xmm1, xmm0);
                a_.movapd(xmm0, xmm1);
            }
        } else {
            load(xmm0, f.kind == Kind::Round ? f.b : f.a);
        }
        if (f.kind >= Kind::Mul) {
            const auto lane = reg(f.c) + (f.factor == Factor::Second ? 8 : 0);
            if (f.single) {
                a_.mov(eax, dword_ptr(guest_base(), lane));
                if (f.pair && f.factor == Factor::Same) a_.or_(eax, dword_ptr(guest_base(), lane + 8));
                a_.test(eax, Imm(0x0FFFFFFF));
                a_.jnz(slow);
            }
            if (f.factor == Factor::Same) {
                load(xmm1, f.c);
            } else {
                a_.movsd(xmm1, qword_ptr(guest_base(), lane));
                a_.unpcklpd(xmm1, xmm1);
            }
        }
        if (f.kind != Kind::Mul && !sum) load(xmm2, f.b);
        if (f.pair) {
            a_.mov(rcx, Imm(reinterpret_cast<std::uintptr_t>(constants)));
            switch (f.kind) {
                case Kind::Add: a_.addpd(xmm0, xmm2); break;
                case Kind::Sub: a_.subpd(xmm0, xmm2); break;
                case Kind::Div: a_.divpd(xmm0, xmm2); break;
                case Kind::Mul: a_.mulpd(xmm0, xmm1); break;
                case Kind::MulAdd: a_.vfmadd213pd(xmm0, xmm1, xmm2); break;
                case Kind::MulSub: a_.vfmsub213pd(xmm0, xmm1, xmm2); break;
                default: break;
            }
            if (fused) {
                a_.movapd(xmm3, xmm0);
                a_.andpd(xmm3, constant(4));
                a_.pcmpeqd(xmm3, constant(5));  // the high halves never match
                a_.pmovmskb(eax, xmm3);
                a_.test(eax, eax);
                a_.jnz(slow);
            }
            a_.movapd(xmm3, xmm0);
            a_.andpd(xmm3, constant(0));
            a_.movapd(xmm4, xmm3);
            a_.cmppd(xmm3, constant(1), Imm(5));  // not below
            a_.cmppd(xmm4, constant(2), Imm(1));  // below
            a_.andpd(xmm3, xmm4);
            a_.movmskpd(eax, xmm3);
            a_.cmp(eax, 3);
            a_.jne(odd);
            a_.bind(good);
            a_.cvtpd2ps(xmm0, xmm0);
            a_.cvtps2pd(xmm0, xmm0);
        } else {
            switch (f.kind) {
                case Kind::Add: a_.addsd(xmm0, xmm2); break;
                case Kind::Sub: a_.subsd(xmm0, xmm2); break;
                case Kind::Div: a_.divsd(xmm0, xmm2); break;
                case Kind::Mul: a_.mulsd(xmm0, xmm1); break;
                case Kind::MulAdd: a_.vfmadd213sd(xmm0, xmm1, xmm2); break;
                case Kind::MulSub: a_.vfmsub213sd(xmm0, xmm1, xmm2); break;
                default: break;
            }
            a_.movq(rax, xmm0);
            if (fused && f.single) {
                a_.mov(edx, eax);
                a_.and_(edx, Imm(0x1FFFFFFF));
                a_.cmp(edx, Imm(0x10000000));
                a_.je(slow);
            }
            a_.shr(rax, 52);
            a_.and_(eax, Imm(0x7FF));
            a_.sub(eax, Imm(f.single ? 897 : 1));
            a_.cmp(eax, Imm(f.single ? 253 : 2046));
            a_.jae(odd);
            a_.bind(good);
            if (f.single) {
                a_.cvtsd2ss(xmm0, xmm0);
                if (d) a_.vinsertps(*d, xmm0, xmm0, Imm(0x1C));
                a_.cvtss2sd(xmm0, xmm0);
            }
        }
        if (f.kind == Kind::Round) {
            constexpr std::uint32_t kXx = 0x02000000, kFr = 0x00040000, kFi = 0x00020000;
            const auto exact = a_.new_label();
            a_.mov(eax, dword_ptr(guest_base(), reg(f.mode)));
            a_.and_(eax, Imm(static_cast<std::int32_t>(~(kFr | kFi))));
            a_.ucomisd(xmm0, xmm2);
            a_.je(exact);
            a_.test(eax, Imm(kXx));
            a_.jz(slow);
            a_.or_(eax, Imm(kFi));
            // Of the same sign: the larger pattern is the larger magnitude.
            a_.movq(rcx, xmm0);
            a_.movq(rdx, xmm2);
            a_.cmp(rcx, rdx);
            a_.jbe(exact);
            a_.or_(eax, Imm(kFr));
            a_.bind(exact);
            a_.mov(dword_ptr(guest_base(), reg(f.mode)), eax);
        }
        if (f.negate) {
            if (!f.pair) a_.mov(rcx, Imm(reinterpret_cast<std::uintptr_t>(constants)));
            a_.xorpd(xmm0, constant(3));
            if (d) a_.vxorps(*d, *d, constant(6));
        }
        if (f.kind == Kind::Sum1) {
            a_.movapd(xmm1, xmm0);
            a_.psrldq(xmm1, Imm(8));
        } else {
            a_.movq(xmm1, xmm0);
        }
        if (f.single && !f.pair) a_.unpcklpd(xmm0, xmm0);
        if (f.pair || f.single) a_.movupd(xmmword_ptr(guest_base(), reg(f.d)), xmm0);
        else a_.movsd(qword_ptr(guest_base(), reg(f.d)), xmm0);
        a_.movups(xmmword_ptr(guest_base(), reg(f.note)), xmm1);
        a_.bind(done);

        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(odd);  // still inline if every lane out of range is a zero
        if (f.pair) {
            a_.xorpd(xmm4, xmm4);
            a_.cmppd(xmm4, xmm0, Imm(0));
            a_.orpd(xmm4, xmm3);
            a_.movmskpd(eax, xmm4);
            a_.cmp(eax, 3);
            a_.je(good);
        } else {
            a_.movq(rax, xmm0);
            a_.add(rax, rax);
            a_.jz(good);
        }
        a_.bind(slow);
        call_slow(f);
        if (d) read_pair(*d, f.d);
        a_.jmp(done);
        a_.section(current);
    }

    void float_order(const Inst& inst, std::uint32_t p) {
        const auto& f = block_.float_op(inst);
        const auto d = def(inst, p).r32();
        const auto unordered = a_.new_label(), done = a_.new_label();
        a_.movsd(x86::xmm0, x86::qword_ptr(guest_base(), static_cast<std::int32_t>(f.a)));
        a_.ucomisd(x86::xmm0, x86::qword_ptr(guest_base(), static_cast<std::int32_t>(f.b)));
        a_.jp(unordered);
        a_.mov(d, 2);
        a_.mov(x86::eax, 8);
        a_.mov(x86::edx, 4);
        a_.cmovb(d, x86::eax);
        a_.cmova(d, x86::edx);
        a_.bind(done);
        auto* current = a_.current_section();
        a_.section(cold_);
        a_.bind(unordered);
        call_slow(f);
        a_.mov(d, 1);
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
        if (!inst.aux) forget_pairs();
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
    const BlockAbi& abi_;
    RegAlloc alloc_;
    std::vector<Move> moves_;
    std::vector<const Inst*> immediates_;
    std::vector<Site> sites_;
    Section* cold_ = nullptr;
    Section* first_cold_ = nullptr;
    Label epilogue_;
    const bool movbe_ = CpuInfo::host().features().x86().has_movbe();
    const bool pairs_ = abi_.leave != 0 && CpuInfo::host().features().x86().has_avx();  // see pair()
    bool ctx_ = false, guest_ = false, ram_ = false, calls_ = false;
};

}  // namespace
#endif

bool host_has_fma() {
#if EZY_JIT_AVAILABLE
    const auto& features = asmjit::CpuInfo::host().features().x86();
    return features.has_avx() && features.has_fma();
#else
    return false;
#endif
}

Compiled compile(const IrBlock& block, CodeBuffer& buffer, const BlockAbi& abi) {
#if EZY_JIT_AVAILABLE
    if (!buffer.available()) return {nullptr, CompileError::Unsupported};
    auto& impl = *buffer.impl_;
    asmjit::CodeHolder code;
    Errors errors;
    if (code.init(asmjit::Environment::host(), asmjit::CpuInfo::host().features()) != asmjit::Error::kOk) {
        return {nullptr, CompileError::Unsupported};
    }
    code.set_error_handler(&errors);
    asmjit::x86::Assembler assembler(&code);
    try {
        Emitter emitter(code, assembler, block, abi);
        if (!emitter.emit() || errors.failed) return {nullptr, CompileError::Unsupported};
        void* entry = nullptr;
        bool fits = false;
        if (impl.add(code, emitter.first_cold(), entry, fits) != asmjit::Error::kOk) return {nullptr, CompileError::Unsupported};
        if (!fits) return {nullptr, CompileError::OutOfSpace};
        return {reinterpret_cast<BlockFn>(entry), CompileError::None};
    } catch (const std::logic_error&) {  // the allocator rejected the block: the caller falls back
        return {nullptr, CompileError::Unsupported};
    }
#else
    (void)block;
    (void)buffer;
    (void)abi;
    return {nullptr, CompileError::Unsupported};
#endif
}

}  // namespace ezy::jit
