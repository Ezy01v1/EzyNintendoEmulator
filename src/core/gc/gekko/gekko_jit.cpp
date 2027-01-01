#include "gc/gekko/gekko_jit.hpp"

#include <chrono>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

#include "gc/gekko/gekko_fp.hpp"
#include "gc/memory.hpp"
#include "jit/jit.hpp"
#include "jit/x64_backend.hpp"

namespace ezy::gc {
namespace {

using namespace ppc_fields;
using jit::Cond;
using jit::Op;
using jit::Type;
using jit::Value;

constexpr std::uint32_t kBlockWords = 64;
// Seven low bits count retired instructions. The other 25 encode a signed
// word delta from block entry (24 for a relative b, plus its position).
// -64 MiB is unreachable by such a branch and denotes a PC written by the block.
static_assert(kBlockWords < 128);
constexpr std::uint32_t kStoredPc = 0x80000000u;
constexpr std::uint32_t pc_delta(std::uint32_t bytes) { return bytes << 5; }
constexpr std::size_t kArenaBudget = 96 * 1024 * 1024;
constexpr std::size_t kCodeBudget = 384 * 1024 * 1024; // used as blocks are compiled
// Of it, what prepare() may use for the blocks earlier sessions ran, and for the ones that may never run.
constexpr std::size_t kKnownBudget = 256 * 1024 * 1024, kGuessedBudget = 192 * 1024 * 1024;
constexpr std::uint32_t kPageBytes = 1u << jit::CodePages::kPageShift;
// The write-gather pipe through the SDK's uncached mapping, as an offset from 0x80000000.
constexpr std::uint32_t kPipeWindow = 0xC0000000u + Memory::kPipeBase - 0x80000000u;
// The locked cache, likewise.
constexpr std::uint32_t kScratchpadWindow = Memory::kLockedCacheBase - 0x80000000u;
constexpr std::uint32_t kPollingBranch = 0x4182FFF8u;  // beq -8

constexpr std::uint32_t gpr_offset(int index) {
    return static_cast<std::uint32_t>(offsetof(GekkoState, gpr)) + 4u * static_cast<std::uint32_t>(index);
}

std::uint32_t instruction_word(std::uint32_t bytes) {
    if constexpr (std::endian::native == std::endian::little) {
        return (bytes >> 24) | ((bytes >> 8) & 0xFF00u) | ((bytes << 8) & 0xFF0000u) | (bytes << 24);
    } else {
        return bytes;
    }
}

constexpr std::uint32_t kNeedsFp = 1, kNeedsRam = 2, kNeedsLsqe = 4, kSupervisor = 8, kCacheLoop = 16;
constexpr std::uint32_t fpr_offset(int index, int lane = 0) {
    return static_cast<std::uint32_t>(offsetof(GekkoState, fpr) + sizeof(PairedSingle) * index +
                                      sizeof(double) * lane);
}

// Inline arithmetic leaves FPSCR[FPRF] to be computed when somebody can read it: the first
// lane of the latest result, then the FPCC of a later compare if there was one.
void settle_fprf(GekkoState& state) {
    auto& late = state.late_fprf;
    if (late.result != GekkoState::LateFprf::kNone) fp::set_fprf(state, fp::classify_double(fp::from_bits(late.result)));
    if (late.compare) state.fpscr = (state.fpscr & ~Gekko::kFpscrFpcc) | (late.compare << 12);
    late = {};
}

// The SSE rounding control for each FPSCR[RN]: native code and the console round alike in the
// same mode.
#if defined(_M_X64) || defined(__x86_64__)
constexpr unsigned kNearest = _MM_ROUND_NEAREST;
constexpr std::array<unsigned, 4> kHostRounding = {kNearest, _MM_ROUND_TOWARD_ZERO, _MM_ROUND_UP, _MM_ROUND_DOWN};
void set_host_rounding(unsigned mode) { _MM_SET_ROUNDING_MODE(mode); }
#else  // no native code to run
constexpr unsigned kNearest = 0;
constexpr std::array<unsigned, 4> kHostRounding{};
void set_host_rounding(unsigned) {}
#endif
// For a call out of native code: the rest of the emulator runs to nearest.
class RoundToNearest {
public:
    explicit RoundToNearest(const GekkoState& state) : guest_(kHostRounding[state.fpscr & Gekko::kFpscrRn]) {
        if (guest_ != kNearest) set_host_rounding(kNearest);
    }
    ~RoundToNearest() {
        if (guest_ != kNearest) set_host_rounding(guest_);
    }
    RoundToNearest(const RoundToNearest&) = delete;
    RoundToNearest& operator=(const RoundToNearest&) = delete;

private:
    unsigned guest_;
};

// Only register arithmetic is admitted here. MSR[FP] is guarded at block entry,
// so the selected handlers cannot trap or access the bus across a native frame.
std::uint64_t arithmetic(jit::Context* ctx, std::uint64_t op, std::uint64_t word, std::uint64_t) noexcept {
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    settle_fprf(cpu.state());
    const RoundToNearest rounding(cpu.state());
    reinterpret_cast<GekkoOp>(op)(cpu, static_cast<std::uint32_t>(word));
    return 0;
}

std::uint64_t leading_zeros(jit::Context*, std::uint64_t value, std::uint64_t, std::uint64_t) noexcept {
    return static_cast<unsigned>(std::countl_zero(static_cast<std::uint32_t>(value)));
}

// Context::far_ram, at an offset from 0x80000000: what the pages or another BAT map.
std::uint8_t* far_ram(jit::Context* ctx, std::uint32_t at, std::uint32_t bytes, std::uint32_t store) noexcept {
    return GekkoOps::far_ram(*static_cast<Gekko*>(ctx->user), at + 0x80000000u, bytes, store != 0, ctx->ram, ctx->ram_size);
}

// dcbz and dcbz_l at an offset from 0x80000000. Gives 0 if that is the interpreter's. `from` is
// the instruction's physical address, plus 1 for dcbz_l.
std::uint64_t zero_line(jit::Context* ctx, std::uint64_t at, std::uint64_t ram_size, std::uint64_t from) noexcept {
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    const bool locked = from & 1;
    if (!(cpu.state().hid0 & Gekko::kHid0Dce) || (locked && !(cpu.state().hid2 & Gekko::kHid2Lce))) return 0;
    const auto line = static_cast<std::uint32_t>(at) & ~31u;
    if (line < ram_size) {
        // Clearing its own code: Gekko::keep_fetched_line.
        if (line + Gekko::kNearCode >= (from & ~std::uint64_t{31}) && line <= from + Gekko::kNearCode) return 0;
        const auto& writes = cpu.bus().mem1_writes();
        if (writes.code_lines && writes.code_lines[line >> Mem1Writes::line_shift]) return 0;
        writes.note(line, 32);
        std::memset(ctx->ram + line, 0, 32);
        return 1;
    }
    if (!ctx->scratchpad || line - kScratchpadWindow >= Memory::kLockedCacheSize) return 0;
    std::memset(ctx->scratchpad + (line - kScratchpadWindow), 0, 32);
    return 1;
}

std::uint64_t divide(jit::Context*, std::uint64_t left, std::uint64_t right, std::uint64_t is_signed) noexcept {
    const auto a = static_cast<std::uint32_t>(left), b = static_cast<std::uint32_t>(right);
    if (!is_signed) return b == 0 ? 0 : a / b;
    if (b == 0 || (a == 0x80000000u && b == ~0u)) return a >> 31 ? 0xFFFFFFFFu : 0u;
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(a) / static_cast<std::int32_t>(b));
}

// mtmsr that only switches interrupts, or RI. Anything else can change what the chain relies on.
enum : std::uint32_t { kRefused = 0, kDone = 1, kDoneAndLeave = 2 };
std::uint64_t switch_interrupts(jit::Context* ctx, std::uint64_t value, std::uint64_t, std::uint64_t) noexcept {
    auto& state = static_cast<Gekko*>(ctx->user)->state();
    const auto msr = static_cast<std::uint32_t>(value);
    if ((state.msr ^ msr) & ~(Gekko::kMsrEe | 2u)) return kRefused;
    state.msr = msr;
    return (msr & Gekko::kMsrEe) && (state.external_interrupt || state.decrementer_pending) ? kDoneAndLeave : kDone;
}

// The JIT has checked the entire aligned range, so no partial fault is possible.
template<bool Store>
std::uint64_t transfer_words(jit::Context* ctx, std::uint64_t first, std::uint64_t addr, std::uint64_t) noexcept {
    auto& regs = static_cast<Gekko*>(ctx->user)->state().gpr;
    if constexpr (Store)
        static_cast<Gekko*>(ctx->user)->bus().mem1_writes().note(addr, (32 - first) * 4);
    for (auto i = first; i < 32; ++i, addr += 4) {
        std::uint32_t value;
        if constexpr (Store) {
            value = instruction_word(regs[i]);
            std::memcpy(ctx->ram + addr, &value, 4);
        } else {
            std::memcpy(&value, ctx->ram + addr, 4);
            regs[i] = instruction_word(value);
        }
    }
    return 0;
}

#if defined(_MSC_VER)
__forceinline
#endif
bool matches_code(const std::uint32_t* code, unsigned words, const std::uint8_t* live) {
    const auto* saved = reinterpret_cast<const std::uint8_t*>(code);
    const auto size = words * sizeof(*code);
#if defined(_M_X64) || defined(__x86_64__)
    if (size >= 16) {
        // Compare the final overlapping vector rather than reading past a page.
        const auto difference = [&](std::size_t i) {
            return _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(live + i)),
                                 _mm_loadu_si128(reinterpret_cast<const __m128i*>(saved + i)));
        };
        auto mismatch = _mm_or_si128(difference(0), difference(size - 16));
        for (std::size_t i = 16; i < size - 16; i += 16) mismatch = _mm_or_si128(mismatch, difference(i));
        return _mm_movemask_epi8(_mm_cmpeq_epi8(mismatch, _mm_setzero_si128())) == 0xFFFF;
    }
