#include "gc/gekko/gekko_jit.hpp"

#include <chrono>
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <immintrin.h>
#include <intrin.h>
#endif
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
constexpr std::size_t kArenaBudget = 32 * 1024 * 1024;
constexpr std::size_t kCodeBudget = 128 * 1024 * 1024; // allocated as blocks are compiled
constexpr std::uint32_t kPageBytes = 1u << jit::CodePages::kPageShift;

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

// Only register arithmetic is admitted here. MSR[FP] is guarded at block entry,
// so the selected handlers cannot trap or access the bus across a native frame.
std::uint64_t arithmetic(jit::Context* ctx, std::uint64_t op, std::uint64_t word, std::uint64_t) noexcept {
    reinterpret_cast<GekkoOp>(op)(*static_cast<Gekko*>(ctx->user), static_cast<std::uint32_t>(word));
    return 0;
}

#if defined(_M_X64) || defined(__x86_64__)
// Values widened from singles already have the required mantissa. Keep the
// scalar rounding rules for double sources, including subnormals and NaNs.
inline __m128d pair_factor(const PairedSingle& c) {
    if (((fp::bits(c.ps0) | fp::bits(c.ps1)) & 0x0FFFFFFFull) == 0)
        return std::bit_cast<__m128d>(c);
    return _mm_set_pd(fp::round_frc(c.ps1), fp::round_frc(c.ps0));
}

template<bool Negate>
inline bool finish_pair(Gekko& cpu, std::uint32_t w, __m128d value) {
    auto& state = cpu.state();
    if (state.fpscr & Gekko::kFpscrNi) {
        // Flush before narrowing: a value just below the smallest normal
        // single can round up to it. Retain the sign bit on flushed lanes.
        const auto magnitude = _mm_andnot_pd(_mm_set1_pd(-0.0), value);
        const auto tiny = _mm_cmplt_pd(magnitude, _mm_set1_pd(0x1p-126));
        value = _mm_xor_pd(value, _mm_and_pd(tiny, magnitude));
    }
    auto singles = _mm_cvtpd_ps(value);
    const auto exp = _mm_set1_epi32(0x7F800000);
    const auto special = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(singles), exp), exp);
    if (_mm_movemask_ps(_mm_castsi128_ps(special)) & 3) return false;
    if constexpr (Negate) singles = _mm_xor_ps(singles, _mm_set1_ps(-0.0f));
    fp::fpr(cpu, rd(w)) = std::bit_cast<PairedSingle>(_mm_cvtps_pd(singles));
    const auto first = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(singles)));
    fp::set_fprf(state, fp::classify((first >> 31) != 0, false, (first & 0x7F800000) == 0,
                                    (first & 0x7FFFFF) == 0));
    return true;
}
#endif

// The common arithmetic forms do not change sticky flags when their result is
// finite. Keep the interpreter's exact path for non-default rounding and special
// results, before committing either lane. The source registers can alias frD.
template<int Opcode, int Xo>
std::uint64_t fast_math(jit::Context* ctx, std::uint64_t op, std::uint64_t word, std::uint64_t unused) noexcept {
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    auto& state = cpu.state();
    const auto w = static_cast<std::uint32_t>(word);
    if (state.fpscr & Gekko::kFpscrRn) return arithmetic(ctx, op, word, unused);
    if constexpr (Opcode == 4) {
#if defined(_M_X64) || defined(__x86_64__)
        const auto a = std::bit_cast<__m128d>(fp::fpr(cpu, ra(w)));
        __m128d value;
        if constexpr (Xo == 20 || Xo == 21) {
            const auto b = std::bit_cast<__m128d>(fp::fpr(cpu, rb(w)));
            value = Xo == 21 ? _mm_add_pd(a, b) : _mm_sub_pd(a, b);
        } else {
            const auto& c = fp::fpr(cpu, rc_field(w));
            const auto factor = Xo == 25 ? pair_factor(c)
                                         : _mm_set1_pd(fp::round_frc(Xo == 12 ? c.ps0 : c.ps1));
            value = _mm_mul_pd(a, factor);
        }
        if (!finish_pair<false>(cpu, w, value)) return arithmetic(ctx, op, word, unused);
#else
        return arithmetic(ctx, op, word, unused);
#endif
    } else {
        const double a = cpu.ps0(ra(w));
        double v;
        if constexpr (Xo == 25) {
            const double c = cpu.ps0(rc_field(w));
            v = a * (Opcode == 59 ? fp::round_frc(c) : c);
        } else {
            v = Xo == 21 ? a + cpu.ps0(rb(w)) : a - cpu.ps0(rb(w));
        }
        v = Opcode == 59 ? fp::force_single(state.fpscr, v) : fp::force_double(state.fpscr, v);
        if (!fp::is_finite(v)) return arithmetic(ctx, op, word, unused);
        auto& dest = fp::fpr(cpu, rd(w));
        dest.ps0 = v;
        if constexpr (Opcode == 59) dest.ps1 = v;
        fp::set_fprf(state, Opcode == 59 ? fp::classify_single(v) : fp::classify_double(v));
    }
    fp::record(cpu, w);
    return 0;
}