#endif
    if (size == 12) return std::memcmp(saved, live, 12) == 0;
    if (size == 8) return std::memcmp(saved, live, 8) == 0;
    if (size == 4) return std::memcmp(saved, live, 4) == 0;
    return std::memcmp(saved, live, size) == 0;
}

// What a block is compiled for, besides its physical address.
constexpr std::uint32_t kFullRam = 1;   // DBATs map the last 8 MiB too
constexpr std::uint32_t kUnlinked = 2;  // it may run at any effective address
constexpr std::uint32_t kSplit = 4;     // it ends before the first instruction that needs a unit

class GekkoBlock {
public:
    GekkoBlock(std::uint32_t ram_size, std::uint32_t physical, bool anywhere, jit::Helper system_call, jit::Helper time_base)
        : system_call_(system_call), time_base_(time_base), ram_size_(ram_size), code_page_(physical & ~(kPageBytes - 1)), start_(0x80000000u + physical), anywhere_(anywhere) {}

    // A loop known to start here (thp.hpp). `helper` runs all of it if it can, and the block leaves for
    // what follows; otherwise the block goes on with the loop's own instructions.
    void video_loop(jit::Helper helper, std::uint32_t bytes) {
        requirements_ |= kNeedsRam | kNeedsFp | kNeedsLsqe;
        const auto done = ir_.call(helper, wide(ram_size_), wide(0), wide(0));
        ir_.exit_if(ir_.convert(Op::Trunc, Type::I32, done), add_exit(4, pc_delta(bytes), true));
    }

    bool emit(std::uint32_t word, std::uint32_t offset) {
        const auto opcode = word >> 26;
        switch (opcode) {
        case 4:
            if (xo10(word) == 1014) return zero(word, offset, true);
            if (const auto form = xo10(word) & 63; form == 6 || form == 7 || form == 38 || form == 39) {  // psq_lx, psq_stx
                requirements_ |= kNeedsRam | kNeedsFp;
                const bool update = form >= 38;
                const auto index = gpr(rb(word));
                quantized(word, offset, ra(word) == 0 && !update ? index : ir_.binary(Op::Add, gpr(ra(word)), index), update,
                          (form & 1) != 0, (word >> 10 & 1) != 0);
                return true;
            }
            [[fallthrough]];
        case 59: case 63:
            return floating(word);
        case 7: // mulli
            store_gpr(rd(word), ir_.binary(Op::Mul, gpr(ra(word)), imm(simm(word))));
            return true;
        case 8: // subfic
        case 12: case 13: { // addic, addic.
            const auto a = gpr(ra(word)), b = imm(simm(word));
            const auto result = opcode == 8 ? ir_.binary(Op::Sub, b, a) : ir_.binary(Op::Add, a, b);
            set_carry(opcode == 8 ? ir_.compare(Cond::GeU, b, a) : ir_.carry_add(a, b));
            produce(rd(word), result, opcode == 13);
            return true;
        }
        case 10: // cmpli
        case 11: // cmpi
            compare(crfd(word), gpr(ra(word)), imm(opcode == 10 ? uimm(word) : simm(word)), opcode == 10);
            return true;
        case 14: // addi
        case 15: // addis
            store_gpr(rd(word), ir_.add_offset(ra(word) == 0 ? imm(0) : gpr(ra(word)),
                                                 opcode == 14 ? simm(word) : uimm(word) << 16));
            return true;
        case 17: { // sc
            if (word != 0x44000002u || anywhere_) return false;
            flush_gprs();
            const auto done = ir_.call(system_call_, wide(start_ + offset), wide(0), wide(0));
            ir_.exit_if(ir_.compare(Cond::Eq, ir_.convert(Op::Trunc, Type::I32, done), imm(0)), add_exit(offset, pc_delta(offset)));
            gprs_[9] = gprs_[10] = {};
            return true;
        }
        case 16: // bc
        case 18: // b
            branch(word, offset, opcode == 16);
            return true;
        case 19:
            if (const auto xo = xo10(word); xo == 449 || xo == 417 || xo == 33 || xo == 193 || xo == 289 || xo == 257 || xo == 129 || xo == 225) {
                const auto cr = load(offsetof(GekkoState, cr));
                const auto a = ir_.binary(Op::Shr, cr, imm(31 - ra(word)));
                auto b = ir_.binary(Op::Shr, cr, imm(31 - rb(word)));
                // cror, crorc, crnor; crxor, creqv; crand, crandc, crnand
                const auto op = xo == 449 || xo == 417 || xo == 33 ? Op::Or : xo == 193 || xo == 289 ? Op::Xor : Op::And;
                if (xo == 417 || xo == 129) b = ir_.binary(Op::Xor, b, imm(1));
                const auto shift = 31 - rd(word);
                auto bit = ir_.binary(Op::And, ir_.binary(op, a, b), imm(1));
                if (xo == 33 || xo == 289 || xo == 225) bit = ir_.binary(Op::Xor, bit, imm(1));
                const auto keep = ir_.binary(Op::And, cr, imm(~(1u << shift)));
                store(offsetof(GekkoState, cr), ir_.binary(Op::Or, keep, ir_.binary(Op::Shl, bit, imm(shift))));
                return true;
            }
            if (xo10(word) == 0) { // mcrf
                const auto cr = load(offsetof(GekkoState, cr));
                const auto field = ir_.binary(Op::And, ir_.binary(Op::Shr, cr, imm(static_cast<std::uint32_t>(28 - 4 * crfs(word)))), imm(15));
                const auto shift = static_cast<std::uint32_t>(28 - 4 * crfd(word));
                const auto keep = ir_.binary(Op::And, cr, imm(~(0xFu << shift)));
                store(offsetof(GekkoState, cr), ir_.binary(Op::Or, keep, ir_.binary(Op::Shl, field, imm(shift))));
                return true;
            }
            if (xo10(word) != 16 && (xo10(word) != 528 || (rd(word) & 4) == 0)) return false;
            branch(word, offset, true);
            return true;
        case 32: case 33: case 34: case 35: // lwz, lbz and updates
        case 36: case 37: case 38: case 39: // stw, stb
        case 40: case 41: case 42: case 43: // lhz, lha
        case 44: case 45: // sth
        case 48: case 49: case 50: case 51: // lfs, lfd
        case 52: case 53: case 54: case 55: // stfs, stfd
        case 56: case 57: case 60: case 61: // psq_l, psq_st and updates
            return memory(word, offset, opcode, false);
        case 46: case 47: // lmw, stmw
            return memory(word, offset, opcode, false);
        case 20: // rlwimi
        case 21: // rlwinm
        case 23: { // rlwnm
            const auto source = gpr(rd(word));
            const int shift = rb(word);
            const auto rotated = opcode == 23 ? ir_.binary(Op::Rol, source, gpr(shift))
                : shift == 0 ? source : ir_.binary(Op::Rol, source, imm(static_cast<std::uint32_t>(shift)));
            const auto mask = rotate_mask(mb(word), me(word));
            auto result = mask == ~0u ? rotated : ir_.binary(Op::And, rotated, imm(mask));
            if (opcode == 20)
                result = ir_.binary(Op::Or, result, ir_.binary(Op::And, gpr(ra(word)), imm(~mask)));
            produce(ra(word), result, rc(word));
            return true;
        }
        case 24: // ori
        case 25: // oris
        case 26: // xori
        case 27: // xoris
        case 28: // andi.
        case 29: { // andis.
            const Op op = opcode < 26 ? Op::Or : opcode < 28 ? Op::Xor : Op::And;
            const auto immediate = uimm(word) << ((opcode & 1u) != 0 ? 16 : 0);
            produce(ra(word), ir_.binary(op, gpr(rd(word)), imm(immediate)), opcode >= 28);
            return true;
        }
        case 31: {
            // These X forms have the corresponding D opcode minus 32 in XO[0:4].
            const auto xo = xo10(word);
            const auto d = 32u + (xo >> 5);
            if ((xo & 31) == 23 && (d <= 45 || (d >= 48 && d <= 55)))
                return memory(word, offset, d, true);
            if (xo == 983) return memory(word, offset, 52, true, true);  // stfiwx
            if (xo == 1014) return zero(word, offset, false);
            if (xo == 146) { // mtmsr
                flush_gprs();
                requirements_ |= kSupervisor;
                const auto result = ir_.convert(Op::Trunc, Type::I32,
                                                ir_.call(switch_interrupts, ir_.convert(Op::Zext32, Type::I64, gpr(rd(word))), wide(0), wide(0)));
                ir_.exit_if(ir_.compare(Cond::Eq, result, imm(kRefused)), add_exit(offset, pc_delta(offset)));
                ir_.exit_if(ir_.compare(Cond::Eq, result, imm(kDoneAndLeave)), add_exit(offset + 4, pc_delta(offset + 4)));
                return true;
            }
            if (const auto number = spr_number(word); xo == 371 && (number == spr::kTbl || number == spr::kTbu)) { // mftb
                const auto time = ir_.call(time_base_, wide(offset / 4), wide(number == spr::kTbu), wide(0));
                store_gpr(rd(word), ir_.convert(Op::Trunc, Type::I32, time));
                return true;
            }
            return emit_extended(word);
        }
        default:
            return false;
        }
    }

    bool complete() const { return branched_; }
    // What the instructions so far need of the processor's state.
    std::uint32_t requirements() const { return requirements_; }
    std::span<const jit::BlockExit> exits() const { return exits_; }
    // Per exit: the next PC it leaves for, relative to the block (kStoredPc: in GekkoState::pc),
    // or kNoLink where the instruction at that PC has to be interpreted.
    static constexpr std::uint32_t kNoLink = 1;
    std::span<const std::uint32_t> next_pcs() const { return next_pcs_; }

    jit::IrBlock finish(std::uint32_t bytes) {
        flush_gprs();
        if (branched_ && branch_tag_ == kStoredPc) {
            store(offsetof(GekkoState, pc), next_pc_);
        }
        ir_.exit(add_exit(bytes, branched_ ? branch_tag_ : pc_delta(bytes), true));
        exits_.back().kind = requirements_;
        return ir_.finish();
    }

private:
    Value wide(std::uint64_t v) { return ir_.constant(Type::I64, v); }

    bool floating(std::uint32_t word) {
        const auto opcode = word >> 26;
        const auto xo = xo10(word);
        const bool pair = opcode == 4;
        const int d = rd(word), b = rb(word);
        if (!rc(word) && opcode != 59 && (xo == 40 || xo == 72 || xo == 136 || xo == 264)) {
            requirements_ |= kNeedsFp;
            if (pair && xo == 72) {  // ps_mr
                ir_.float_math({.kind = jit::FloatOp::Kind::Merge, .left = 0, .right = 1, .d = fpr_offset(d), .a = fpr_offset(b), .b = fpr_offset(b)});
                return true;
            }
            for (int lane = 0; lane < (pair ? 2 : 1); ++lane) {
                auto value = ir_.load_guest(Type::I64, fpr_offset(b, lane));
                if (xo == 40) value = ir_.binary(Op::Xor, value, wide(fp::kSign));
                if (xo == 136) value = ir_.binary(Op::Or, value, wide(fp::kSign));
                if (xo == 264) value = ir_.binary(Op::And, value, wide(~fp::kSign));
                store(fpr_offset(d, lane), value);
            }
            return true;
        }
        if (pair && !rc(word) && (xo == 528 || xo == 560 || xo == 592 || xo == 624)) {
            requirements_ |= kNeedsFp;
            ir_.float_math({.kind = jit::FloatOp::Kind::Merge, .left = static_cast<std::uint8_t>((xo >> 6) & 1),
                            .right = static_cast<std::uint8_t>((xo >> 5) & 1), .d = fpr_offset(d), .a = fpr_offset(ra(word)), .b = fpr_offset(b)});
            return true;
        }

        const int a = xo & 31;
        const bool common = a == 18 || a == 20 || a == 21 || a == 25 || a >= 28;
        const bool paired = pair && ((a >= 10 && a <= 15) || a == 23 || a == 24 || a == 26 ||
                                     xo == 0 || xo == 32 || xo == 64 || xo == 96);
        const bool scalar = opcode == 63 && (a == 23 || a == 26 || xo == 0 || xo == 32 ||
                                             xo == 12 || xo == 14 || xo == 15);
        if (!common && !paired && !scalar && !(opcode == 59 && a == 24)) return false;
        requirements_ |= kNeedsFp;
        const auto& t = gekko_decode_tables();
        const auto handler = (pair ? t.op4 : opcode == 59 ? t.op59 : t.op63)[xo];
        jit::FloatOp f{.pair = pair, .single = opcode != 63, .d = fpr_offset(d), .a = fpr_offset(ra(word)),
                       .b = fpr_offset(b), .c = fpr_offset(rc_field(word)), .mode = offsetof(GekkoState, fpscr),
                       .note = offsetof(GekkoState, late_fprf), .slow = arithmetic,
                       .arg0 = reinterpret_cast<std::uintptr_t>(handler), .arg1 = word};
        if ((opcode == 63 && (xo == 0 || xo == 32)) || (pair && (xo & ~96) == 0)) {
            if (pair && (xo & 64)) f.a += sizeof(double), f.b += sizeof(double);
            const auto order = ir_.float_order(f);
            store(offsetof(GekkoState, late_fprf) + offsetof(GekkoState::LateFprf, compare), order);
            const auto shift = static_cast<std::uint32_t>(28 - 4 * crfd(word));
            const auto kept = ir_.binary(Op::And, load(offsetof(GekkoState, cr)), imm(~(0xFu << shift)));
            store(offsetof(GekkoState, cr), ir_.binary(Op::Or, kept, ir_.binary(Op::Shl, order, imm(shift))));
            return true;
        }
        if (!rc(word) && (a != 12 || pair || xo == 12) && inline_float(f, a)) {
            f.check_mode = false;  // execute() has the host round in the guest's mode
            ir_.float_math(f);
            return true;
        }
        // Record forms update CR in the helper.
        cr_ = {};
        ir_.call(arithmetic, wide(reinterpret_cast<std::uintptr_t>(handler)), wide(word), wide(0));
        return true;
    }

    // Completes `f` for the operation with the 5-bit extended opcode `xo`.
    static bool inline_float(jit::FloatOp& f, int xo) {
        using Kind = jit::FloatOp::Kind;
        using Factor = jit::FloatOp::Factor;
        if (f.pair && xo >= 12 && xo <= 15) {
            f.kind = xo < 14 ? Kind::Mul : Kind::MulAdd;
            f.factor = xo & 1 ? Factor::Second : Factor::First;
        } else if (f.pair && (xo == 10 || xo == 11)) {
            f.kind = xo == 10 ? Kind::Sum0 : Kind::Sum1;
        } else if (xo == 12) {  // frsp, among the scalars
            f.kind = Kind::Round;
            f.single = true;
        } else {
            switch (xo) {
            case 18: f.kind = Kind::Div; break;
            case 23: f.kind = Kind::Select; break;
            case 20: f.kind = Kind::Sub; break;
            case 21: f.kind = Kind::Add; break;
            case 25: f.kind = Kind::Mul; break;
            case 28: case 30: f.kind = Kind::MulSub; break;
            case 29: case 31: f.kind = Kind::MulAdd; break;
            default: return false;
            }
            f.negate = xo >= 30;
        }
        static const bool fma = jit::host_has_fma();
        return f.kind < Kind::MulAdd || fma;
    }

    Value imm(std::uint32_t value) { return ir_.constant(Type::I32, value); }
    Value load(std::uint32_t offset) {
        if (offset == offsetof(GekkoState, cr) && cr_.id != jit::Inst::kNone) return cr_;
        return ir_.load_guest(Type::I32, offset);
    }
    void store(std::uint32_t offset, Value value) {
        if (offset == offsetof(GekkoState, cr)) cr_ = value;
        ir_.store_guest(offset, value);
    }
    // Keep each new value in the allocator until an exit can observe it.
    // Multiple writes to the same register only commit the last one.
    Value gpr(int index) {
        auto& reg = gprs_[static_cast<std::size_t>(index)];
        if (reg.id == jit::Inst::kNone) reg = load(gpr_offset(index));
        return reg;
    }
    void store_gpr(int index, Value value) {
        gprs_[static_cast<std::size_t>(index)] = value;
        dirty_gprs_ |= 1u << index;
    }
    void flush_gprs() {
        while (dirty_gprs_) {
            const auto index = std::countr_zero(dirty_gprs_);
            store(gpr_offset(index), gpr(index));
            dirty_gprs_ &= dirty_gprs_ - 1;
        }
    }

    jit::ExitId add_exit(std::uint32_t offset, std::uint32_t pc_tag, bool link = false) {
        exits_.push_back({.cycles = offset / 4, .instructions = offset / 4});
        next_pcs_.push_back(!link ? kNoLink : pc_tag == kStoredPc ? kStoredPc
                                  : static_cast<std::uint32_t>(static_cast<std::int32_t>(pc_tag) >> 5));
        // Return the retired prefix directly. The dispatcher never has to
        // follow a second pointer to look up this count after a native call.
        return ir_.add_exit((offset / 4) | pc_tag);
    }

    // A paired transfer in the format its GQR has when it runs.
    void quantized(std::uint32_t word, std::uint32_t offset, Value ea, bool update, bool is_store, bool one) {
        flush_gprs();
        const auto helper = is_store ? (one ? GekkoOps::transfer_pair<true, true> : GekkoOps::transfer_pair<true, false>)
                                     : (one ? GekkoOps::transfer_pair<false, true> : GekkoOps::transfer_pair<false, false>);
        const auto failed = ir_.call(helper, wide(std::uint64_t{ram_size_} << 32 | word), wide(code_page_),
                                     ir_.convert(Op::Zext32, Type::I64, ea), true);
        if (!is_store) ir_.forget_pair(fpr_offset(rd(word)));
        ir_.exit_if(ir_.convert(Op::Trunc, Type::I32, failed), add_exit(offset, pc_delta(offset)));
        if (update) store_gpr(ra(word), ea);
    }