#if defined(_M_X64) && defined(_MSC_VER) && !defined(__clang__)
// Emit the helper only on machines with hardware FMA and OS-managed AVX state.
bool host_fma() {
    int regs[4]{};
    __cpuid(regs, 1);
    constexpr int features = (1 << 12) | (1 << 27) | (1 << 28);
    return (regs[2] & features) == features && (_xgetbv(0) & 6) == 6;
}

template<int Opcode, int Xo>
__declspec(noinline) std::uint64_t fused_math(jit::Context* ctx, std::uint64_t op, std::uint64_t word,
                                             std::uint64_t unused) noexcept {
    auto& cpu = *static_cast<Gekko*>(ctx->user);
    auto& state = cpu.state();
    const auto w = static_cast<std::uint32_t>(word);
    if (state.fpscr & Gekko::kFpscrRn) return arithmetic(ctx, op, word, unused);
    const auto& c = fp::fpr(cpu, rc_field(w));
    const __m128d factor = [&] {
        if constexpr (Opcode == 63) return _mm_set_sd(c.ps0);
        else if constexpr (Opcode == 59) return _mm_set_sd(fp::round_frc(c.ps0));
        else if constexpr (Xo == 14 || Xo == 15) return _mm_set1_pd(fp::round_frc(Xo == 14 ? c.ps0 : c.ps1));
        else return pair_factor(c);
    }();
    const auto a = std::bit_cast<__m128d>(fp::fpr(cpu, ra(w)));
    const auto b = std::bit_cast<__m128d>(fp::fpr(cpu, rb(w)));
    constexpr bool sub = Xo == 28 || Xo == 30;
    __m128d r;
    if constexpr (Opcode == 4) r = sub ? _mm_fmsub_pd(a, factor, b) : _mm_fmadd_pd(a, factor, b);
    else r = sub ? _mm_fmsub_sd(a, factor, b) : _mm_fmadd_sd(a, factor, b);
    const auto result = std::bit_cast<PairedSingle>(r);
    if constexpr (Opcode != 63) {
        // A halfway result needs the exact rounding correction in fp::madd.
        const auto halfway = [](double v) { return (fp::bits(v) & 0x1FFFFFFFu) == 0x10000000u; };
        if (halfway(result.ps0) || (Opcode == 4 && halfway(result.ps1)))
            return arithmetic(ctx, op, word, unused);
    }
    if constexpr (Opcode == 4) {
        if (!finish_pair<(Xo >= 30)>(cpu, w, r)) return arithmetic(ctx, op, word, unused);
    } else {
        double v = Opcode == 59 ? fp::force_single(state.fpscr, result.ps0)
                                : fp::force_double(state.fpscr, result.ps0);
        if (!fp::is_finite(v)) return arithmetic(ctx, op, word, unused);
        if constexpr (Xo >= 30) v = -v;
        auto& dest = fp::fpr(cpu, rd(w));
        dest.ps0 = v;
        if constexpr (Opcode == 59) dest.ps1 = v;
        fp::set_fprf(state, Opcode == 59 ? fp::classify_single(v) : fp::classify_double(v));
    }
    fp::record(cpu, w);
    return 0;
}
#endif