    // `raw`: a stfiwx, an indexed stfs of the register's low word as it is.
    bool memory(std::uint32_t word, std::uint32_t offset, std::uint32_t form, bool indexed, bool raw = false) {
        const auto opcode = form & ~1u;
        const bool multiple = opcode == 46;
        const bool update = !multiple && (form & 1) != 0;
        const bool paired = opcode == 56 || opcode == 60;
        const bool floating_point = opcode >= 48;
        const bool is_store = multiple ? form == 47 : (opcode & 4) != 0;
        const bool is_double = opcode == 50 || opcode == 54;
        const unsigned bytes = multiple ? 4u * (32u - static_cast<unsigned>(rd(word))) : is_double || (paired && !(word & 0x8000)) ? 8u :
                               floating_point ? 4u : opcode >= 40 ? 2u : (opcode & 2) ? 1u : 4u;
        if ((!indexed && !update && ra(word) == 0) || ram_size_ < bytes) return false;
        // Both address guards and transfer helpers can observe this prefix.
        flush_gprs();
        requirements_ |= kNeedsRam;
        if (floating_point) requirements_ |= kNeedsFp;
        if (paired) {
            const auto index = (word >> 12) & 7;
            requirements_ |= kNeedsLsqe;
            // Keep the common GQR0 float path inline. Other registers often
            // select integer formats and can change between visits.
            if (index != 0) {
                const auto distance = static_cast<std::uint32_t>(static_cast<std::int32_t>(word << 20) >> 20);
                quantized(word, offset, ir_.add_offset(gpr(ra(word)), distance), update, is_store, (word & 0x8000) != 0);
                return true;
            }
            requirements_ |= 1u << (is_store ? 16 : 8);
        }
        const auto displacement = paired ? static_cast<std::uint32_t>(static_cast<std::int32_t>(word << 20) >> 20)
                                         : simm(word);
        // Entry checks the live cached MEM1 BAT. A different alias, IO or a split
        // access leaves the current instruction to the interpreter, with its PC intact.
        auto base = ra(word) == 0 && !update ? imm(0) : gpr(ra(word));
        if (indexed) base = ir_.binary(Op::Add, base, gpr(rb(word)));
        const auto addr = ir_.add_offset(base, (indexed ? 0u : displacement) - 0x80000000u);
        const auto fallback = add_exit(offset, pc_delta(offset));
        jit::AccessCheck check{.scratchpad = kScratchpadWindow, .scratchpad_size = Memory::kLockedCacheSize, .far = true};
        // Paired floats often start at a 4-byte boundary. The host loads the pair
        // unaligned, but both halves must fit in the guarded RAM range.
        const auto alignment = paired || multiple ? 4u : bytes;
        const auto tail = bytes - alignment;
        check.alignment = alignment;
        check.limit = ram_size_;
        if (is_store && !multiple) {
            Value value;
            if (is_double) value = ir_.load_guest(Type::I64, fpr_offset(rd(word)));
            else if (raw) value = ir_.load_guest(Type::I32, fpr_offset(rd(word)));
            else if (floating_point) {
                const auto format = !paired ? jit::SingleStore::Scalar :
                                    bytes == 4 ? jit::SingleStore::First : jit::SingleStore::Pair;
                value = ir_.pack_singles(fpr_offset(rd(word)), format);
            } else value = gpr(rd(word));
            check.gather = kPipeWindow;
            // With an update that exit would have to store rA.
            if (!update) check.filled = add_exit(offset + 4, pc_delta(offset + 4));
            ir_.store_checked(addr, value, bytes, check, fallback);
            if (update) store_gpr(ra(word), ir_.add_offset(addr, 0x80000000u));
            return true;
        }
        if (multiple) {
            ir_.guard_ram(addr, alignment, ram_size_ - tail, fallback);
            if (is_store) {
                // Reject starts in [code_page - tail, code_page + page_size).
                const auto distance = ir_.add_offset(addr, tail - code_page_);
                ir_.exit_if(ir_.compare(Cond::LtU, distance, imm(kPageBytes + tail)), fallback);
            }
            ir_.call(is_store ? transfer_words<true> : transfer_words<false>, wide(rd(word)),
                     ir_.convert(Op::Zext32, Type::I64, addr), wide(0));
            if (!is_store) {
                for (std::size_t i = rd(word); i < gprs_.size(); ++i) gprs_[i] = {};
            }
            return true;
        }
        if (is_double) {
            store(fpr_offset(rd(word)), ir_.load_checked(Type::I64, addr, bytes, check, fallback));
        } else if (floating_point) {
            const auto layout = !paired ? jit::SingleLayout::Duplicate :
                                (word & 0x8000) ? jit::SingleLayout::AppendOne : jit::SingleLayout::HighLow;
            ir_.widen_singles(fpr_offset(rd(word)), ir_.load_checked(Type::I64, addr, bytes, check, fallback), layout);
        } else {
            auto result = ir_.load_checked(Type::I32, addr, bytes, check, fallback);
            if (opcode == 42) result = ir_.convert(Op::Sext16, Type::I32, result);
            store_gpr(rd(word), result);
        }
        if (update) store_gpr(ra(word), ir_.add_offset(addr, 0x80000000u));
        return true;
    }

    void compare(int field, Value lhs, Value rhs, bool is_unsigned) {
        const auto order = ir_.order_bits(lhs, rhs, is_unsigned);
        const auto summary_overflow = ir_.binary(Op::Shr, load(offsetof(GekkoState, xer)), imm(31));
        const auto shift = static_cast<std::uint32_t>(28 - 4 * field);
        const auto result = ir_.binary(Op::Shl, ir_.binary(Op::Or, order, summary_overflow), imm(shift));
        const auto preserved = ir_.binary(Op::And, load(offsetof(GekkoState, cr)), imm(~(0xFu << shift)));
        store(offsetof(GekkoState, cr), ir_.binary(Op::Or, preserved, result));
    }

    void set_carry(Value carry) {
        const auto xer = ir_.binary(Op::And, load(offsetof(GekkoState, xer)), imm(~Gekko::kXerCa));
        store(offsetof(GekkoState, xer), ir_.binary(Op::Or, xer, ir_.binary(Op::Shl, carry, imm(29))));
    }

    Value carry() { return ir_.binary(Op::And, ir_.binary(Op::Shr, load(offsetof(GekkoState, xer)), imm(29)), imm(1)); }
    // rD = a + b + CA, with its carry out.
    void add_extended(std::uint32_t word, Value a, Value b) {
        const auto in = carry(), partial = ir_.binary(Op::Add, a, b);
        set_carry(ir_.binary(Op::Or, ir_.carry_add(a, b), ir_.carry_add(partial, in)));
        produce(rd(word), ir_.binary(Op::Add, partial, in), rc(word));
    }

    // dcbz, dcbz_l
    bool zero(std::uint32_t word, std::uint32_t offset, bool locked) {
        flush_gprs();
        requirements_ |= kNeedsRam;
        auto base = gpr(rb(word));
        if (ra(word)) base = ir_.binary(Op::Add, gpr(ra(word)), base);
        const auto done = ir_.call(zero_line, ir_.convert(Op::Zext32, Type::I64, ir_.add_offset(base, 0x80000000u)),
                                   wide(ram_size_), wide((start_ - 0x80000000u + offset) | (locked ? 1u : 0u)));
        ir_.exit_if(ir_.compare(Cond::Eq, ir_.convert(Op::Trunc, Type::I32, done), imm(0)),
                    add_exit(offset, pc_delta(offset)));
        return true;
    }

    void produce(int index, Value result, bool record) {
        store_gpr(index, result);
        if (record) compare(0, result, imm(0), false);
    }

    bool emit_extended(std::uint32_t word) {
        Op op;
        switch (xo10(word)) {
        case 0: // cmp
        case 32: // cmpl
            compare(crfd(word), gpr(ra(word)), gpr(rb(word)), xo10(word) == 32);
            return true;
        case 83: // mfmsr
            requirements_ |= kSupervisor;
            store_gpr(rd(word), load(offsetof(GekkoState, msr)));
            return true;
        case 339: // mfspr
        case 467: { // mtspr
            const auto reg = spr_number(word);
            // The other GQRs are read at each transfer, but GQR0 chooses what execute() may enter.
            if (reg > spr::kGqr0 && reg < spr::kGqr0 + 8) {
                requirements_ |= kSupervisor;
                const auto gqr = static_cast<std::uint32_t>(offsetof(GekkoState, gqr)) + 4u * static_cast<std::uint32_t>(reg - spr::kGqr0);
                if (xo10(word) == 339) store_gpr(rd(word), load(gqr));
                else store(gqr, gpr(rd(word)));
                return true;
            }
            if (reg != spr::kLr && reg != spr::kCtr) return false;
            constexpr std::uint32_t lr = offsetof(GekkoState, lr), ctr = offsetof(GekkoState, ctr);
            const auto field = reg == spr::kLr ? lr : ctr;
            if (xo10(word) == 339) store_gpr(rd(word), load(field));
            else store(field, gpr(rd(word)));
            return true;
        }
        case 54: case 86: case 246: case 278: case 598: case 854: case 982: // (598: sync)
            return true; // cache hints and barriers, as in the single-threaded interpreter
        case 470: // dcbi
            requirements_ |= kSupervisor;
            return true;
        case 24: case 536: { // slw, srw: bit 5 shifts the whole word out.
            const auto shift = gpr(rb(word));
            const auto result = ir_.binary(xo10(word) == 24 ? Op::Shl : Op::Shr, gpr(rd(word)), shift);
            produce(ra(word), ir_.select(ir_.binary(Op::And, shift, imm(32)), imm(0), result), rc(word));
            return true;
        }
        case 824: { // srawi: CA is set iff a negative source loses any set bit.
            const auto value = gpr(rd(word));
            const auto shift = static_cast<unsigned>(rb(word));
            const auto lost = ir_.binary(Op::And, value, imm((1u << shift) - 1));
            const auto carry = ir_.binary(Op::And, ir_.binary(Op::Shr, value, imm(31)),
                                          ir_.compare(Cond::Ne, lost, imm(0)));
            set_carry(carry);
            produce(ra(word), ir_.binary(Op::Sar, value, imm(shift)), rc(word));
            return true;
        }
        case 792: { // sraw: a count of 32 to 63 leaves only the sign.
            const auto value = gpr(rd(word)), count = gpr(rb(word));
            const auto all = ir_.binary(Op::And, count, imm(32));
            const auto shift = ir_.select(all, imm(31), count);
            const auto below = ir_.binary(Op::Sub, ir_.binary(Op::Shl, imm(1), shift), imm(1));
            const auto lost = ir_.select(all, value, ir_.binary(Op::And, value, below));
            set_carry(ir_.binary(Op::And, ir_.binary(Op::Shr, value, imm(31)), ir_.compare(Cond::Ne, lost, imm(0))));
            produce(ra(word), ir_.binary(Op::Sar, value, shift), rc(word));
            return true;
        }
        case 922: case 954:
            produce(ra(word), ir_.convert(xo10(word) == 922 ? Op::Sext16 : Op::Sext8,
                                          Type::I32, gpr(rd(word))), rc(word));
            return true;
        case 11: case 75:
            produce(rd(word), ir_.binary(xo10(word) == 11 ? Op::MulHiU : Op::MulHiS, gpr(ra(word)), gpr(rb(word))),
                    rc(word));
            return true;
        case 144: { // mtcrf
            std::uint32_t mask = 0;
            for (int field = 0; field < 8; ++field)
                if (word >> (19 - field) & 1) mask |= 0xF0000000u >> (4 * field);
            const auto kept = ir_.binary(Op::And, load(offsetof(GekkoState, cr)), imm(~mask));
            store(offsetof(GekkoState, cr), ir_.binary(Op::Or, kept, ir_.binary(Op::And, gpr(rd(word)), imm(mask))));
            return true;
        }
        case 19: // mfcr
            store_gpr(rd(word), load(offsetof(GekkoState, cr)));
            return true;
        case 60: case 412: {
            const auto inv = ir_.binary(Op::Xor, gpr(rb(word)), imm(~0u));
            produce(ra(word), ir_.binary(xo10(word) == 60 ? Op::And : Op::Or, gpr(rd(word)), inv), rc(word));
            return true;
        }
        case 459: case 491: { // divwu, divw, without OE
            const auto operand = [&](int index) { return ir_.convert(Op::Zext32, Type::I64, gpr(index)); };
            const auto quotient = ir_.call(divide, operand(ra(word)), operand(rb(word)), wide(xo10(word) == 491));
            produce(rd(word), ir_.convert(Op::Trunc, Type::I32, quotient), rc(word));
            return true;
        }
        case 235: // mullw
            produce(rd(word), ir_.binary(Op::Mul, gpr(ra(word)), gpr(rb(word))), rc(word));
            return true;
        case 124: op = Op::Nor; break;
        case 26: { // cntlzw
            const auto source = ir_.convert(Op::Zext32, Type::I64, gpr(rd(word)));
            const auto count = ir_.call(leading_zeros, source, wide(0), wide(0));
            produce(ra(word), ir_.convert(Op::Trunc, Type::I32, count), rc(word));
            return true;
        }
        case 8: // subfc, without OE
        case 40: { // subf, without OE
            const auto a = gpr(ra(word)), b = gpr(rb(word));
            if (xo10(word) == 8) set_carry(ir_.compare(Cond::GeU, b, a));
            produce(rd(word), ir_.binary(Op::Sub, b, a), rc(word));
            return true;
        }
        case 10: { // addc, without OE like the next ones
            const auto a = gpr(ra(word)), b = gpr(rb(word));
            set_carry(ir_.carry_add(a, b));
            produce(rd(word), ir_.binary(Op::Add, a, b), rc(word));
            return true;
        }
        case 136: // subfe
            add_extended(word, ir_.binary(Op::Xor, gpr(ra(word)), imm(~0u)), gpr(rb(word)));
            return true;
        case 138: // adde
            add_extended(word, gpr(ra(word)), gpr(rb(word)));
            return true;
        case 200: // subfze
            add_extended(word, ir_.binary(Op::Xor, gpr(ra(word)), imm(~0u)), imm(0));
            return true;
        case 202: // addze
            add_extended(word, gpr(ra(word)), imm(0));
            return true;
        case 232: // subfme
            add_extended(word, ir_.binary(Op::Xor, gpr(ra(word)), imm(~0u)), imm(~0u));
            return true;
        case 234: // addme
            add_extended(word, gpr(ra(word)), imm(~0u));
            return true;
        case 104: // neg, without OE
            produce(rd(word), ir_.binary(Op::Sub, imm(0), gpr(ra(word))), rc(word));
            return true;
        case 266: // add, without OE
            produce(rd(word), ir_.binary(Op::Add, gpr(ra(word)), gpr(rb(word))), rc(word));
            return true;
        case 28: op = Op::And; break;
        case 316: op = Op::Xor; break;
        case 444: op = Op::Or; break;
        default: return false;
        }
        produce(ra(word), ir_.binary(op, gpr(rd(word)), gpr(rb(word))), rc(word));
        return true;
    }

    void branch(std::uint32_t word, std::uint32_t offset, bool conditional) {
        flush_gprs();
        const bool indirect = (word >> 26) == 19;
        const bool tests_condition = conditional && (rd(word) & 20) != 20;
        const bool link = rc(word);
        const auto displacement = conditional ? simm(word) & ~3u
            : static_cast<std::uint32_t>(static_cast<std::int32_t>(word << 6) >> 6) & ~3u;
        const bool relative = !indirect && !aa(word);
        const bool forward = relative && tests_condition && displacement > 4 && displacement < 0x80000000u &&
                             forward_exits_ < 6;
        // Read an indirect target before updating LR or CTR.
        if (indirect)
            next_pc_ = ir_.binary(Op::And, load(xo10(word) == 16 ? offsetof(GekkoState, lr) : offsetof(GekkoState, ctr)), imm(~3u));
        else if (!relative) next_pc_ = imm(displacement);
        branch_tag_ = relative ? pc_delta(offset + displacement) : kStoredPc;
        if (link)
            store(offsetof(GekkoState, lr), anywhere_ ? ir_.add_offset(load(offsetof(GekkoState, pc)), offset + 4)
                                                   : imm(start_ + offset + 4));
        if (tests_condition) {
            const int options = rd(word);
            // The side that leaves here: the branch if it is relative, else falling through.
            Value count_ok;
            if ((options & 4) == 0) {
                const auto count = ir_.binary(Op::Sub, load(offsetof(GekkoState, ctr)), imm(1));
                store(offsetof(GekkoState, ctr), count);
                count_ok = ir_.compare(((options & 2) != 0) == (relative || (options & 16) == 0) ? Cond::Eq : Cond::Ne,
                                       count, imm(0));
            }
            Value condition_ok;
            if ((options & 16) == 0) {
                const auto mask = 1u << (31 - ra(word));
                const auto bit = ir_.binary(Op::And, load(offsetof(GekkoState, cr)), imm(mask));
                condition_ok = ir_.compare(Cond::Eq, bit,
                                           imm(((options & 8) != 0) == (relative || (options & 4) == 0) ? mask : 0));
            }
            auto leave = (options & 4) ? condition_ok : count_ok;
            if ((options & 20) == 0) {
                leave = ir_.binary(Op::And, count_ok, condition_ok);
                if (!relative) leave = ir_.compare(Cond::Eq, leave, imm(0));
            }
            if (!relative) {
                ir_.exit_if(leave, add_exit(offset + 4, pc_delta(offset + 4), true));
            } else {
                ir_.exit_if(leave, add_exit(offset + 4, branch_tag_, true));
                // Keep short forward conditional fall-through paths in one native
                // block. The taken side retires only its prefix.
                if (forward) {
                    ++forward_exits_;
                    return;
                }
                branch_tag_ = pc_delta(offset + 4);
            }
        }
        branched_ = true;
    }

    jit::Helper system_call_, time_base_;
    std::uint32_t ram_size_;
    std::uint32_t requirements_ = 0;
    std::uint32_t code_page_;
    std::uint32_t start_;  // the block's effective address, unless it runs anywhere
    bool anywhere_;
    std::vector<jit::BlockExit> exits_;
    std::vector<std::uint32_t> next_pcs_;
    jit::IrBuilder ir_;
    std::array<Value, 32> gprs_{};
    std::uint32_t dirty_gprs_ = 0;
    Value cr_, next_pc_;
    std::uint32_t branch_tag_ = kStoredPc;
    unsigned forward_exits_ = 0;
    bool branched_ = false;
};

}  // namespace

namespace {
constexpr std::size_t kNumbers = 1u << 20;
constexpr std::size_t kPageSize = 4096;
constexpr std::size_t rounded(std::size_t bytes) { return (bytes + kPageSize - 1) & ~(kPageSize - 1); }
}  // namespace

GekkoJit::GekkoJit(std::span<std::uint8_t> ram, std::uint32_t min_words, bool track_writes)
    : ram_(ram), code_limit_(kFastRamSize), data_limit_(kFullRamSize), min_words_(std::max(1u, min_words)), cache_(static_cast<std::uint32_t>(ram.size()), kCodeBudget) {
    const auto generations = rounded(sizeof(Chain));
    const auto lines = generations + rounded(((ram.size() + kPageBytes - 1) >> Mem1Writes::shift) * sizeof(std::uint64_t));
    const auto numbers = lines + rounded((ram.size() >> Mem1Writes::line_shift) + 1);
    const auto targets = numbers + rounded(ram.size());
    storage_.reset(std::calloc(1, targets + kNumbers * sizeof(std::uint64_t) + kPageSize));
    if (!storage_) throw std::bad_alloc();
    auto* base = reinterpret_cast<std::uint8_t*>(rounded(reinterpret_cast<std::uintptr_t>(storage_.get())));
    chain_ = new (base) Chain{};
    generations_ = reinterpret_cast<std::uint64_t*>(base + generations);
    code_lines_ = base + lines;
    numbers_ = reinterpret_cast<std::uint32_t*>(base + numbers);
    targets_ = reinterpret_cast<std::uint64_t*>(base + targets);
    if (track_writes) dispatcher_ = make_dispatcher(static_cast<std::int32_t>(targets));
    targets_[0] = dispatcher_.miss;
    // Enter newly encountered code earlier, but keep the longer cooldown
    // after an unsupported instruction or a failed memory guard.
    std::ranges::fill(visits_, static_cast<std::uint8_t>(kThreshold - 48));
    chain_->owner = this;
    chain_->context.fill_gather = fill_gather;
    chain_->context.far_ram = far_ram;
    chain_->context.ram = ram.data();
    chain_->context.ram_size = static_cast<std::uint32_t>(ram.size());
}

bool GekkoJit::available() { return jit::available(); }

void GekkoJit::flush() {
    for (std::size_t n = 1; n < linked_.size(); ++n) numbers_[linked_[n].physical >> 2] = 0;
    linked_.resize(1);
    returns_.clear();
    after_.clear();
    next_target_ = 1;
    unlinked_.clear();
    std::fill_n(code_lines_, ram_.size() >> Mem1Writes::line_shift, std::uint8_t{0});
    cache_.flush();
}

void GekkoJit::drop(std::uint32_t number) {
    linked_[number].valid = false;
    targets_[number] = dispatcher_.miss;
}

void GekkoJit::drop_all() {
    for (std::uint32_t n = 1; n < linked_.size(); ++n) drop(n);
}