template<int Opcode>
jit::Helper math_helper(int xo) {
#if defined(_M_X64) && defined(_MSC_VER) && !defined(__clang__)
    static const bool fused = host_fma();
    if (fused) {
        if (xo == 28) return fused_math<Opcode, 28>;
        if (xo == 29) return fused_math<Opcode, 29>;
        if (xo == 30) return fused_math<Opcode, 30>;
        if (xo == 31) return fused_math<Opcode, 31>;
        if constexpr (Opcode == 4) {
            if (xo == 14) return fused_math<4, 14>;
            if (xo == 15) return fused_math<4, 15>;
        }
    }
#endif
    if (xo == 20) return fast_math<Opcode, 20>;
    if (xo == 21) return fast_math<Opcode, 21>;
    if (xo == 25) return fast_math<Opcode, 25>;
    if constexpr (Opcode == 4) {
        if (xo == 12) return fast_math<4, 12>;
        if (xo == 13) return fast_math<4, 13>;
    }
    return arithmetic;
}

std::uint64_t leading_zeros(jit::Context*, std::uint64_t value, std::uint64_t, std::uint64_t) noexcept {
    return static_cast<unsigned>(std::countl_zero(static_cast<std::uint32_t>(value)));
}

std::uint64_t quantized_transfer(jit::Context* ctx, std::uint64_t word, std::uint64_t page, std::uint64_t) noexcept {
    return !GekkoOps::try_psq(*static_cast<Gekko*>(ctx->user), static_cast<std::uint32_t>(word),
                              ctx->ram, static_cast<std::uint32_t>(page));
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

// A failed memory guard leaves all prior GPR changes visible. Consume a run
// of simple stores from that point, stopping before any observable burst.
// The caller already reserved cycles for the entire validated block.
unsigned gather_stores(Gekko& cpu, const std::uint32_t* code, unsigned words, bool& burst) {
    const auto& regs = cpu.state().gpr;
    unsigned retired = 0;
    while (retired < words) {
        const auto word = instruction_word(code[retired]);
        const auto op = word >> 26;
        if (op != 36 && op != 38) break;
        const auto ea = (ra(word) ? regs[ra(word)] : 0u) + simm(word);
        const unsigned bytes = op == 36 ? 4u : 1u;
        if (ea & (bytes - 1)) break;
        const auto addr = cpu.translate(ea, false, true);
        if (!addr || *addr - Memory::kPipeBase >= Memory::kPipeSize) break;
        if (!cpu.bus().try_gather(*addr, regs[rd(word)], bytes)) {
            burst = true;
            break;
        }
        ++retired;
    }
    return retired;
}

class GekkoBlock {
public:
    GekkoBlock(std::uint32_t ram_size, std::uint32_t pc)
        : ram_size_(ram_size), code_page_(pc & ~(kPageBytes - 1)) {}

    bool emit(std::uint32_t word, std::uint32_t offset) {
        const auto opcode = word >> 26;
        switch (opcode) {
        case 4: case 59: case 63:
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
        case 16: // bc
        case 18: // b
            branch(word, offset, opcode == 16);
            return true;
        case 19:
            if (xo10(word) == 449 || xo10(word) == 193 || xo10(word) == 257) {
                const auto cr = load(offsetof(GekkoState, cr));
                const auto a = ir_.binary(Op::Shr, cr, imm(31 - ra(word)));
                const auto b = ir_.binary(Op::Shr, cr, imm(31 - rb(word)));
                const auto op = xo10(word) == 449 ? Op::Or : xo10(word) == 193 ? Op::Xor : Op::And;
                const auto shift = 31 - rd(word);
                const auto bit = ir_.binary(Op::And, ir_.binary(op, a, b), imm(1));
                const auto keep = ir_.binary(Op::And, cr, imm(~(1u << shift)));
                store(offsetof(GekkoState, cr), ir_.binary(Op::Or, keep, ir_.binary(Op::Shl, bit, imm(shift))));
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
            return emit_extended(word);
        }
        default:
            return false;
        }
    }

    bool complete() const { return branched_; }
    std::span<const jit::BlockExit> exits() const { return exits_; }

    jit::IrBlock finish(std::uint32_t bytes) {
        flush_gprs();
        if (branched_ && branch_tag_ == kStoredPc) {
            store(offsetof(GekkoState, pc), next_pc_);
            store(offsetof(GekkoState, npc), next_pc_);
        }
        ir_.exit(add_exit(bytes, branched_ ? branch_tag_ : pc_delta(bytes)));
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
            // Read both lanes before writing either: frD can alias either source.
            const auto left = ir_.load_guest(Type::I64, fpr_offset(ra(word), (xo >> 6) & 1));
            const auto right = ir_.load_guest(Type::I64, fpr_offset(b, (xo >> 5) & 1));
            store(fpr_offset(d), left);
            store(fpr_offset(d, 1), right);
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
        const auto helper = pair ? math_helper<4>(a) : opcode == 59 ? math_helper<59>(a) : math_helper<63>(a);
        // Comparisons and record forms may update CR in the helper.
        cr_ = {};
        ir_.call(helper, wide(reinterpret_cast<std::uintptr_t>(handler)), wide(word), wide(0));
        return true;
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

    jit::ExitId add_exit(std::uint32_t offset, std::uint32_t pc_tag) {
        exits_.push_back({.cycles = offset / 4, .instructions = offset / 4});
        // Return the retired prefix directly. The dispatcher never has to
        // follow a second pointer to look up this count after a native call.
        return ir_.add_exit((offset / 4) | pc_tag);
    }

    bool memory(std::uint32_t word, std::uint32_t offset, std::uint32_t form, bool indexed) {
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
                const auto failed = ir_.call(quantized_transfer, wide(word), wide(code_page_), wide(0));
                ir_.exit_if(ir_.convert(Op::Trunc, Type::I32, failed), add_exit(offset, pc_delta(offset)));
                if (update) gprs_[static_cast<std::size_t>(ra(word))] = {};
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
        // Paired floats often start at a 4-byte boundary. The host loads the pair
        // unaligned, but both halves must fit in the guarded RAM range.
        const auto alignment = paired || multiple ? 4u : bytes;
        const auto tail = bytes - alignment;
        ir_.guard_ram(addr, alignment, ram_size_ - tail, fallback);
        if (is_store) {
            // Reject starts in [code_page - tail, code_page + page_size).
            // A single unsigned distance covers pairs and stmw spanning two pages.
            const auto distance = ir_.add_offset(addr, tail - code_page_);
            ir_.exit_if(ir_.compare(Cond::LtU, distance, imm(kPageBytes + tail)), fallback);
        }
        if (multiple) {
            ir_.call(is_store ? transfer_words<true> : transfer_words<false>, wide(rd(word)),
                     ir_.convert(Op::Zext32, Type::I64, addr), wide(0));
            if (!is_store) {
                for (std::size_t i = rd(word); i < gprs_.size(); ++i) gprs_[i] = {};
            }
            return true;
        }
        if (is_store) {
            Value value;
            if (is_double) value = ir_.load_guest(Type::I64, fpr_offset(rd(word)));
            else if (floating_point) {
                const auto format = !paired ? jit::SingleStore::Scalar :
                                    bytes == 4 ? jit::SingleStore::First : jit::SingleStore::Pair;
                value = ir_.pack_singles(fpr_offset(rd(word)), format);
            } else value = gpr(rd(word));
            ir_.store_ram(addr, value, bytes);
        } else if (is_double) {
            store(fpr_offset(rd(word)), ir_.load_ram(Type::I64, addr, bytes));
        } else if (floating_point) {
            const auto layout = !paired ? jit::SingleLayout::Duplicate :
                                (word & 0x8000) ? jit::SingleLayout::AppendOne : jit::SingleLayout::HighLow;
            ir_.widen_singles(fpr_offset(rd(word)), ir_.load_ram(Type::I64, addr, bytes), layout);
        } else {
            auto result = ir_.load_ram(Type::I32, addr, bytes);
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
            if (reg != spr::kLr && reg != spr::kCtr) return false;
            constexpr std::uint32_t lr = offsetof(GekkoState, lr), ctr = offsetof(GekkoState, ctr);
            const auto field = reg == spr::kLr ? lr : ctr;
            if (xo10(word) == 339) store_gpr(rd(word), load(field));
            else store(field, gpr(rd(word)));
            return true;
        }
        case 54: case 86: case 246: case 278: case 598: case 854: case 982:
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
        case 922: case 954:
            produce(ra(word), ir_.convert(xo10(word) == 922 ? Op::Sext16 : Op::Sext8,
                                          Type::I32, gpr(rd(word))), rc(word));
            return true;
        case 11: case 75:
            produce(rd(word), ir_.binary(xo10(word) == 11 ? Op::MulHiU : Op::MulHiS, gpr(ra(word)), gpr(rb(word))),
                    rc(word));
            return true;
        case 19: // mfcr
            store_gpr(rd(word), load(offsetof(GekkoState, cr)));
            return true;
        case 60: case 412: {
            const auto inv = ir_.binary(Op::Xor, gpr(rb(word)), imm(~0u));
            produce(ra(word), ir_.binary(xo10(word) == 60 ? Op::And : Op::Or, gpr(rd(word)), inv), rc(word));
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
        const bool forward = relative && tests_condition && displacement > 4 && displacement <= 128 &&
                             forward_exits_ < 2;
        const bool select = tests_condition && !forward;
        Value entry, sequential, target;
        if (link || select) {
            entry = load(offsetof(GekkoState, pc));
            sequential = ir_.add_offset(entry, offset + 4);
        }
        // Read an indirect target before updating LR or CTR.
        if (indirect)
            target = ir_.binary(Op::And, load(xo10(word) == 16 ? offsetof(GekkoState, lr) : offsetof(GekkoState, ctr)), imm(~3u));
        else if (!relative) target = imm(displacement);
        else if (select) target = ir_.add_offset(entry, offset + displacement);
        else if (!forward) branch_tag_ = pc_delta(offset + displacement);
        if (link) store(offsetof(GekkoState, lr), sequential);
        next_pc_ = target;
        if (conditional) {
            const int options = rd(word);
            Value count_ok;
            if ((options & 4) == 0) {
                const auto count = ir_.binary(Op::Sub, load(offsetof(GekkoState, ctr)), imm(1));
                store(offsetof(GekkoState, ctr), count);
                count_ok = ir_.compare((options & 2) != 0 ? Cond::Eq : Cond::Ne, count, imm(0));
            }
            Value condition_ok;
            if ((options & 16) == 0) {
                const auto mask = 1u << (31 - ra(word));
                const auto bit = ir_.binary(Op::And, load(offsetof(GekkoState, cr)), imm(mask));
                condition_ok = ir_.compare(Cond::Eq, bit, imm((options & 8) != 0 ? mask : 0));
            }
            if ((options & 20) != 20) {
                const auto taken = (options & 4) ? condition_ok : (options & 16) ? count_ok
                                                                                 : ir_.binary(Op::And, count_ok, condition_ok);
                // Keep short forward conditional fall-through paths in one native
                // block. The taken side commits the PC and retires only its prefix.
                if (forward) {
                    ir_.exit_if(taken, add_exit(offset + 4, pc_delta(offset + displacement)));
                    ++forward_exits_;
                    return;
                }
                next_pc_ = ir_.select(taken, target, sequential);
            }
        }
        branched_ = true;
    }

    std::uint32_t ram_size_;
    std::uint32_t requirements_ = 0;
    std::uint32_t code_page_;
    std::vector<jit::BlockExit> exits_;
    jit::IrBuilder ir_;
    std::array<Value, 32> gprs_{};
    std::uint32_t dirty_gprs_ = 0;
    Value cr_, next_pc_;
    std::uint32_t branch_tag_ = kStoredPc;
    unsigned forward_exits_ = 0;
    bool branched_ = false;
};

}  // namespace

GekkoJit::GekkoJit(std::span<std::uint8_t> ram, std::uint32_t min_words, bool track_writes)
    : ram_(ram), min_words_(std::max(1u, min_words)), cache_(static_cast<std::uint32_t>(ram.size()), kCodeBudget) {
    if (track_writes && dispatcher_.enter) {
        generations_.resize((ram.size() + kPageBytes - 1) >> Mem1Writes::shift);
        chain_.generations = generations_.data();
    }
    // Enter newly encountered code earlier, but keep the longer cooldown
    // after an unsupported instruction or a failed memory guard.
    visits_.fill(kThreshold - 48);
    chain_.context.ram = ram.data();
    chain_.context.ram_size = static_cast<std::uint32_t>(ram.size());
}

bool GekkoJit::available() { return jit::available(); }

void GekkoJit::flush() {
    std::fill(dispatch_.begin(), dispatch_.end(), Dispatch{});
    cache_.flush();
}

void GekkoJit::begin_field() {
    for (auto& generation : generations_) ++generation;
}

bool GekkoJit::valid(Dispatch& slot, std::uint32_t physical) const {
    const auto* live = ram_.data() + physical;
    if (!chain_.generations) return matches_code(slot.code, slot.words(), live);
    const auto generation = generations_[physical >> Mem1Writes::shift];
#ifdef NDEBUG
    if (slot.generation == generation) return true;
#endif
    if (!matches_code(slot.code, slot.words(), live)) return false;
    slot.generation = generation;
    return true;
}

void GekkoJit::resolve(Dispatch& slot, std::uint32_t physical, bool full_ram) {
    const auto* block = cache_.find(physical, full_ram);
    if (!block || !matches_code(block->code.data(), block->words, ram_.data() + physical))
        block = &compile(physical, full_ram);
    const auto needs = block->fn ? block->exits.back().kind : 0u;
    static_assert(kBlockWords <= 255);
    // dcbi/dcbf/dcbst + addi rN,rN,32 + bdnz -8. These cache hints
    // have no memory side effects in our model. Keep the dcbi privilege guard.
    auto flags = needs;
    if (block->fn && block->words == 3 && instruction_word(block->code[2]) == 0x4200FFF8u) {
        const auto hint = instruction_word(block->code[0]);
        const auto step = instruction_word(block->code[1]);
        const auto reg = static_cast<unsigned>(rd(step));
        if ((hint >> 26) == 31 && (xo10(hint) == 470 || xo10(hint) == 86 || xo10(hint) == 54) &&
            reg && step == (0x38000020u | (reg << 21) | (reg << 16)))
            flags |= kCacheLoop;
    }
    slot = {block->code.data(), block->fn, physical | static_cast<unsigned>(full_ram),
            flags | (block->words << 24)};
    if (!block->fn) slot.tag |= kCold;
    if (chain_.generations) slot.generation = generations_[physical >> Mem1Writes::shift];
}

const jit::Block& GekkoJit::compile(std::uint32_t physical, bool full_ram) {
    const auto started = std::chrono::steady_clock::now();
    if (cache_.arena_bytes() >= kArenaBudget) flush();
    const auto bytes = std::min(ram_.size() - physical,
                                static_cast<std::size_t>(kPageBytes - (physical & (kPageBytes - 1))));
    std::array<std::uint32_t, kBlockWords> words{};
    const auto count = std::min(words.size(), bytes / sizeof(words[0]));
    std::memcpy(words.data(), ram_.data() + physical, count * sizeof(words[0]));

    GekkoBlock builder(std::min(full_ram ? kFullRamSize : kFastRamSize, static_cast<std::uint32_t>(ram_.size())), physical);
    std::uint32_t compiled = 0;
    while (compiled < count && builder.emit(instruction_word(words[compiled]), compiled * 4u)) {
        ++compiled;
        if (builder.complete()) break;
    }

    // Remember fallback PCs as well as the blocks admitted by the caller.
    jit::Block block{.fn = nullptr, .key = static_cast<std::uint32_t>(full_ram), .paddr = physical, .words = 1,
                     .min_cycles = 0, .exits = {}, .code = {}};
    if (compiled >= min_words_) {
        const auto ir = builder.finish(compiled * 4u);
        // All current helpers leave LR alone, including quantized transfers.
        jit::ThreadedAbi abi{dispatcher_.continuation, offsetof(GekkoState, lr), chain_.generations};
        // Only the final exit is guaranteed to retire the whole block. The
        // normal dispatcher handles dynamic branches, polling and self loops.
        const auto tag = ir.exit_tag(static_cast<jit::ExitId>(ir.exit_count() - 1));
        const auto delta = static_cast<std::int32_t>(tag & ~127u) >> 5;
        const auto dest = physical + static_cast<std::uint32_t>(delta);
        if (dispatcher_.direct && physical < kFastRamSize && dest < kFastRamSize &&
            (tag & ~127u) != kStoredPc && dest != physical && dest != physical + compiled * 4 - 12) {
            abi.direct = dispatcher_.direct;
            abi.source = 0x80000000u + physical;
            abi.destination = 0x80000000u + dest;
            abi.target_slot = &dispatch_[(dest >> 2) & 0xFFFFu];
        }
        auto result = jit::compile(ir, cache_.code(), abi);
        if (result.error == jit::CompileError::OutOfSpace) {
            flush();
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

std::uint32_t GekkoJit::run(Gekko& cpu, std::uint64_t cycle_limit) {
    std::uint32_t last = 0;
    return execute<false>(cpu, cycle_limit, last);
}

std::uint32_t GekkoJit::run_chain(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last) {
    // A timer or interrupt can cut a hot block short. Back off only when
    // the block itself cannot run, never for a short scheduling slice.
    return execute<true>(cpu, cycle_limit, last);
}

template<bool Chain>
std::uint32_t GekkoJit::execute(Gekko& cpu, std::uint64_t cycle_limit, std::uint32_t& last) {
    if (cycle_limit < min_words_) return 0;
    auto& state = cpu.state();
    if ((state.msr & Gekko::kMsrEe) != 0 && (state.external_interrupt || state.decrementer_pending)) return 0;

    // Native blocks cannot change translation, GQRs, interrupt masks or device state.
    // Keep these guards for the entire chain, but validate live code at each branch.
    const bool cached_code = (state.msr & Gekko::kMsrIr) && maps_fast_ram(state.ibat);
    const bool full_ram = maps_upper_ram(state.dbat);
    std::uint32_t unavailable = 0;
    if (!(state.msr & Gekko::kMsrDr) || !maps_fast_ram(state.dbat)) unavailable |= kNeedsRam;
    if (!(state.msr & Gekko::kMsrFp)) unavailable |= kNeedsFp;
    if (!(state.hid2 & Gekko::kHid2Lsqe)) unavailable |= kNeedsLsqe;
    if (state.msr & Gekko::kMsrPr) unavailable |= kSupervisor;
    // GQR0 is the only inlined format. Other GQRs use checked transfers.
    if (state.gqr[0] & 0x70000u) unavailable |= 1u << 8;
    if (state.gqr[0] & 7u) unavailable |= 1u << 16;
    chain_.context.guest = reinterpret_cast<std::uint8_t*>(&state);
    chain_.context.user = &cpu;
    // Stop after the first non-empty block in single-block (tracing) mode.
    constexpr std::uint32_t chain_budget = Chain ? 1024u : 1u;
    chain_.slots = dispatch_.data();
    chain_.limit = static_cast<std::uint32_t>(std::min<std::uint64_t>(cycle_limit, ~0u));
    chain_.stop = Chain && cached_code ? static_cast<std::uint32_t>(
        std::min<std::uint64_t>(chain_budget, cycle_limit - min_words_ + 1)) : 0u;
    chain_.mode = static_cast<unsigned>(full_ram);
    chain_.blocked = unavailable | kCacheLoop;
    std::uint32_t total = 0;
    do {
        const auto start = state.pc;
        auto physical = start - 0x80000000u;
        if (!cached_code || physical >= kFastRamSize) {
            const auto translated = cpu.translate(start, true, false);
            if (!translated) break;
            physical = *translated;
        }
        if ((physical & 3u) || std::uint64_t{physical} + 4 > ram_.size()) break;
        auto& slot = dispatch_[(physical >> 2) & 0xFFFFu];
        const auto tag = physical | static_cast<unsigned>(full_ram);
        if constexpr (Chain) {
            // The caller checked the entry PC. A live hot slot already met the
            // threshold. Only cold transitions need the separate visit table.
            if (total && slot.tag != tag && !ready(start)) break;
        }
        if (!slot.code || slot.tag != tag || !valid(slot, physical))
            resolve(slot, physical, full_ram);
        if (!slot.fn) {
            if constexpr (Chain) cool(start);
            break;
        }
        if (slot.words() > cycle_limit - total) break;
        const auto needs = slot.requirements & 0x00FFFFFFu;
        if (needs & unavailable) {
            if constexpr (Chain) cool(start);
            break;
        }
        if constexpr (Chain) {
            if (needs & kCacheLoop) {
                const auto budget = std::min<std::uint64_t>(chain_budget - total + 2, cycle_limit - total);
                const auto trips = std::min(state.ctr ? state.ctr : ~0u, static_cast<std::uint32_t>(budget / 3));
                state.gpr[rd(instruction_word(slot.code[1]))] += trips * 32;
                state.ctr -= trips;
                if (!state.ctr) state.pc += 12;
                state.npc = state.pc;
                blocks_ += trips;
                last = start + 8;
                total += trips * 3;
                continue;
            }
        }
        auto* current = &slot;
        auto entry = start;
        for (;;) {
            std::uint32_t result;
            if (dispatcher_.enter) {
                chain_.current = current;
                chain_.entry = entry;
                chain_.total = total;
                result = dispatcher_.enter(&chain_);
                if (total != chain_.total) {
                    total = chain_.total;
                    entry = chain_.entry;
                    current = chain_.current;
                    last = chain_.last;
                }
            } else {
                result = current->fn(&chain_.context);
            }
            auto count = result & 127u;
            bool burst = false;
            if constexpr (Chain) {
                if (count < current->words() && (result & ~127u) == pc_delta(count * 4)) {
                    const auto gathered = gather_stores(cpu, current->code + count, current->words() - count, burst);
                    partial_stores_ += gathered;
                    count += gathered;
                    result = pc_delta(count * 4) | count;
                }
            }
            ++blocks_;
            if (count <= 2) ++short_blocks_;
            if (burst) {
                // Leave the completing instruction for step(). The next
                // visit can gather again without a 192-visit cooldown.
                state.npc = state.pc = entry + count * 4;
                if (count) last = entry + (count - 1) * 4;
                return total + count;
            }
            if (!count) {
                if constexpr (Chain) cool(entry);
                return total;
            }
            total += count;
            const auto tag_bits = result & ~127u;
            if (tag_bits != kStoredPc) {
                const auto delta = static_cast<std::int32_t>(tag_bits) >> 5;
                state.npc = state.pc = entry + static_cast<std::uint32_t>(delta);
            }
            if constexpr (Chain) {
                last = entry + (count - 1) * 4;
                const auto next = state.pc;
                if (next == last - 8 && instruction_word(current->code[count - 1]) == 0x4182FFF8u)
                    return total;
                if (total >= chain_budget || cycle_limit - total < min_words_) return total;
                // Native stores cannot touch the executing page. Other
                // destinations require validation after the store.
                if (next == entry) {
                    if (cycle_limit - total < current->words()) return total;
                    continue;
                }
                const auto dest = next - 0x80000000u;
                if (!cached_code || dest >= kFastRamSize || (dest & 3u)) break;
                auto& target = dispatch_[(dest >> 2) & 0xFFFFu];
                if (target.tag != (dest | static_cast<unsigned>(full_ram)) ||
                    (target.requirements & (unavailable | kCacheLoop)) ||
                    target.words() > cycle_limit - total || !valid(target, dest)) break;
                ++linked_blocks_;
                current = &target;
                entry = next;
            } else {
                break; // The single-block budget is now exhausted.
            }
        }
    } while (total < chain_budget && cycle_limit - total >= min_words_);
    return total;
}

}  // namespace ezy::gc