// A block starts at most kBlockWords - 1 instructions before one it contains, on the same page.
void GekkoJit::code_written(std::size_t at, std::size_t bytes) noexcept {
    const auto line = at >> Mem1Writes::line_shift, last = (at + bytes - 1) >> Mem1Writes::line_shift;
    const auto begin = line << Mem1Writes::line_shift, end = std::min((last + 1) << Mem1Writes::line_shift, ram_.size());
    const auto reach = std::size_t{kBlockWords - 1} * 4;
    for (auto first = std::max(begin & ~std::size_t{kPageBytes - 1}, begin < reach ? 0 : begin - reach); first < end; first += 4) {
        const auto number = numbers_[first >> 2];
        if (number && linked_[number].valid && first + std::size_t{linked_[number].words} * 4 > begin) drop(number);
    }
    std::fill_n(code_lines_ + line, last - line + 1, std::uint8_t{0});
}

void GekkoJit::recheck_code() {
    for (std::size_t page = 0; page < (ram_.size() + kPageBytes - 1) >> Mem1Writes::shift; ++page) ++generations_[page];
    for (std::uint32_t n = 1; n < linked_.size(); ++n)
        if (linked_[n].valid && !same_code(linked_[n])) drop(n);
}

std::uint32_t GekkoJit::number_of(std::uint32_t physical) {
    auto& number = numbers_[physical >> 2];
    if (!number) {
        number = static_cast<std::uint32_t>(linked_.size());
        linked_.push_back({.physical = physical});
        targets_[number] = dispatcher_.miss;
    }
    return number;
}

bool GekkoJit::same_code(const Translation& t) const { return matches_code(t.code, t.words, ram_.data() + t.physical); }

// The translation of what is in RAM now.
GekkoJit::Translation& GekkoJit::translate(std::uint32_t physical, std::uint32_t key) {
    if (cache_.arena_bytes() >= kArenaBudget || linked_.size() + 2 * kBlockWords >= kNumbers) flush();
    const bool linked = !(key & kUnlinked);
    const auto* block = cache_.find(physical, key);
    if (!block || !matches_code(block->code.data(), block->words, ram_.data() + physical))
        block = &compile(physical, key, linked ? number_of(physical) : 0);
    auto needs = block->fn ? block->exits.back().kind : 0u;
    // dcbi/dcbf/dcbst + addi rN,rN,32 + bdnz -8. These cache hints
    // have no memory side effects in our model. Keep the dcbi privilege guard.
    if (block->fn && block->words == 3 && instruction_word(block->code[2]) == 0x4200FFF8u) {
        const auto hint = instruction_word(block->code[0]);
        const auto step = instruction_word(block->code[1]);
        const auto reg = static_cast<unsigned>(rd(step));
        if ((hint >> 26) == 31 && (xo10(hint) == 470 || xo10(hint) == 86 || xo10(hint) == 54) &&
            reg && step == (0x38000020u | (reg << 21) | (reg << 16)))
            needs |= kCacheLoop;
    }
    const auto line = physical >> Mem1Writes::line_shift, last = (physical + 4 * block->words - 1) >> Mem1Writes::line_shift;
    std::fill_n(code_lines_ + line, last - line + 1, std::uint8_t{1});
    const auto number = linked ? number_of(physical) : 0;  // compile() may have dropped them all
    auto& t = linked ? linked_[number] : unlinked_[std::uint64_t{key & ~kSplit} << 32 | physical];
    t = {block->code.data(), block->fn, block->words, needs, physical, true, (key & kSplit) != 0};
    // run_chain() steps through cache loops without running them.
    if (linked) targets_[number] = t.fn && !(needs & kCacheLoop) ? reinterpret_cast<std::uintptr_t>(t.fn) : dispatcher_.miss;
    // Nothing links to where a call comes back to, nor to the functions only called through a
    // pointer, which are likely to follow the end of another one.
    if (linked && t.fn && physical + 4 * t.words < ram_.size() && !numbers_[(physical + 4 * t.words) >> 2]) {
        const auto end = instruction_word(t.code[t.words - 1]);
        const auto opcode = end >> 26;
        if (opcode == 16 || opcode == 18 || opcode == 19) (end & 1u ? returns_ : after_).push_back(physical + 4 * t.words);
    }
    return t;
}

std::uint32_t GekkoJit::block_at(std::uintptr_t native) const {
    const Translation* found = nullptr;
    for (const auto& t : linked_) {
        const auto at = reinterpret_cast<std::uintptr_t>(t.fn);
        if (t.fn && at <= native && (!found || at > reinterpret_cast<std::uintptr_t>(found->fn))) found = &t;
    }
    constexpr std::uintptr_t kLongest = 16 * 1024;
    return found && native - reinterpret_cast<std::uintptr_t>(found->fn) < kLongest ? 0x80000000u + found->physical : 0;
}

void GekkoJit::set_known_code(std::vector<KnownBlock> blocks) {
    known_ = std::move(blocks);
    known_keys_.clear();
    for (const auto& b : known_) known_keys_.insert(b.hash ^ std::uint64_t{b.physical} << 32);
    next_known_ = 0;
    rest_ = 0;
}

void GekkoJit::remember(const Translation& t) {
    constexpr std::size_t kMost = 200'000;
    if (!t.fn || known_.size() >= kMost) return;
    const auto hash = code_hash(reinterpret_cast<const std::uint8_t*>(t.code), t.words);
    if (!known_keys_.insert(hash ^ std::uint64_t{t.physical} << 32).second) return;
    known_.push_back({t.physical, static_cast<std::uint16_t>(t.words), static_cast<std::uint16_t>(t.split), hash});
}

void GekkoJit::prepare_block(std::uint32_t physical, bool split) {
    auto& t = translate(physical, linked_key_ | (split ? kSplit : 0u));
    ++prepared_;
    if (!t.fn) return;
    t.unused = true;
    targets_[numbers_[physical >> 2]] = dispatcher_.miss;
}

bool GekkoJit::prepare(std::chrono::steady_clock::time_point until) {
    if (!dispatcher_.enter || !linking_) return false;
    const auto in_time = [&] { return std::chrono::steady_clock::now() < until; };
    const auto limit = std::min(code_limit_, static_cast<std::uint32_t>(ram_.size()));
    // Code is loaded over other code in many games: look at all of them again now and then.
    if (rest_ > 0) {
        --rest_;
    } else {
        while (next_known_ < known_.size() && cache_.code().used() < kKnownBudget) {
            if (next_known_ % 64 == 0 && !in_time()) return true;
            const auto b = known_[next_known_++];
            if (b.physical + 4u * b.words > limit) continue;
            if (const auto number = numbers_[b.physical >> 2]) {
                const auto& t = linked_[number];
                if (t.valid || t.cooling) continue;
            }
            if (code_hash(ram_.data() + b.physical, b.words) != b.hash) continue;
            prepare_block(b.physical, b.split != 0);
            pass_found_ = true;
            if (!in_time()) return true;
        }
        next_known_ = 0;
        if (!std::exchange(pass_found_, false)) rest_ = 30;
    }
    while (cache_.code().used() < kGuessedBudget && cache_.arena_bytes() < kArenaBudget / 2 && linked_.size() < kNumbers / 2) {
        if (!in_time()) return true;
        if (next_target_ >= linked_.size()) {
            auto& more = returns_.empty() ? after_ : returns_;
            if (more.empty()) return false;
            auto at = more.back();
            more.pop_back();
            if (&more == &after_)  // functions may be aligned
                for (int i = 0; i < 7 && at < limit && !(ram_[at] | ram_[at + 1] | ram_[at + 2] | ram_[at + 3]); ++i) at += 4;
            if (at < limit) (void)number_of(at);
            continue;
        }
        const auto& t = linked_[next_target_++];
        if (t.words || t.physical >= limit) continue;
        prepare_block(t.physical, false);
    }
    return false;
}

const jit::Block& GekkoJit::compile(std::uint32_t physical, std::uint32_t key, std::uint32_t number) {
    const auto started = std::chrono::steady_clock::now();
    const auto bytes = std::min(ram_.size() - physical,
                                static_cast<std::size_t>(kPageBytes - (physical & (kPageBytes - 1))));
    std::array<std::uint32_t, kBlockWords> words{};
    const auto count = std::min(words.size(), bytes / sizeof(words[0]));
    std::memcpy(words.data(), ram_.data() + physical, count * sizeof(words[0]));

    const bool linked = !(key & kUnlinked);
    const auto block_ram = std::min((key & kFullRam) ? data_limit_ : kFastRamSize, static_cast<std::uint32_t>(ram_.size()));
    GekkoBlock builder(block_ram, physical, !linked, system_call, time_base);
    std::uint32_t compiled = 0, before_units = 0;  // the instructions that need no unit
    const auto video = [&](std::uint32_t at) { return linked && jit::host_has_fma() ? thp::loop_at(ram_, at) : thp::Loop::None; };
    const auto start = [&] {
        if (const auto loop = video(physical); loop != thp::Loop::None)
            builder.video_loop(loop == thp::Loop::Rows      ? video_loop<thp::Loop::Rows>
                               : loop == thp::Loop::Columns ? video_loop<thp::Loop::Columns>
                                                            : video_loop<thp::Loop::Codes>, thp::loop_bytes(loop));
    };
    start();
    while (compiled < count && builder.emit(instruction_word(words[compiled]), compiled * 4u)) {
        ++compiled;
        if (video(physical + 4 * compiled) != thp::Loop::None) break;  // in a block of its own
        if (!(builder.requirements() & ~kNeedsRam)) before_units = compiled;
        if (builder.complete()) break;
    }
    if ((key & kSplit) && before_units != 0 && before_units != compiled) {
        builder = GekkoBlock(block_ram, physical, !linked, system_call, time_base);
        start();
        for (compiled = 0; compiled < before_units; ++compiled) builder.emit(instruction_word(words[compiled]), compiled * 4u);
    }

    // Remember fallback PCs as well as the blocks admitted by the caller.
    jit::Block block{.fn = nullptr, .key = key, .paddr = physical, .words = 1, .min_cycles = 0, .exits = {}, .code = {}};
    if (compiled >= min_words_) {
        const auto ir = builder.finish(compiled * 4u);
        jit::BlockAbi abi{.marks = {offset(generations_), offset(code_lines_)}};
        std::array<jit::ExitLink, 2 * kBlockWords + 1> links{};
        const auto link = [&] {
            // All current helpers leave LR alone, including quantized transfers.
            abi.leave = dispatcher_.leave;
            abi.cached_word = offsetof(GekkoState, lr);
            abi.table = {.targets = offset(targets_), .index = offset(numbers_), .left = offsetof(Chain, left),
                         .blocked = offsetof(Chain, blocked), .last = offsetof(Chain, last), .current = offsetof(Chain, current),
                         .guest_pc = offsetof(GekkoState, pc), .base = 0x80000000u,
                         .limit = std::min(code_limit_, static_cast<std::uint32_t>(ram_.size())), .miss = dispatcher_.miss};
            abi.number = number;
            abi.pc = 0x80000000u + physical;
            abi.words = compiled;
            abi.needs = builder.exits().back().kind & ~kNeedsRam;  // run_chain() checks that one
            const auto next = builder.next_pcs();
            for (std::size_t i = 0; i < next.size(); ++i) {
                if (next[i] == GekkoBlock::kNoLink) continue;
                auto& to = links[i];
                to = {.count = builder.exits()[i].instructions};
                to.last = 0x80000000u + physical + 4 * to.count - 4;
                if (next[i] == kStoredPc) {
                    to.kind = jit::ExitLink::Kind::Dynamic;
                    continue;
                }
                const auto dest = physical + next[i];
                // run_chain() has to see polling loops come round.
                const bool polls = 0x80000000u + dest == to.last - 8 &&
                                   instruction_word(words[to.count - 1]) == kPollingBranch;
                if (dest >= code_limit_ || dest >= ram_.size() || polls) continue;
                to.kind = jit::ExitLink::Kind::Static;
                to.target = number_of(dest);
                to.pc = 0x80000000u + dest;
            }
            abi.links = std::span(links).first(next.size());
        };
        if (linked) link();
        auto result = jit::compile(ir, cache_.code(), abi);
        if (result.error == jit::CompileError::OutOfSpace) {
            flush();
            if (linked) {
                number = number_of(physical);
                link();
            }
            result = jit::compile(ir, cache_.code(), abi);
        }
        if (result.fn != nullptr) {
            block.fn = result.fn;
            block.words = compiled;
            block.min_cycles = compiled;
        }
    }
    const auto& stored = cache_.insert(block, builder.exits(), std::span(words).first(block.words));
    ++compiled_;
    compile_ns_ += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started).count());
    return stored;
}

// A loop of the video library, from the registers it starts with. Gives 0 if this is not the usual
// case, or an event is due before its end: then the game's own code goes on from where it is.
template <thp::Loop Which>
std::uint64_t GekkoJit::video_loop(jit::Context* ctx, std::uint64_t ram_size, std::uint64_t, std::uint64_t) noexcept {
    constexpr std::uint32_t kTypes = 7, kBase = 0x80000000u;
    auto& chain = *reinterpret_cast<Chain*>(ctx);
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    auto& state = cpu.state();
    // Host memory for RAM or the locked cache, without code if it is written.
    const auto& writes = cpu.bus().mem1_writes();
    const auto physical = [&](std::uint32_t ea, std::uint32_t bytes, bool store) -> std::optional<std::uint32_t> {
        if (std::uint64_t{ea - kBase} + bytes <= ram_size) return ea - kBase;
        const auto at = cpu.try_data_address(ea, store), last = cpu.try_data_address(ea + bytes - 1, store);
        if (!at || !last || *last - *at != bytes - 1 || !is_ram(*at, bytes, ctx->ram_size)) return {};
        return at;
    };
    const auto find = [&](std::uint32_t ea, std::uint32_t bytes, bool store) -> std::uint8_t* {
        if (const auto line = ea - Memory::kLockedCacheBase; line < Memory::kLockedCacheSize)
            return ctx->scratchpad && line + bytes <= Memory::kLockedCacheSize ? ctx->scratchpad + line : nullptr;
        const auto at = physical(ea, bytes, store);
        if (!at) return nullptr;
        if (store) {
            const auto* lines = writes.code_lines;
            if (!lines || std::any_of(lines + (*at >> Mem1Writes::line_shift), lines + ((*at + bytes - 1) >> Mem1Writes::line_shift) + 1,
                                      [](auto mark) { return mark != 0; }))
                return nullptr;
            writes.note(*at, bytes);
        }
        return ctx->ram + *at;
    };
    auto& r = state.gpr;
    const auto left = chain.left - static_cast<std::int32_t>(kBlockWords);
    unsigned count = 0;

    if constexpr (Which == thp::Loop::Codes) {
        constexpr std::int32_t kMostInACode = 200;
        constexpr std::uint32_t kAt = 1692;
        if (left < 2 * kMostInACode) return 0;
        const auto word = [](const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; };
        const auto* table = find(r[8], thp::kTableBytes, false);
        auto* at = find(r[3] + kAt, 4, true);
        if (!table || !at || r[7] != r[8] + 32 || r[11] != ~0u) return 0;
        const thp::CodeTables tables{.table = table, .values = find(word(table + thp::kValuesAt), 256, false), .zigzag = find(r[10], thp::kZigzagBytes, false)};
        auto* out = find(r[4], 128, true);
        if (!tables.values || !tables.zigzag || !out) return 0;
        thp::Codes codes{.word = r[0], .bit = r[6], .at = word(at), .place = r[5]};
        const auto page = [](void* owner, std::uint32_t ea) -> const std::uint8_t* { return (*static_cast<decltype(find)*>(owner))(ea, 4096, false); };
        const bool ended = thp::read_codes(codes, tables, out, page, const_cast<void*>(static_cast<const void*>(&find)),
                                           static_cast<unsigned>(left - kMostInACode), count);
        r[0] = codes.word, r[6] = codes.bit, r[5] = codes.place;
        for (int i = 0; i < 4; ++i) at[i] = static_cast<std::uint8_t>(codes.at >> (24 - 8 * i));
        if (!ended) {
            chain.left -= static_cast<std::int32_t>(count);
            return 0;
        }
    } else {
        constexpr bool kColumns = Which == thp::Loop::Columns;
        constexpr std::int32_t kMostInstructions = 500;
        const auto& gqr = state.gqr;
        const auto times = state.ctr;
        if (left < kMostInstructions || (state.fpscr & Gekko::kFpscrRn) || ((gqr[0] | gqr[0] >> 16) & kTypes) || times == 0 || times > (kColumns ? 3u : 8u))
            return 0;
        thp::Constants constants;
        for (std::size_t i = 0; i < constants.size(); ++i) {
            const auto& from = state.fpr[25 + i];
            constants[i] = static_cast<float>(from.ps0);
            if (from.ps0 != from.ps1 || from.ps0 != constants[i]) return 0;
        }
        const auto scale = [](std::uint32_t format, int sign) {
            return std::bit_cast<float>(static_cast<std::uint32_t>(127 + sign * (static_cast<int>(format << 18) >> 26)) << 23);
        };
        if constexpr (kColumns) {
            if ((gqr[6] & kTypes) != 4) return 0;  // to bytes
            const auto pairs = times + 1;
            const auto* in = find(r[10], 224 + 8 * pairs, false);
            auto* top = find(r[6], 24 + 2 * pairs, true);
            auto* bottom = find(r[7], 24 + 2 * pairs, true);
            if (!in || !top || !bottom) return 0;
            count = thp::transform_columns(in, top, bottom, pairs, constants, scale(gqr[6], 1));
            if (!count) return 0;
            for (const std::size_t i : {4, 5, 6, 7}) r[i] += 2 * times;
            r[10] += 8 * times;
        } else {
            if ((gqr[5] >> 16 & kTypes) != 7) return 0;  // from signed 16 bits
            const auto* in = find(r[3], 16 * times, false);
            const auto* factors = find(r[5], 32 * times, false);
            auto* out = find(r[10] + 8, 32 * times, true);
            if (!in || !factors || !out) return 0;
            count = thp::transform_rows(in, factors, out, times, constants, scale(gqr[5] >> 16, -1));
            if (!count) return 0;
            r[3] += 16 * times, r[5] += 32 * times, r[10] += 32 * times;
        }
        state.ctr = 0;
    }
    chain.left -= static_cast<std::int32_t>(count) - 1;  // the exit counts the other one
    return 1;
}

// The SDK's system call only flushes the write buffer: it sets a HID0 bit and clears it again,
// for which there is nothing to do here. With exactly that handler, does all of it, with the
// time it takes. Otherwise gives 0.
std::uint64_t GekkoJit::system_call(jit::Context* ctx, std::uint64_t pc, std::uint64_t, std::uint64_t) noexcept {
    // mfspr r9,HID0; ori r10,r9,8; mtspr HID0,r10; isync; sync; mtspr HID0,r9; rfi
    constexpr std::array<std::uint32_t, 7> kHandler{0x7D30FAA6, 0x612A0008, 0x7D50FBA6, 0x4C00012C, 0x7C0004AC, 0x7D30FBA6, 0x4C000064};
    auto& chain = *reinterpret_cast<Chain*>(ctx);
    auto& state = static_cast<Gekko*>(ctx->user)->state();
    // No event before the end of this block.
    if (chain.left < static_cast<std::int32_t>(kBlockWords + kHandler.size())) return 0;
    // Entering and leaving the exception has to give this MSR back.
    if (state.msr & (Gekko::kMsrIp | Gekko::kMsrPow | Gekko::kMsrIle | Gekko::kMsrLe)) return 0;
    for (std::size_t i = 0; i < kHandler.size(); ++i) {
        std::uint32_t word;
        std::memcpy(&word, ctx->ram + 0xC00 + 4 * i, 4);
        if (instruction_word(word) != kHandler[i]) return 0;
    }
    state.srr0 = static_cast<std::uint32_t>(pc) + 4;
    state.srr1 = state.msr & 0x87C0FFFFu;
    state.gpr[9] = state.hid0;
    state.gpr[10] = state.hid0 | 8u;
    chain.left -= static_cast<std::int32_t>(kHandler.size());
    return 1;
}

// The time base `before` instructions into the block that runs, which the chain has not counted yet.
std::uint64_t GekkoJit::time_base(jit::Context* ctx, std::uint64_t before, std::uint64_t upper, std::uint64_t) noexcept {
    const auto& chain = *reinterpret_cast<const Chain*>(ctx);
    const auto cycles = chain.clock - static_cast<std::uint32_t>(chain.left) + static_cast<std::uint32_t>(before);
    const auto now = static_cast<const Gekko*>(ctx->user)->state().tb + cycles / 12;
    return upper ? now >> 32 : static_cast<std::uint32_t>(now);
}

// The store that completes a burst of the write-gather pipe, and with it the CP's work.
std::uint32_t GekkoJit::fill_gather(jit::Context* ctx, std::uint64_t value, std::uint32_t bytes) noexcept {
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    const RoundToNearest rounding(cpu.state());
    try {
        cpu.bus().store_gathered(value, bytes);
    } catch (...) {
        reinterpret_cast<Chain*>(ctx)->owner->failure_ = std::current_exception();
        return jit::Context::kNotFilled;
    }
    return interrupted(cpu.state()) ? jit::Context::kFilledAndLeave : jit::Context::kFilled;
}

void GekkoJit::check(const Gekko& cpu) {
    if (!failure_) return;
    try {
        std::rethrow_exception(std::exchange(failure_, {}));
    } catch (const BusError& e) {
        throw BusError(e, cpu.pc());  // as step() does
    }
}

bool GekkoJit::interrupted(const GekkoState& state) {
    return (state.msr & Gekko::kMsrEe) != 0 && (state.external_interrupt || state.decrementer_pending);
}

std::uint32_t GekkoJit::run(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t cycles) {
    std::uint32_t last = 0;
    return execute(cpu, cycle_limit, last, true, cycles);
}

std::uint32_t GekkoJit::run_chain(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last, std::uint32_t cycles) {
    // A timer or interrupt can cut a hot block short. Back off only when
    // the block itself cannot run, never for a short scheduling slice.
    return execute(cpu, cycle_limit, last, false, cycles);
}

// With `trace`, stop after the first block that runs, at its own exit.
std::uint32_t GekkoJit::execute(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last, bool trace, std::uint32_t cycles) {
    interpret_next_ = false;
    if (cycle_limit < min_words_) return 0;
    auto& state = cpu.state();
    if (interrupted(state)) return 0;

    // Native blocks cannot change translation, GQR0, the rounding mode or device state.
    // Keep these guards for the entire chain.
    const bool cached_code = (state.msr & Gekko::kMsrIr) && (state.code_ram || maps_fast_ram(state.ibat));
    const auto full_ram = state.data_ram || maps_upper_ram(state.dbat) ? kFullRam : 0u;
    const auto code_limit = state.code_ram ? state.code_ram : kFastRamSize;
    const auto data_limit = state.data_ram ? state.data_ram : kFullRamSize;
    if (code_limit != code_limit_ || data_limit != data_limit_) {  // the Wii's BATs, at the start
        flush();
        code_limit_ = code_limit;
        data_limit_ = data_limit;
    }
    std::uint32_t unavailable = 0;
    if (!(state.msr & Gekko::kMsrDr) || !(state.data_ram || maps_fast_ram(state.dbat))) unavailable |= kNeedsRam;
    if (!(state.msr & Gekko::kMsrFp)) unavailable |= kNeedsFp;
    if (!(state.hid2 & Gekko::kHid2Lsqe)) unavailable |= kNeedsLsqe;
    if (state.msr & Gekko::kMsrPr) unavailable |= kSupervisor;
    // GQR0 is the only inlined format. Other GQRs use checked transfers.
    if (state.gqr[0] & 0x70000u) unavailable |= 1u << 8;
    if (state.gqr[0] & 7u) unavailable |= 1u << 16;
    const auto rounding = kHostRounding[state.fpscr & Gekko::kFpscrRn];  // nothing native changes it
    auto& chain = *chain_;
    chain.context.guest = reinterpret_cast<std::uint8_t*>(&state);
    chain.context.user = &cpu;
    chain.blocked = unavailable;
    // DBAT1 as the SDK sets it, not shadowed by the two mappings of cached RAM DBAT0 can have.
    const bool pipe = (state.msr & Gekko::kMsrDr) && (state.data_ram || maps_fast_ram(state.dbat)) && state.dbat[2] == 0xC0001FFFu &&
                      state.dbat[3] == 0x2Au;
    chain.context.gather = pipe ? cpu.bus().gather_buffer() : nullptr;
    chain.context.gather_full = 0;
    chain.context.scratchpad = (state.msr & Gekko::kMsrDr) && maps_locked_cache(state.dbat)
                                   ? cpu.bus().locked_cache() : nullptr;
    // Links stay in cached low RAM, where the address of each block is known.
    const bool can_link = dispatcher_.enter && !trace && cached_code && !(unavailable & kNeedsRam);
    if (can_link && linked_key_ != full_ram) {
        drop_all();
        linked_key_ = full_ram;
    }
    linking_ |= can_link;
    const auto limit = static_cast<std::uint32_t>(std::min<std::uint64_t>(cycle_limit, 1u << 30));
    std::uint32_t total = 0;
    while (limit - total >= min_words_) {
        const auto start = state.pc;
        auto physical = start - 0x80000000u;
        const bool fast = cached_code && physical < code_limit_;
        if (!fast) {
            // Code in pages runs in the interpreter: its mapping can change under a block.
            const auto translated = cpu.translate_block(start, true, false);
            if (!translated) break;
            physical = *translated;
        }
        if ((physical & 3u) || !is_ram(physical, 4, ram_.size())) break;
        const bool linked = can_link && fast;
        const auto key = full_ram | (linked ? 0u : kUnlinked);
        Translation* t = nullptr;
        if (linked) {
            if (const auto number = numbers_[physical >> 2]) t = &linked_[number];
        } else if (const auto it = unlinked_.find(std::uint64_t{key} << 32 | physical); it != unlinked_.end()) {
            t = &it->second;
        }
        const bool known = t && t->valid && t->fn;
        // The caller checked the entry PC. A translation in use already met the threshold.
        // Only cold transitions need the separate visit table.
        if (!trace && total && !known && !ready(start)) break;
        const bool current = known && (linked || same_code(*t));
        if (!current) {
            t = &translate(physical, t && t->split ? key | kSplit : key);
            if (linked) remember(*t);
        } else if (linked && t->unused) {
            t->unused = false;
            if (!(t->requirements & kCacheLoop)) targets_[numbers_[physical >> 2]] = reinterpret_cast<std::uintptr_t>(t->fn);
            ++prepared_used_;
            remember(*t);
        }
        // The OS switches the FPU off in the threads that have not used it. What comes before the
        // first floating-point instruction, which may not even run, does not have to wait for it.
        if (t->fn && !t->split && (t->requirements & unavailable & ~kNeedsRam)) {
            t = &translate(physical, key | kSplit);
            if (linked) remember(*t);
        }
        // Links must not come back here before the next cooldown ends.
        const auto cool_down = [&](std::uint32_t pc, Translation& failed) {
            if (trace) return;
            if (failed.fn) pause(pc);
            else cool(pc);
            failed.valid = false;
            failed.cooling = true;
            if (linked) targets_[numbers_[failed.physical >> 2]] = dispatcher_.miss;
        };
        if (t->fn && t->words > limit - total) break;
        if (!t->fn || (t->requirements & unavailable)) {
            cool_down(start, *t);
            break;
        }
        if (!trace && (t->requirements & kCacheLoop)) {
            const auto trips = std::min(state.ctr ? state.ctr : ~0u, (limit - total) / 3);
            state.gpr[rd(instruction_word(t->code[1]))] += trips * 32;
            state.ctr -= trips;
            if (!state.ctr) state.pc += 12;
            state.npc = state.pc;
            last = start + 8;
            total += trips * 3;
            continue;
        }
        ++entries_;
        std::uint32_t result, entry = start;
        if (linked) {
            const auto left = static_cast<std::int32_t>(limit - total);
            chain.left = left;
            chain.clock = cycles + limit;
            chain.current = numbers_[physical >> 2];
            if (rounding != kNearest) set_host_rounding(rounding);
            result = dispatcher_.enter(chain_);
            if (rounding != kNearest) set_host_rounding(kNearest);
            if (chain.left != left) {
                total = limit - static_cast<std::uint32_t>(chain.left);
                last = chain.last;
            }
        } else {
            if (total && current && fast) ++linked_blocks_;
            chain.left = 0;
            chain.clock = cycles + total;
            if (rounding != kNearest) set_host_rounding(rounding);
            result = t->fn(&chain.context);
            if (rounding != kNearest) set_host_rounding(kNearest);
        }
        settle_fprf(state);
        if (result == kMissed) {
            state.npc = state.pc;
            continue;
        }
        if (linked) {
            t = &linked_[chain.current];
            entry = 0x80000000u + t->physical;
        }
        const auto count = result & 127u;
        if (count) last = entry + (count - 1) * 4;
        total += count;
        const auto tag_bits = result & ~127u;
        if (tag_bits != kStoredPc) state.pc = entry + static_cast<std::uint32_t>(static_cast<std::int32_t>(tag_bits) >> 5);
        state.npc = state.pc;
        if (trace || failure_ || interrupted(state)) break;
        // Leave the store that completes a burst for step(). The block needs no cooldown.
        if (chain.context.gather_full) {
            interpret_next_ = true;
            break;
        }
        if (!count) {
            cool_down(entry, *t);
            break;
        }
        if (state.pc == last - 8 && instruction_word(t->code[count - 1]) == kPollingBranch) break;
    }
    return total;
}

}  // namespace ezy::gc
